/* SPDX-License-Identifier: MIT */
#include "openminisyscore.h"

/* Resolved by RTLD via R_X86_64_GLOB_DAT against libkernel.sprx getpid and __error. */
__attribute__((section(".got_slot"), used))
volatile uint64_t g_libkernel_slots[2] = { 0, 0 };

int64_t omsc_sys6(int64_t num, int64_t a1, int64_t a2, int64_t a3,
                  int64_t a4, int64_t a5, int64_t a6)
{
    uint64_t stub = g_libkernel_slots[0] + 7;
    int64_t ret;
    register int64_t rcx __asm__("rcx") = a4;
    register int64_t r8  __asm__("r8")  = a5;
    register int64_t r9  __asm__("r9")  = a6;
    __asm__ volatile (
        "call *%2\n\t"
        : "=a"(ret), "+r"(rcx)
        : "m"(stub), "0"(num), "D"(a1), "S"(a2), "d"(a3), "r"(r8), "r"(r9)
        : "r10", "r11", "memory"
    );
    return ret;
}

int omsc_errno(void)
{
    uint64_t fn = g_libkernel_slots[1];
    if (!fn) {
        return -1;
    }
    int *ep = ((int *(*)(void))fn)();
    return ep ? *ep : -1;
}

size_t omsc_slen(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

void omsc_mzero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) {
        p[i] = 0;
    }
}

void omsc_mcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) {
        d[i] = s[i];
    }
}

void omsc_scpy(char *dst, const char *src, size_t cap)
{
    if (cap == 0) {
        return;
    }
    size_t i = 0;
    while (i + 1 < cap && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

void omsc_sleep_ms(int64_t ms)
{
    struct omsc_timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000LL;
    omsc_sys6(SYS_NANOSLEEP, (int64_t)&ts, 0, 0, 0, 0, 0);
}
