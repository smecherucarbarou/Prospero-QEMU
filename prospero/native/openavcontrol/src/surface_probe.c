/* SPDX-License-Identifier: MIT */
/* Optional original 7.00 DCE contract exercise. Independently authored.
 * libSceVideoOut d0/3c1 creates a context with 80208218 method 1;
 * 80308217 methods 38/37 register attributes/buffer and method 1 closes
 * the owned context. The kernel selects ownership and the returned handle.
 * The separate flip probe uses original client 3890's method 36 envelope.
 */
#include "openminisyscore.h"

typedef struct {
    uint32_t method, port, bus, size;
    uint64_t output, flags;
} context_open;
typedef struct {
    uint32_t method, reserved, context, size;
    uint64_t payload, argument, output, output_size;
} context_request;
typedef struct {
    uint64_t unused;
    uint8_t reserved8, update, stereo, metadata;
    uint32_t pixel_format, tiling, pitch, width, height;
    uint16_t reserved20, flags;
    uint64_t client_sentinel;
    uint32_t metadata_type;
    uint64_t color, extra;
    uint8_t reserved40[32];
} __attribute__((packed)) surface_attributes;
typedef struct {
    uint64_t unused;
    uint32_t reserved8, group;
    uint64_t primary, secondary, metadata, reserved28;
} surface_buffer;
_Static_assert(sizeof(context_open)==32,"native context-open envelope");
_Static_assert(sizeof(context_request)==48,"native DCE request envelope");
_Static_assert(sizeof(surface_attributes)==0x60,"native attribute copyin size");
_Static_assert(offsetof(surface_attributes,color)==0x30,"native color offset");
_Static_assert(offsetof(surface_attributes,client_sentinel)==0x24,"native unaligned sentinel");
_Static_assert(sizeof(surface_buffer)==0x30,"native buffer copyin size");
#ifdef OAV_NATIVE_FLIP_PROBE
typedef struct {
    uint64_t unused;
    int64_t index;
    uint32_t mode, flags;
    uint64_t argument, sequence;
    uint32_t has_work, reserved2c;
    uint64_t work, reserved38, reserved40;
} surface_flip;
_Static_assert(sizeof(surface_flip)==0x48,"native flip copyin size");
#endif

static void text(const char *s)
{
    omsc_sys6(SYS_WRITE,1,(int64_t)(uintptr_t)s,omsc_slen(s),0,0,0);
}
static void number(uint64_t n,unsigned radix)
{
    char buffer[24],reverse[24];unsigned count=0;
    do { reverse[count++]="0123456789abcdef"[n%radix];n/=radix; } while(n);
    for(unsigned i=0;i<count;++i) buffer[i]=reverse[count-i-1];
    omsc_sys6(SYS_WRITE,1,(int64_t)(uintptr_t)buffer,count,0,0,0);
}
static int report(const char *operation,int64_t result)
{
    int error=result<0?omsc_errno():0;
    text("[OpenAvControl surface probe] ");text(operation);text(" errno=");number(error,10);text("\n");
    return error;
}
static int invoke(int fd,uint32_t handle,uint32_t method,void *payload,
                  uint32_t size,uint64_t argument,const char *name)
{
    context_request request={method,0,handle,size,(uintptr_t)payload,argument,0,0};
    return report(name,omsc_sys6(SYS_IOCTL,fd,0x80308217,(int64_t)(uintptr_t)&request,0,0,0));
}

#ifdef OAV_NATIVE_FLIP_PROBE
static void check_flip_completion(int fd, uint32_t handle)
{
    /* Method a returns the native status record. -1 in the leading
     * qword or buffer index +0x28 is the observed no-completion state.
     * This fresh context has exactly one submission for buffer zero. */
    uint64_t state[16] = {0};
    context_request status = {0xa, 0, handle, sizeof state,
                              (uintptr_t)state, 0, 0, 0};
    int observed = 0;
    for (unsigned attempt = 0; attempt < 50; ++attempt) {
        if (omsc_sys6(SYS_IOCTL, fd, 0x80308217,
                      (int64_t)(uintptr_t)&status, 0, 0, 0) < 0) {
            text("[OpenAvControl surface probe] status read errno=");
            number(omsc_errno(), 10); text("\n");
            return;
        }
        if (state[0] != UINT64_MAX && (uint32_t)state[5] == 0) {
            observed = 1;
            break;
        }
        omsc_sleep_ms(20);
    }
    text(observed ? "[OpenAvControl surface probe] native status reports buffer 0\n"
                  : "[OpenAvControl surface probe] timed out waiting for native flip status\n");
    text("[OpenAvControl surface probe] flip-status words=");
    for (unsigned i = 0; i < 16; ++i) {
        number(state[i], 16); text(i == 15 ? "\n" : " ");
    }
}
#endif

void openav_surface_probe(uint64_t address,uint64_t size)
{
    if(size<320*240*4) return;
    int64_t fd=omsc_sys6(SYS_OPEN,(int64_t)(uintptr_t)"/dev/dce",O_RDWR,0,0,0,0);
    if(report("open-dce",fd)) return;
    uint64_t handle=0;
    context_open request={1,0,0,8,(uintptr_t)&handle,0};
    if(!report("context-open",omsc_sys6(SYS_IOCTL,fd,0x80208218,(int64_t)(uintptr_t)&request,0,0,0))) {
        text("[OpenAvControl surface probe] native context=0x");number(handle,16);text("\n");
#ifdef OAV_NATIVE_FLIP_PROBE
        /* Original open backend 470..4c1 supplies the ordinary default 1.
         * Kernel 806f8cd0 accepts only 0/1 and stores context+30. */
        if(invoke(fd,(uint32_t)handle,0x40,0,0,1,"configure-context")) {
            invoke(fd,(uint32_t)handle,1,0,0,0,"context-close");
            report("close-dce",omsc_sys6(SYS_CLOSE,fd,0,0,0,0,0));
            return;
        }
#endif
        /* Original client 3170/8bd0/9d80/a380: ARGB8888, linear,
         * 320x240, pitch 320. The opaque -1 field is the client's sentinel,
         * not a process identity. Kernel validates this exact 0x60 record. */
        surface_attributes attributes={0};
        attributes.pixel_format=0x80000000;
        attributes.pitch=320;attributes.width=320;attributes.height=240;
        attributes.client_sentinel=UINT64_MAX;
        attributes.color=0x8000000000000000ull;
        if(!invoke(fd,(uint32_t)handle,0x38,&attributes,sizeof attributes,0,"register-attributes")) {
            /* Original client abc0: primary is the user VA, not the allocator
             * offset or a physical address. Kernel owns pinning/translation. */
            surface_buffer buffer={0};buffer.primary=address;
            if(!invoke(fd,(uint32_t)handle,0x37,&buffer,sizeof buffer,0,"register-buffer")) {
#ifdef OAV_NATIVE_FLIP_PROBE
                /* Original client 3890: index 0, mode 1, ordinary flags 1,
                 * first sequence 1, no GPU work pointer. Native queue, memory
                 * ownership and completion checks remain authoritative.
                 * The allocation is untouched: this is a diagnostic frame. */
                surface_flip flip={0};
                flip.mode=1;flip.flags=1;flip.sequence=1;
                uint64_t status=UINT64_MAX;
                context_request submit={0x36,0,(uint32_t)handle,sizeof flip,
                    (uintptr_t)&flip,0,(uintptr_t)&status,sizeof status};
                int submit_error = report("submit-buffer",omsc_sys6(SYS_IOCTL,fd,0x80308217,
                    (int64_t)(uintptr_t)&submit,0,0,0));
                text("[OpenAvControl surface probe] native submit result=0x");
                number(status,16);text("\n");
                if (!submit_error && status == 0) {
                    check_flip_completion(fd, (uint32_t)handle);
                }
#endif
            }
        }
        invoke(fd,(uint32_t)handle,1,0,0,0,"context-close");
    }
    report("close-dce",omsc_sys6(SYS_CLOSE,fd,0,0,0,0,0));
#ifdef OAV_NATIVE_FLIP_PROBE
    text("[OpenAvControl surface probe] complete; diagnostic submission attempted\n");
#else
    text("[OpenAvControl surface probe] complete; no flip submitted\n");
#endif
}
