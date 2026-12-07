/* SPDX-License-Identifier: MIT */
/* Optional allocator observation, independently authored, default off.
 * Original 7.00 libkernel_sys: 18b16 opens /dev/dmem0, 19260 constructs
 * AllocateMainDirectMemory ioctl c0288011, 19530 releases with 80108002.
 * 196d0/19933 maps through mmap with the native alignment and GPU protection
 * flags; mmap syscall 477, munmap 73. No physical address is chosen by us,
 * no buffer is drawn or submitted,
 * and no allocation/authorization failure is converted into success.
 */
#include "openminisyscore.h"

typedef struct {
    uint64_t start, end, size, alignment;
    uint32_t memory_type, reserved;
} allocation;
_Static_assert(sizeof(allocation) == 40, "native direct-memory allocation envelope");

static void text(const char *s)
{
    omsc_sys6(SYS_WRITE,1,(int64_t)(uintptr_t)s,omsc_slen(s),0,0,0);
}

static void number(uint64_t n, unsigned radix)
{
    char buffer[24], reverse[24];
    unsigned length=0;
    do { reverse[length++]="0123456789abcdef"[n%radix]; n/=radix; } while(n);
    for(unsigned i=0;i<length;++i) buffer[i]=reverse[length-i-1];
    omsc_sys6(SYS_WRITE,1,(int64_t)(uintptr_t)buffer,length,0,0,0);
}

static int report(const char *operation, int64_t result)
{
    int error=result<0?omsc_errno():0;
    text("[OpenAvControl buffer probe] "); text(operation);
    text(" errno=");number(error,10);text("\n");
    return error;
}

void openav_buffer_probe(void)
{
    int64_t fd=omsc_sys6(SYS_OPEN,(int64_t)(uintptr_t)"/dev/dmem0",O_RDWR,0,0,0,0);
    if(report("open-dmem0",fd)) return;
    /* A 320x240x4 diagnostic candidate rounded to native 16 KiB alignment.
     * The kernel chooses the offset. Zero selects ordinary memory type;
     * no resource container, budget, identity or privilege is supplied here. */
    allocation request={0,0,0x4c000,0x4000,0,0};
    int64_t result=omsc_sys6(SYS_IOCTL,fd,0xc0288011,(int64_t)(uintptr_t)&request,0,0,0);
    if(!report("allocate-main",result)) {
        text("[OpenAvControl buffer probe] allocated offset=0x");number(request.start,16);
        text(" size=0x");number(request.size,16);text("\n");
        /* Original wrapper: an address hint, MAP_SHARED, 16 KiB alignment,
         * CPU R/W plus GPU R/W. No MAP_FIXED and no caller-selected GPU VMID.
         * An offset returned by AllocateMainDirectMemory is not a GPU VA or
         * a CPU physical address. Only the native mmap driver resolves it. */
        int64_t mapped=omsc_sys6(477,0x200000000,request.size,0x33,0x0e000001,fd,request.start);
        if(!report("map-cpu-gpu",mapped)) {
            /* Fault the allocation in through ordinary native CPU reads. mmap
             * alone may leave nonpresent PTEs. Read one word per native page;
             * do not fill pixels or assert display readiness. The separate
             * surface probe, when selected, exercises native registration.
             * A native fault/signal stays observable; there is no recovery HLE. */
            volatile const uint64_t *words=(volatile const uint64_t *)(uintptr_t)mapped;
            uint64_t checksum=0;
            for(uint64_t at=0;at<request.size;at+=0x4000) checksum^=words[at/sizeof(*words)];
            text("[OpenAvControl buffer probe] prefault-read-xor=0x");number(checksum,16);text("\n");
#ifdef OAV_NATIVE_SURFACE_PROBE
            extern void openav_surface_probe(uint64_t address, uint64_t size);
            openav_surface_probe((uint64_t)mapped,request.size);
#endif
            text("[OpenAvControl buffer probe] mapped va=0x");number((uint64_t)mapped,16);text("\n");
            /* Bounded optional observation window before normal cleanup. */
            int64_t delay[2]={1,0};
            omsc_sys6(SYS_NANOSLEEP,(int64_t)(uintptr_t)delay,0,0,0,0,0);
            /* The observer inspects the resulting native page tables here. */
            report("unmap",omsc_sys6(73,mapped,request.size,0,0,0,0));
        }
        uint64_t release[2]={request.start,request.size};
        report("release",omsc_sys6(SYS_IOCTL,fd,0x80108002,(int64_t)(uintptr_t)release,0,0,0));
    }
    report("close",omsc_sys6(SYS_CLOSE,fd,0,0,0,0,0));
#ifdef OAV_NATIVE_SURFACE_PROBE
    text("[OpenAvControl buffer probe] complete; diagnostic surface probe returned\n");
#else
    text("[OpenAvControl buffer probe] complete; no surface submitted\n");
#endif
}
