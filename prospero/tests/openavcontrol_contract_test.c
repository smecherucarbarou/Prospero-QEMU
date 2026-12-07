/* SPDX-License-Identifier: MIT */
/* Host-only boundary checks. No guest firmware or QEMU is executed here. */
#include <assert.h>
#include <string.h>

#define _start openav_guest_start
#include "../native/openavcontrol/src/main.c"
#undef _start

static unsigned calls;
static unsigned fail_call;
static uint32_t ioctls[16];
static uint32_t admin_methods[16];
static int32_t result;
static uint32_t result_count;
static uint64_t result_size;
static uint32_t first_output;
static uint32_t selector;
static uint32_t ticket;
static unsigned closed;
static uint8_t fake_mapping[0x4000];

int64_t omsc_sys6(int64_t num, int64_t a1, int64_t a2, int64_t a3,
                  int64_t a4, int64_t a5, int64_t a6)
{
    (void)a5;
    (void)a6;
    if (num == 477) return (intptr_t)fake_mapping;
    if (num == SYS_IOCTL) {
        assert(calls < 16);
        ioctls[calls] = (uint32_t)a2;
        admin_methods[calls] = a2 == 0x80208218 ? word((const uint8_t *)(uintptr_t)a3) : 0;
        if (admin_methods[calls] == 0x10) {
            const uint8_t *request = (const uint8_t *)(uintptr_t)a3;
            uint64_t payload;
            memcpy(&payload, request + 16, sizeof payload);
            const uint32_t *mode = (const uint32_t *)(uintptr_t)payload;
            assert(word(request + 12) == 84 && mode[7] == 1920 && mode[8] == 1080);
            assert((mode[17] & 0xffff) == 41 && mode[17] >> 16 == 3000);
        }
        return ++calls == fail_call ? -1 : 0;
    }
    if (num == 622) {
        if (a1 == 0x232) {
            const reply_args *reply = (const reply_args *)(uintptr_t)a4;
            result = reply->result;
            result_count = reply->count;
            const reply_output *out = (const reply_output *)(uintptr_t)reply->outputs;
            result_size = out ? out[0].size : 0;
            if (result_size >= 4) first_output = word((const uint8_t *)(uintptr_t)out[0].data);
        } else if (a1 == 0x242) {
            const uint8_t *reply = (const uint8_t *)(uintptr_t)a4;
            selector = word(reply);
            ticket = word(reply + 4);
            uint64_t outptr;
            memcpy(&outptr, reply + 16, sizeof outptr);
            const uint64_t *output = (const uint64_t *)(uintptr_t)outptr;
            assert(word(reply + 12) == 1 && output[1] == 4);
            result = (int32_t)word((const uint8_t *)(uintptr_t)output[0]);
        } else if (a1 == 0x444) {
            ++closed;
        }
        *(int32_t *)(uintptr_t)a3 = 0;
    }
    return 0;
}

int omsc_errno(void) { return 5; }
size_t omsc_slen(const char *s) { return strlen(s); }
void omsc_mzero(void *dest, size_t n) { memset(dest, 0, n); }
void omsc_mcpy(void *dest, const void *src, size_t n) { memcpy(dest, src, n); }

static void put32(unsigned offset, uint32_t value)
{
    memcpy(rx + offset, &value, sizeof value);
}

int main(void)
{
    uint8_t reply[OAV_RAW_EDID_SIZE];
    openav_hdmi_edid(reply);
    assert(reply[0] == 1 && !memcmp(reply + 1, "\0\xff\xff\xff\xff\xff\xff\0", 8));
    const uint8_t *edid = reply + 1;
    const uint8_t *dtd = edid + 54;
    assert((dtd[0] | (dtd[1] << 8)) == 14850);
    assert((dtd[2] | ((dtd[4] >> 4) << 8)) == 1920);
    assert((dtd[5] | ((dtd[7] >> 4) << 8)) == 1080);
    unsigned sum = 0;
    for (unsigned i = 0; i < 128; ++i) sum += edid[i];
    assert((sum & 255) == 0 && edid[126] == 0);

    assert(openav_program_sdr_mode(5, 6) == 0);
    assert(ioctls[0] == 0xc0089a0d && admin_methods[1] == 0x10);
    assert(admin_methods[calls - 1] == 0x11);
    calls = 0;
    fail_call = 1;
    assert(openav_program_sdr_mode(5, 6) == 5 && calls == 1);
    calls = 0;
    fail_call = 6; /* Timing failure after START. */
    assert(openav_program_sdr_mode(5, 6) == 5);
    for (unsigned i = 2; i < calls; ++i) assert(ioctls[i] != 0x80208218);

    session *client = &sessions[0];
    *client = (session){.active = 1, .kid = 13};
    packet_info sync = {.offset = 32, .kind = 0x8041, .kid = 13};
    put32(12, 0x36); put32(20, 1); put32(24, 4);
    assert(complete_sync(client, &sync) == 0);
    assert(result == AV_UNAVAILABLE && result_count == 1 && result_size == 0);
    hdmi_connected = 1;
    assert(complete_sync(client, &sync) == 0);
    assert(!result && result_count == 1 && result_size == 4 && first_output == 0);
    hdmi_connected = 0;
    put32(12, 0x15); put32(24, OAV_RAW_EDID_SIZE);
    assert(complete_sync(client, &sync) == 0 && result == AV_UNAVAILABLE);
    hdmi_connected = 1;
    assert(complete_sync(client, &sync) == 0 && !result && result_size == OAV_RAW_EDID_SIZE);
    put32(16, 1); put32(24, UINT32_MAX);
    assert(complete_sync(client, &sync) == 0 && result == INVALID);

    memset(rx, 0, sizeof rx);
    uint64_t object = (uintptr_t)client;
    memcpy(rx, &object, sizeof object);
    put32(8, 0x21); put32(12, 7); put32(16, 2);
    put32(20, 8); put32(24, 0x100); put32(32, 0x20);
    packet_info async = {.kind = 0x43, .kid = 13};
    dispatch(&async);
    assert(selector == 0x22 && ticket == 7 && result == UNSUPPORTED && closed == 1);
    put32(40, 6);
    dispatch(&async);
    assert(result == INVALID && closed == 2);
    return 0;
}
