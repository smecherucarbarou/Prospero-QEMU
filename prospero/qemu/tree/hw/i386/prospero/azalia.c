/*
 * Prospero HDMI audio: the GPU's HD Audio ("Azalia") controller and its codec.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (13.20 kernel, image offsets):
 *  - probe 8bc460 takes PCI ID 1002:13ea ("GPU/Azalia Audio Controller");
 *    attach 8bc600 maps BAR0 and allocates one MSI vector;
 *  - it is a standard HD Audio controller: GCTL/STATESTS/CORB/RIRB
 *    (8bd490, 8bc030), stream descriptors at 0x80 + 0x20 * n, input streams
 *    first (GCAP 11:8), then output streams (GCAP 15:12);
 *  - the driver writes 0x80 to CORBRP and RIRBWP (0x4a, 0x58) and then counts
 *    its own positions from 0. Only bit 15 has a meaning there, so other
 *    writes are ignored;
 *  - commands are synchronous: write CORBWP, poll RIRBWP for 110 us
 *    (8bc0b0). RINTCNT is never set and no response interrupt is used;
 *  - /dev/az and /dev/az1 are stream 0 and 1, one for each association of the
 *    output pins (8c0020 does not check that stream 1 exists), so the codec
 *    has two converters and two HDMI pins;
 *  - open sets 48 kHz, 2 channels, 24-bit samples in 32-bit containers and two
 *    blocks of 2048 bytes. Each block is 4 buffer descriptors with IOC;
 *  - the interrupt handler (8bf390) finds the block being played from LPIB +
 *    FIFOS, clears the block after it and wakes the writer (8c0210);
 *  - write() always sleeps until a block ends and then fails (errno 0x25,
 *    the library's "Audio Drop") if two or more ended since it last woke:
 *    the writer has one block, 5.3 ms, to mix and be back. Block ends that
 *    come closer together than that, to make up for lost time, take the
 *    difference out of its budget (docs/analysis/audio-drops.md).
 *
 * A block lasts 5.3 ms. The main loop is often busy for longer (the window,
 * the BQL), so the streams run in a thread of their own and nothing here
 * needs the BQL. `lock` protects the registers and the streams.
 *
 * PROSPERO_AUDIO=1 plays the sound on this PC, from SDL's audio thread; the
 * guest's stream runs at its own pace with or without it.
 * PROSPERO_AUDIO_DUMP=FILE also stores the sound (s16le, stereo).
 * PROSPERO_AUDIO_TRACE=FILE records what happens to each block, see
 * docs/analysis/audio-drops.md.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "system/qtest.h"
#include "system/address-spaces.h"
#include "system/hw_accel.h"
#include "qemu/main-loop.h"
#include "hw/core/cpu.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"
#ifdef CONFIG_SDL
/* SDL needs a full windows.h */
#undef WIN32_LEAN_AND_MEAN
#include <SDL.h>
#endif

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoAzalia, PROSPERO_AZALIA)

#define AZ_BAR_BYTES    0x4000
#define AZ_REGS         0x200
#define AZ_STREAMS      6u          /* all are output streams */
#define AZ_SD(n)        (0x80u + 0x20u * (n))
#define AZ_RING         (1u << 14)  /* frames for the host, a power of two */
#define AZ_PREFILL      1920u       /* 40 ms at 48 kHz */
#define AZ_WAITING_MAX  5760u       /* more than this is only delay */
#define AZ_JITTER_NS    (500 * SCALE_US)    /* a timer this late is on time */

/* controller registers */
#define R_GCAP          0x00
#define R_VMAJ          0x03
#define R_OUTPAY        0x04
#define R_GCTL          0x08
#define R_STATESTS      0x0e
#define R_INTCTL        0x20
#define R_INTSTS        0x24
#define R_WALCLK        0x30
#define R_CORBL         0x40
#define R_CORBWP        0x48
#define R_CORBRP        0x4a
#define R_CORBCTL       0x4c
#define R_CORBSIZE      0x4e
#define R_RIRBL         0x50
#define R_RIRBWP        0x58
#define R_RIRBCTL       0x5c
#define R_RIRBSTS       0x5d
#define R_RIRBSIZE      0x5e
#define R_ICOI          0x60
#define R_ICII          0x64
#define R_ICIS          0x68
#define R_DPL           0x70
/* stream descriptor registers */
#define S_CTL           0x00
#define S_STS           0x03
#define S_LPIB          0x04
#define S_CBL           0x08
#define S_LVI           0x0c
#define S_FMT           0x12
#define S_BDPL          0x18

#define S_CTL_SRST      0x01
#define S_CTL_RUN       0x02
#define S_CTL_IOCE      0x04
#define S_CTL_DEIE      0x10
#define S_STS_BCIS      0x04
#define S_STS_DESE      0x10
#define S_STS_MASK      0x1c

/* codec nodes */
#define N_ROOT          0
#define N_AFG           1
#define N_CONV0         2
#define N_PIN0          3
#define N_CONV1         4
#define N_PIN1          5
#define N_COUNT         6

#if defined(_WIN32) && !defined(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

typedef struct AzStream {
    uint32_t entry;             /* buffer descriptor being played */
    int64_t next_ns;            /* when that descriptor has been played */
    int64_t due_ns;             /* when to say so: later while catching up */
    bool held;                  /* waiting for the last interrupt's ack */
    QEMUTimer *timer;           /* only with qtest */
    int64_t wake_ns;            /* without a timer: for the sound thread */
    struct ProsperoAzalia *az;
} AzStream;

struct ProsperoAzalia {
    PCIDevice parent_obj;
    MemoryRegion bar;
    uint8_t r[AZ_REGS];
    uint16_t verb[N_COUNT][256];    /* last value of each 12-bit SET verb */
    uint16_t format[N_COUNT];
    AzStream st[AZ_STREAMS];

    QemuMutex lock;
    QemuThread thread;
    bool threaded, quit;
#ifdef _WIN32
    HANDLE kick, hrtimer;
#else
    QemuSemaphore kick;
#endif
    uint32_t rate;
    uint32_t host;                  /* SDL audio device, 0: none */
    /* One writer (the stream) and one reader (SDL); free running counters. */
    int16_t (*ring)[2];
    uint32_t head, tail;
    bool playing;                   /* reader: enough was waiting to start */
    FILE *dump;

    /* for the log, once every 5 s of sound */
    uint32_t frames, lost, merged, underruns, skips;
    int peak;
};

/* ---- codec ---- */

static uint32_t az_param(unsigned nid, unsigned p)
{
    bool conv = nid == N_CONV0 || nid == N_CONV1;
    bool pin = nid == N_PIN0 || nid == N_PIN1;

    switch (p) {
    case 0x00:                              /* vendor, device: AMD HDMI */
        return nid == N_ROOT ? 0x1002aa01 : 0;
    case 0x02:
        return nid == N_ROOT ? 0x00100700 : 0;
    case 0x04:                              /* sub-nodes: first, count */
        return nid == N_ROOT ? N_AFG << 16 | 1 :
               nid == N_AFG ? N_CONV0 << 16 | (N_COUNT - N_CONV0) : 0;
    case 0x05:
        return nid == N_AFG ? 1 : 0;        /* audio function group */
    case 0x09:                              /* widget capabilities */
        return conv ? 0x00000211 :          /* output, digital, own format */
               pin ? 0x00400301 : 0;        /* pin, digital, connection list */
    case 0x0a:                              /* 16/20/24/32 bit, 32/44.1/48 kHz */
        return conv || nid == N_AFG ? 0x001e0070 : 0;
    case 0x0b:
        return conv || nid == N_AFG ? 1 : 0; /* PCM */
    case 0x0c:                              /* HDMI, output, presence detect */
        return pin ? 0x00000094 : 0;
    case 0x0e:
        return pin ? 1 : 0;                 /* one connection */
    case 0x0f:
        return nid == N_AFG ? 1 : 0;        /* D0 */
    default:
        return 0;
    }
}

static uint32_t az_codec(ProsperoAzalia *s, uint32_t cmd)
{
    unsigned nid = extract32(cmd, 20, 7), verb = extract32(cmd, 8, 12);
    bool pin = nid == N_PIN0 || nid == N_PIN1;

    if (cmd >> 28 || nid >= N_COUNT) {
        return 0;
    }
    switch (verb >> 8) {                    /* 4-bit verbs, 16-bit payload */
    case 0x2:
        s->format[nid] = cmd & 0xffff;
        return 0;
    case 0xa:
        return s->format[nid];
    case 0x7:                               /* set */
        s->verb[nid][verb & 0xff] = cmd & 0xff;
        return 0;
    case 0xf:
        break;
    default:
        return 0;
    }
    switch (verb) {
    case 0xf00:
        return az_param(nid, cmd & 0xff);
    case 0xf02:                             /* connection list */
        return pin && !(cmd & 0xff) ? nid - 1 : 0;
    case 0xf05: {
        uint32_t p = s->verb[nid][0x05] & 0xf;

        return p << 4 | p;
    }
    case 0xf09:                             /* a monitor is there, no ELD */
        return pin ? 0x80000000 : 0;
    case 0xf0d:                             /* digital converter, 2 bytes */
        return s->verb[nid][0x0d] | s->verb[nid][0x0e] << 8;
    case 0xf1c:                             /* HDMI jack, association 1 or 2 */
        return pin ? 0x18560000 | (nid == N_PIN0 ? 0x10 : 0x20) : 0;
    default:
        return s->verb[nid][verb & 0xff];
    }
}

static void az_run_corb(ProsperoAzalia *s)
{
    uint64_t corb = ldq_le_p(s->r + R_CORBL) & ~127ull;
    uint64_t rirb = ldq_le_p(s->r + R_RIRBL) & ~127ull;
    uint8_t wp = s->r[R_CORBWP];

    if (!(s->r[R_CORBCTL] & 2)) {
        return;
    }
    while (s->r[R_CORBRP] != wp) {
        uint32_t cmd = 0, reply[2];

        s->r[R_CORBRP]++;
        ldl_le_pci_dma(&s->parent_obj, corb + 4 * s->r[R_CORBRP], &cmd,
                       MEMTXATTRS_UNSPECIFIED);
        reply[0] = cpu_to_le32(az_codec(s, cmd));
        reply[1] = 0;
        if (s->r[R_RIRBCTL] & 2) {
            uint8_t at = s->r[R_RIRBWP] + 1;

            pci_dma_write(&s->parent_obj, rirb + 8 * at, reply, sizeof(reply));
            s->r[R_RIRBWP] = at;
        }
    }
}

/* ---- sound for the host ---- */

#ifdef CONFIG_SDL
static void az_host_callback(void *opaque, Uint8 *out, int bytes)
{
    ProsperoAzalia *s = opaque;
    uint32_t want = bytes / 4, tail = s->tail;
    uint32_t have = qatomic_load_acquire(&s->head) - tail;

    if (have > AZ_WAITING_MAX) {
        tail += have - AZ_PREFILL;
        have = AZ_PREFILL;
        qatomic_inc(&s->skips);
    }
    if (!s->playing && have >= AZ_PREFILL) {
        s->playing = true;
    }
    if (s->playing) {
        uint32_t n = MIN(want, have);

        for (uint32_t i = 0; i < n; i++, tail++, out += 4, bytes -= 4) {
            memcpy(out, s->ring[tail & (AZ_RING - 1)], 4);
        }
        if (n < want) {
            s->playing = false;
            qatomic_inc(&s->underruns);
        }
    }
    memset(out, 0, bytes);
    qatomic_store_release(&s->tail, tail);
}
#endif

static void az_host_open(ProsperoAzalia *s, uint32_t rate)
{
#ifdef CONFIG_SDL
    const char *e = getenv("PROSPERO_AUDIO");
    SDL_AudioSpec want = {
        .freq = rate, .format = AUDIO_S16SYS, .channels = 2, .samples = 512,
        .callback = az_host_callback, .userdata = s,
    };

    if (s->rate == rate || !e || !*e || !strcmp(e, "0")) {
        s->rate = rate;
        return;
    }
    if (s->host) {
        SDL_CloseAudioDevice(s->host);
    }
    s->host = 0;
    s->head = s->tail = 0;
    s->playing = false;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        s->host = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
    }
    if (s->host) {
        qemu_log("prospero-azalia: sound on this PC, driver %s, %u Hz\n",
                 SDL_GetCurrentAudioDriver(), rate);
        SDL_PauseAudioDevice(s->host, 0);
    } else {
        qemu_log("prospero-azalia: no sound on this PC: %s\n", SDL_GetError());
    }
#endif
    s->rate = rate;
}

static int32_t az_sample(const uint8_t *p, unsigned bits)
{
    /* 20, 24 and 32-bit samples fill the top of a 32-bit container */
    return bits == 0 ? (int8_t)(*p - 128) << 8 :
           bits == 1 ? (int16_t)lduw_le_p(p) : (int32_t)ldl_le_p(p) >> 16;
}

static void az_to_host(ProsperoAzalia *s, const uint8_t *p, uint32_t bytes,
                       uint16_t fmt)
{
    unsigned bits = extract32(fmt, 4, 3), ch = (fmt & 15) + 1;
    unsigned size = bits == 0 ? 1 : bits == 1 ? 2 : 4;
    bool silent = fmt & 0x8000;             /* a compressed stream */

    for (uint32_t n = bytes / (size * ch); n; n--, p += size * ch) {
        int32_t v[2] = { 0, 0 };

        for (unsigned c = 0; c < ch && !silent; c++) {
            int32_t x = az_sample(p + c * size, bits);

            if (c < 2) {
                v[c] += x;
            } else if (c == 2 && ch > 4) {  /* centre: both sides, -3 dB */
                v[0] += x * 181 / 256;
                v[1] += x * 181 / 256;
            } else if (c != 3) {            /* the others: their side */
                v[c & 1] += x * 181 / 256;
            }
        }
        if (ch == 1) {
            v[1] = v[0];
        }
        for (int c = 0; c < 2; c++) {
            v[c] = MAX(MIN(v[c], INT16_MAX), INT16_MIN);
            s->peak = MAX(s->peak, abs(v[c]));
        }
        if (s->dump) {
            int16_t w[2] = { cpu_to_le16(v[0]), cpu_to_le16(v[1]) };

            fwrite(w, sizeof(w), 1, s->dump);
        }
        if (s->host && s->head - qatomic_load_acquire(&s->tail) < AZ_RING) {
            s->ring[s->head & (AZ_RING - 1)][0] = v[0];
            s->ring[s->head & (AZ_RING - 1)][1] = v[1];
            qatomic_store_release(&s->head, s->head + 1);
        }
        s->frames++;
    }
    if (s->frames >= s->rate * 5) {
        qemu_log_mask(LOG_UNIMP, "prospero-azalia: %u frames, peak %d, lost %u ms, "
                      "merged interrupts %u, waiting %u, underruns %u, skips %u\n", s->frames,
                      s->peak, s->lost, s->merged, s->head - qatomic_read(&s->tail),
                      qatomic_xchg(&s->underruns, 0),
                      qatomic_xchg(&s->skips, 0));
        s->frames = s->lost = s->merged = 0;
        s->peak = 0;
        if (s->dump) {
            fflush(s->dump);
        }
    }
}

/* ---- the block trace ---- */

/*
 * The 13.20 kernel is loaded here, and keeps its pointer to the az driver's
 * softc at this offset. In the softc: the threads that sleep in write() on the
 * condition variable it waits on, and the blocks that ended since the last
 * write() woke (8c0210: two or more make it fail, "Audio Drop").
 */
#define AZ_KERNEL_PA    0xa150000u
#define AZ_SC_POINTER   0x3b224a0u
#define AZ_SC_WAITERS   0x70u
#define AZ_SC_BLOCKS    0x16cu
#define AZ_EVENTS       (1u << 15)

typedef struct AzEvent {
    int64_t ns;
    uint32_t value;
    char ev;
} AzEvent;

static struct {
    FILE *f;                        /* NULL: no trace */
    QemuMutex lock;
    QemuThread thread;
    AzEvent ev[AZ_EVENTS], out[AZ_EVENTS];
    unsigned n, dropped;
    bool quit;
} *az_trace;

bool prospero_audio_tracing(void)
{
    return az_trace;
}

void prospero_audio_trace(char ev, uint32_t value)
{
    int64_t ns;

    if (!az_trace) {
        return;
    }
    ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    QEMU_LOCK_GUARD(&az_trace->lock);
    if (az_trace->n == AZ_EVENTS) {
        az_trace->dropped++;
        return;
    }
    az_trace->ev[az_trace->n++] = (AzEvent){ ns, value, ev };
}

/* The guest physical addresses of the two softc words; false: not yet. */
static bool az_trace_resolve(hwaddr *waiters, hwaddr *blocks)
{
    uint64_t sc = 0;
    hwaddr page[2];
    const unsigned at[2] = { AZ_SC_WAITERS, AZ_SC_BLOCKS };

    address_space_read(&address_space_memory, AZ_KERNEL_PA + AZ_SC_POINTER,
                       MEMTXATTRS_UNSPECIFIED, &sc, sizeof(sc));
    sc = le64_to_cpu(sc);
    if (sc >> 47 != 0x1ffff) {
        return false;                       /* not a kernel address */
    }
    BQL_LOCK_GUARD();
    cpu_synchronize_state(first_cpu);
    for (unsigned i = 0; i < 2; i++) {
        page[i] = cpu_get_phys_page_debug(first_cpu, (sc + at[i]) & ~4095ull);
        if (page[i] == -1) {
            return false;
        }
        page[i] += (sc + at[i]) & 4095;
    }
    *waiters = page[0];
    *blocks = page[1];
    return true;
}

static void az_trace_flush(void)
{
    unsigned n, dropped;

    WITH_QEMU_LOCK_GUARD(&az_trace->lock) {
        n = az_trace->n;
        dropped = az_trace->dropped;
        memcpy(az_trace->out, az_trace->ev, n * sizeof(AzEvent));
        az_trace->n = az_trace->dropped = 0;
    }
    for (unsigned i = 0; i < n; i++) {
        fprintf(az_trace->f, "%" PRId64 " %c %u\n", az_trace->out[i].ns / 1000,
                az_trace->out[i].ev, az_trace->out[i].value);
    }
    if (dropped) {
        fprintf(az_trace->f, "# %u events lost\n", dropped);
    }
    fflush(az_trace->f);
}

/* Watches the softc (about every 0.5 ms) and writes the events to the file. */
static void *az_trace_thread(void *opaque)
{
    hwaddr waiters = 0, blocks = 0;
    uint32_t was_waiters = 0, was_blocks = 0;
    int64_t resolve_at = 0, flush_at = 0;
#ifdef _WIN32
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL,
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    LARGE_INTEGER due = { .QuadPart = -2000 };          /* 200 us */
#endif

    rcu_register_thread();
    while (!qatomic_read(&az_trace->quit)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

        /* The driver is attached once the guest has run the stream. */
        if (!waiters && qatomic_read(&az_trace->n) && now >= resolve_at) {
            resolve_at = now + NANOSECONDS_PER_SECOND;
            if (az_trace_resolve(&waiters, &blocks)) {
                prospero_audio_trace('S', 0);
            }
        }
        if (waiters) {
            uint32_t w = 0, b = 0;

            address_space_read(&address_space_memory, waiters,
                               MEMTXATTRS_UNSPECIFIED, &w, sizeof(w));
            address_space_read(&address_space_memory, blocks,
                               MEMTXATTRS_UNSPECIFIED, &b, sizeof(b));
            if (le32_to_cpu(w) != was_waiters) {
                was_waiters = le32_to_cpu(w);
                prospero_audio_trace('W', was_waiters);
            }
            if (le32_to_cpu(b) != was_blocks) {
                was_blocks = le32_to_cpu(b);
                prospero_audio_trace('C', was_blocks);
            }
        }
        if (now >= flush_at) {
            flush_at = now + NANOSECONDS_PER_SECOND / 4;
            az_trace_flush();
        }
#ifdef _WIN32
        if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(timer, INFINITE);
            continue;
        }
#endif
        g_usleep(200);
    }
    az_trace_flush();
#ifdef _WIN32
    if (timer) {
        CloseHandle(timer);
    }
#endif
    rcu_unregister_thread();
    return NULL;
}

static void az_trace_start(void)
{
    const char *path = getenv("PROSPERO_AUDIO_TRACE");
    FILE *f;

    if (!path || !*path || az_trace) {
        return;
    }
    f = fopen(path, "wb");
    if (!f) {
        warn_report("prospero-azalia: cannot write %s", path);
        return;
    }
    az_trace = g_malloc0(sizeof(*az_trace));
    qemu_mutex_init(&az_trace->lock);
    az_trace->f = f;
    qemu_thread_create(&az_trace->thread, "prospero-azt", az_trace_thread,
                       NULL, QEMU_THREAD_JOINABLE);
}

static void az_trace_stop(void)
{
    if (!az_trace) {
        return;
    }
    qatomic_set(&az_trace->quit, true);
    qemu_thread_join(&az_trace->thread);
    fclose(az_trace->f);
    qemu_mutex_destroy(&az_trace->lock);
    g_clear_pointer(&az_trace, g_free);
}

/* ---- streams ---- */

static uint32_t az_rate(uint16_t fmt)
{
    uint32_t base = fmt & 0x4000 ? 44100 : 48000;

    return base * (extract32(fmt, 11, 3) + 1) / (extract32(fmt, 8, 3) + 1);
}

/* Read the current descriptor; returns its length, 0 if it is not usable. */
static uint32_t az_descriptor(ProsperoAzalia *s, unsigned n, uint64_t *addr,
                              bool *ioc)
{
    const uint8_t *sd = s->r + AZ_SD(n);
    uint64_t list = ldq_le_p(sd + S_BDPL) & ~127ull;
    uint8_t d[16];
    uint32_t len;

    if (pci_dma_read(&s->parent_obj, list + 16 * s->st[n].entry, d,
                     sizeof(d)) != MEMTX_OK) {
        return 0;
    }
    *addr = ldq_le_p(d);
    len = ldl_le_p(d + 8);
    *ioc = ldl_le_p(d + 12) & 1;
    return len <= 1 * 1024 * 1024 ? len : 0;
}

static int64_t az_duration(uint16_t fmt, uint32_t bytes)
{
    unsigned bits = extract32(fmt, 4, 3);
    unsigned frame = ((fmt & 15) + 1) * (bits == 0 ? 1 : bits == 1 ? 2 : 4);

    return muldiv64(bytes / frame, NANOSECONDS_PER_SECOND, az_rate(fmt));
}

/* Play one descriptor. Returns how long it lasts, 0 if it cannot be played. */
static int64_t az_play(ProsperoAzalia *s, unsigned n, bool *irq)
{
    AzStream *st = &s->st[n];
    uint8_t *sd = s->r + AZ_SD(n);
    uint16_t fmt = lduw_le_p(sd + S_FMT);
    uint32_t lpib = ldl_le_p(sd + S_LPIB), len;
    uint64_t addr, dpl = ldq_le_p(s->r + R_DPL);
    bool ioc = false;
    int64_t dur;

    len = az_descriptor(s, n, &addr, &ioc);
    dur = az_duration(fmt, len);
    if (!dur) {
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-azalia: stream %u entry %u "
                      "has no usable length\n", n, st->entry);
        sd[S_STS] |= S_STS_DESE;
        return 0;
    }
    if (n == 0) {
        g_autofree uint8_t *buf = g_malloc0(len);

        az_host_open(s, az_rate(fmt));
        pci_dma_read(&s->parent_obj, addr, buf, len);
        az_to_host(s, buf, len, fmt);
    }
    lpib += len;
    if (st->entry >= sd[S_LVI] || lpib >= ldl_le_p(sd + S_CBL)) {
        st->entry = 0;
        lpib = 0;
    } else {
        st->entry++;
    }
    stl_le_p(sd + S_LPIB, lpib);
    if (dpl & 1) {
        uint32_t pos = cpu_to_le32(lpib);

        pci_dma_write(&s->parent_obj, (dpl & ~127ull) + 8 * n, &pos, 4);
    }
    if (ioc) {
        sd[S_STS] |= S_STS_BCIS;
        *irq = true;
    }
    /* 'B': a block (half the buffer) has been played; 'i': a descriptor */
    if (n == 0) {
        uint32_t half = ldl_le_p(sd + S_CBL) / 2;

        prospero_audio_trace(half && !(lpib % half) ? 'B' : 'i', lpib);
    }
    return dur;
}

/*
 * A block of sound that is a few ms late is lost. Both audio threads sleep
 * most of the time; they must not wait for the 16 vCPU threads.
 */
void prospero_audio_thread_priority(void)
{
#ifdef _WIN32
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST)) {
        qemu_log("prospero-azalia: thread priority not changed (%lu)\n",
                 GetLastError());
    }
#endif
}

/*
 * Sleep for `ns`, or for ever (-1), until az_kick(). A descriptor lasts
 * 1.33 ms and QEMU's own timers wait for whole milliseconds on Windows.
 */
static void az_wait(ProsperoAzalia *s, int64_t ns)
{
#ifdef _WIN32
    HANDLE h[2] = { s->kick, s->hrtimer };
    LARGE_INTEGER due = { .QuadPart = -(ns / 100) };

    if (ns == 0) {
        return;
    }
    if (ns < 0 || !s->hrtimer ||
        !SetWaitableTimer(s->hrtimer, &due, 0, NULL, NULL, FALSE)) {
        WaitForSingleObject(s->kick, ns < 0 ? INFINITE : 1);
        return;
    }
    WaitForMultipleObjects(2, h, FALSE, INFINITE);
#else
    qemu_sem_timedwait(&s->kick, ns < 0 ? 1000 : DIV_ROUND_UP(ns, SCALE_MS));
#endif
}

static void az_kick(ProsperoAzalia *s)
{
#ifdef _WIN32
    SetEvent(s->kick);
#else
    qemu_sem_post(&s->kick);
#endif
}

/* Run az_stream_work() at this time of the virtual clock (INT64_MAX: not). */
static void az_arm(AzStream *st, int64_t ns)
{
    if (st->timer) {
        if (ns == INT64_MAX) {
            timer_del(st->timer);
        } else {
            timer_mod(st->timer, ns);
        }
        return;
    }
    st->wake_ns = ns;
    if (!qemu_thread_is_self(&st->az->thread)) {
        az_kick(st->az);
    }
}

static bool az_irq_enabled(ProsperoAzalia *s, unsigned n, uint8_t enable)
{
    uint32_t mask = (1u << 31) | (1u << n);

    return (s->r[AZ_SD(n) + S_CTL] & enable) &&
           (ldl_le_p(s->r + R_INTCTL) & mask) == mask;
}

static bool az_waiting_ack(ProsperoAzalia *s, unsigned n)
{
    return (s->r[AZ_SD(n) + S_STS] & S_STS_BCIS) &&
           az_irq_enabled(s, n, S_CTL_IOCE);
}

static void az_update_irq(ProsperoAzalia *s)
{
    uint32_t sts = 0;

    /* HDA 1.0a, 3.3.15 and Fig. 4: local enables gate the matching
     * status bits into SIS. SIE and GIE mask delivery, not polling. */
    for (unsigned i = 0; i < AZ_STREAMS; i++) {
        uint8_t *sd = s->r + AZ_SD(i);

        if (sd[S_STS] & sd[S_CTL] & S_STS_MASK) {
            sts |= 1u << i;
        }
        if (s->st[i].held && !az_waiting_ack(s, i)) {
            /* Acknowledged or masked while the next descriptor waited. */
            s->st[i].held = false;
            if (sd[S_CTL] & S_CTL_RUN) {
                az_arm(&s->st[i], qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            }
        }
    }
    stl_le_p(s->r + R_INTSTS, sts ? sts | (1u << 31) : 0);
}

/*
 * next_ns is when the current descriptor ends. The az driver counts the
 * interrupts it handles (softc+0xa8, which /dev/azctl waits on: ioctl
 * 0xc00c5a02), four for each block, so each descriptor needs an interrupt of
 * its own, which the guest has seen before the next one comes: the next is
 * held, for up to 4 ms, until the status has been cleared.
 *
 * What is late is made up slowly, each descriptor at most 1/16 short: played
 * back to back, two blocks would end within one mix and write() would fail.
 * Time that is more than 20 ms behind is lost. Returns true to send an MSI.
 */
static bool az_stream_work(AzStream *st)
{
    ProsperoAzalia *s = st->az;
    unsigned n = st - s->st;
    uint8_t *sd = s->r + AZ_SD(n);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t played, dur;
    bool irq = false, msi = false;
    uint64_t addr;
    bool ioc;
    uint16_t fmt;

    st->held = false;
    if (!(sd[S_CTL] & S_CTL_RUN)) {
        return false;
    }
    if (now < st->due_ns) {
        az_arm(st, st->due_ns);
        return false;
    }
    if (az_waiting_ack(s, n)) {
        if (now < st->due_ns + 4 * SCALE_MS) {
            st->held = true;                    /* the ack arms it again */
            az_arm(st, st->due_ns + 4 * SCALE_MS);
            return false;
        }
        s->merged++;
        prospero_audio_trace('m', n);
    }
    /* Rebase only after checking the original ack deadline. Otherwise
     * setting due_ns to now restarts an expired 4 ms hold. */
    if (st->next_ns < now - 20 * SCALE_MS) {
        s->lost += (now - st->next_ns) / SCALE_MS;
        st->next_ns = st->due_ns = now;
    }
    /* what this one's end counts as, for the spacing of the next */
    played = MAX(st->due_ns, now - AZ_JITTER_NS);
    fmt = lduw_le_p(sd + S_FMT);
    if (!az_play(s, n, &irq)) {
        az_update_irq(s);
        return az_irq_enabled(s, n, S_CTL_DEIE) && msi_enabled(&s->parent_obj);
    }
    /* the end of the descriptor that starts now */
    dur = az_duration(fmt, az_descriptor(s, n, &addr, &ioc));
    st->next_ns += dur;
    st->due_ns = MAX(st->next_ns, played + dur - dur / 16);
    if (irq) {
        az_update_irq(s);
        msi = az_irq_enabled(s, n, S_CTL_IOCE) && msi_enabled(&s->parent_obj);
    }
    az_arm(st, st->due_ns);
    return msi;
}

/* With qtest, which steps the clock: in the main loop. */
static void az_stream_timer(void *opaque)
{
    AzStream *st = opaque;
    bool msi;

    WITH_QEMU_LOCK_GUARD(&st->az->lock) {
        msi = az_stream_work(st);
    }
    if (msi) {
        msi_notify(&st->az->parent_obj, 0);
    }
}

static void *az_thread(void *opaque)
{
    ProsperoAzalia *s = opaque;

    rcu_register_thread();
    prospero_audio_thread_priority();
    while (!qatomic_read(&s->quit)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), next = INT64_MAX;
        bool msi = false;

        WITH_QEMU_LOCK_GUARD(&s->lock) {
            for (unsigned i = 0; i < AZ_STREAMS; i++) {
                AzStream *st = &s->st[i];

                if (st->wake_ns <= now) {
                    st->wake_ns = INT64_MAX;
                    msi |= az_stream_work(st);
                }
                next = MIN(next, st->wake_ns);
            }
        }
        if (msi) {
            msi_notify(&s->parent_obj, 0);
        }
        az_wait(s, next == INT64_MAX ? -1 :
                MAX(next - qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 0));
    }
    rcu_unregister_thread();
    return NULL;
}

static void az_start(ProsperoAzalia *s, unsigned n)
{
    AzStream *st = &s->st[n];
    uint64_t addr;
    bool ioc;
    uint32_t len = az_descriptor(s, n, &addr, &ioc);

    st->next_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  az_duration(lduw_le_p(s->r + AZ_SD(n) + S_FMT), len);
    st->due_ns = st->next_ns;
    st->held = false;
    az_arm(st, st->due_ns);
}

static void az_stream_control(ProsperoAzalia *s, unsigned n, uint8_t old)
{
    uint8_t *sd = s->r + AZ_SD(n);
    uint8_t now = sd[S_CTL];

    if (now & S_CTL_SRST) {
        az_arm(&s->st[n], INT64_MAX);
        memset(sd, 0, 0x20);
        sd[S_CTL] = S_CTL_SRST;
        s->st[n].entry = 0;
    } else if (now & ~old & S_CTL_RUN) {
        uint16_t fmt = lduw_le_p(sd + S_FMT);

        qemu_log_mask(LOG_UNIMP, "prospero-azalia: stream %u runs, tag %u, "
                      "format 0x%04x (%u Hz, %u channels), %u bytes in %u "
                      "entries\n", n, sd[2] >> 4, fmt, az_rate(fmt),
                      (fmt & 15) + 1, ldl_le_p(sd + S_CBL), sd[S_LVI] + 1);
        az_start(s, n);
    } else if (old & ~now & S_CTL_RUN) {
        qemu_log_mask(LOG_UNIMP, "prospero-azalia: stream %u stops\n", n);
        az_arm(&s->st[n], INT64_MAX);
        if (s->dump) {
            fflush(s->dump);
        }
    }
}

/* ---- registers ---- */

static void az_clear(ProsperoAzalia *s)
{
    for (unsigned i = 0; i < AZ_STREAMS; i++) {
        az_arm(&s->st[i], INT64_MAX);
        s->st[i].entry = 0;
    }
    memset(s->r, 0, sizeof(s->r));
    memset(s->verb, 0, sizeof(s->verb));
    memset(s->format, 0, sizeof(s->format));
    stw_le_p(s->r + R_GCAP, AZ_STREAMS << 12 | 1);  /* 64-bit addresses */
    s->r[R_VMAJ] = 1;
    stw_le_p(s->r + R_OUTPAY, 0x3c);
    s->r[R_CORBSIZE] = s->r[R_RIRBSIZE] = 0x42;     /* 256 entries */
}

static uint64_t az_read(void *opaque, hwaddr off, unsigned size)
{
    ProsperoAzalia *s = opaque;
    uint64_t v = 0;

    if (off + size > AZ_REGS) {
        return 0;
    }
    QEMU_LOCK_GUARD(&s->lock);
    if (off == R_WALCLK) {
        return (uint32_t)muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 24,
                                  1000);
    }
    for (unsigned i = 0; i < size; i++) {
        v |= (uint64_t)s->r[off + i] << (8 * i);
    }
    return v;
}

static void az_write_byte(ProsperoAzalia *s, unsigned off, uint8_t v)
{
    if (off >= AZ_SD(0) && off < AZ_SD(AZ_STREAMS)) {
        unsigned n = (off - 0x80) / 0x20, f = off & 0x1f;
        uint8_t old = s->r[off];

        if (f == S_STS) {
            if (n == 0 && (s->r[off] & v & S_STS_BCIS)) {
                prospero_audio_trace('a', 0);       /* the guest saw it */
            }
            s->r[off] &= ~(v & S_STS_MASK);
            az_update_irq(s);
        } else if (f == S_CTL) {
            s->r[off] = v & 0x1f;
            az_stream_control(s, n, old);
            az_update_irq(s);
        } else if ((f >= S_LPIB && f < S_CBL) || f == 0x10 || f == 0x11) {
            return;                             /* read only */
        } else {
            s->r[off] = v;
        }
        return;
    }
    switch (off) {
    case R_GCTL:
        if (!(v & 1)) {
            az_clear(s);
        } else if (!(s->r[R_GCTL] & 1)) {
            s->r[R_GCTL] = 1;
            s->r[R_STATESTS] = 1;               /* codec 0 answers */
        }
        break;
    case R_STATESTS:
    case R_RIRBSTS:
        s->r[off] &= ~v;
        break;
    case R_CORBWP:
        s->r[off] = v;
        az_run_corb(s);
        break;
    case R_CORBCTL:
        s->r[off] = v & 3;
        az_run_corb(s);
        break;
    case R_CORBRP + 1:
    case R_RIRBWP + 1:
        if (v & 0x80) {
            s->r[off - 1] = 0;
        }
        break;
    case R_ICIS:
        if (v & 2) {
            s->r[off] &= ~2;
        }
        if (v & 1) {
            stl_le_p(s->r + R_ICII, az_codec(s, ldl_le_p(s->r + R_ICOI)));
            s->r[off] |= 2;
        }
        break;
    case R_INTCTL ... R_INTCTL + 3:
        s->r[off] = v;
        az_update_irq(s);
        break;
    case 0x0c ... 0x0d:
    case R_CORBL ... R_CORBL + 7:
    case R_RIRBL ... R_RIRBL + 7:
    case R_RIRBCTL:
    case 0x5a:
    case R_ICOI ... R_ICOI + 3:
    case R_DPL ... R_DPL + 7:
        s->r[off] = v;
        break;
    default:
        break;                                  /* read only */
    }
}

static void az_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ProsperoAzalia *s = opaque;

    if (off + size > AZ_REGS) {
        return;
    }
    QEMU_LOCK_GUARD(&s->lock);
    /* From the top: a status byte or an index's high half acts first. */
    for (int i = size - 1; i >= 0; i--) {
        az_write_byte(s, off + i, v >> (8 * i));
    }
}

static const MemoryRegionOps az_ops = {
    .read = az_read,
    .write = az_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void az_realize(PCIDevice *pd, Error **errp)
{
    ProsperoAzalia *s = PROSPERO_AZALIA(pd);
    const char *dump = getenv("PROSPERO_AUDIO_DUMP");

    qemu_mutex_init(&s->lock);

    pci_config_set_interrupt_pin(pd->config, 1);
    memory_region_init_io(&s->bar, OBJECT(s), &az_ops, s, "prospero-azalia",
                          AZ_BAR_BYTES);
    memory_region_enable_lockless_io(&s->bar);
    pci_register_bar(pd, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar);
    if (msi_init(pd, 0x50, 1, true, false, errp) < 0) {
        return;
    }
    for (unsigned i = 0; i < AZ_STREAMS; i++) {
        s->st[i].az = s;
        s->st[i].wake_ns = INT64_MAX;
        if (qtest_enabled()) {
            s->st[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, az_stream_timer,
                                          &s->st[i]);
        }
    }
    s->ring = g_malloc0(AZ_RING * sizeof(*s->ring));
    if (dump && *dump) {
        s->dump = fopen(dump, "wb");
    }
#ifdef _WIN32
    s->kick = CreateEvent(NULL, FALSE, FALSE, NULL);
    s->hrtimer = CreateWaitableTimerExW(NULL, NULL,
                                        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_ALL_ACCESS);
    if (!s->hrtimer) {
        warn_report("prospero-azalia: no precise timer, sound may be broken");
    }
#else
    qemu_sem_init(&s->kick, 0);
#endif
    if (!qtest_enabled()) {
        s->threaded = true;
        qemu_thread_create(&s->thread, "prospero-audio", az_thread, s,
                           QEMU_THREAD_JOINABLE);
    }
    az_clear(s);
    az_trace_start();
}

static void az_exit(PCIDevice *pd)
{
    ProsperoAzalia *s = PROSPERO_AZALIA(pd);

    if (s->threaded) {
        qatomic_set(&s->quit, true);
        az_kick(s);
        qemu_thread_join(&s->thread);
    }
    for (unsigned i = 0; i < AZ_STREAMS; i++) {
        timer_free(s->st[i].timer);
    }
    az_trace_stop();
#ifdef CONFIG_SDL
    if (s->host) {
        SDL_CloseAudioDevice(s->host);
    }
#endif
    if (s->dump) {
        fclose(s->dump);
    }
    g_free(s->ring);
}

static void az_reset(DeviceState *d)
{
    ProsperoAzalia *s = PROSPERO_AZALIA(d);

    QEMU_LOCK_GUARD(&s->lock);
    az_clear(s);
}

static int az_post_load(void *opaque, int version_id)
{
    ProsperoAzalia *s = opaque;

    for (unsigned i = 0; i < AZ_STREAMS; i++) {
        s->st[i].entry = 0;
        stl_le_p(s->r + AZ_SD(i) + S_LPIB, 0);
        if (s->r[AZ_SD(i) + S_CTL] & S_CTL_RUN) {
            az_start(s, i);
        }
    }
    return 0;
}

static const VMStateDescription az_vmstate = {
    .name = "prospero-azalia",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = az_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ProsperoAzalia),
        VMSTATE_UINT8_ARRAY(r, ProsperoAzalia, AZ_REGS),
        VMSTATE_UINT16_2DARRAY(verb, ProsperoAzalia, N_COUNT, 256),
        VMSTATE_UINT16_ARRAY(format, ProsperoAzalia, N_COUNT),
        VMSTATE_END_OF_LIST()
    }
};

static void az_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = az_realize;
    k->exit = az_exit;
    k->vendor_id = 0x1002;             /* ATI */
    k->device_id = 0x13ea;
    k->class_id = 0x0403;
    dc->desc = "Prospero HDMI audio controller";
    dc->vmsd = &az_vmstate;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, az_reset);
}

static const TypeInfo az_type = {
    .name = TYPE_PROSPERO_AZALIA,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ProsperoAzalia),
    .class_init = az_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    },
};

static void az_register_types(void)
{
    type_register_static(&az_type);
}

type_init(az_register_types)
