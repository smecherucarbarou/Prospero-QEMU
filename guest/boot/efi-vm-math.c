/* SPDX-License-Identifier: MIT
 * Authored host x86-64 probe, only deterministic integer arithmetic. */
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
extern void globe_vm_math(uint64_t *fields);
int main(void) {
    const uint64_t vectors[][4] = {
        {0,0x20000000,0x20000,7},
        {0x101000,0x200000,255,7},
        {0x1454e000,0x1ffe0000,1,2},
        {0x1000,0x2000,1,0},
        {0x3fff,0x8001,1,1},
        {0x4000,0x8000,1,3},
        {0x4000,0x8000,1,4},
        {0x4000,0x8000,1,5},
        {0x4000,0x8000,1,9},
        {0x4000,0x8000,1,10},
        {0xfec00000,0xfec01000,1,11},
        {UINT64_MAX-4095,UINT64_MAX,1,7},
        {0x1000,0x2000,UINT64_C(1)<<52,7},
        {0,0x4000,0,7},
        {0x1fffc000,0x20000000,4,7}
    };
    for (unsigned i=0;i<sizeof(vectors)/sizeof(vectors[0]);++i) {
        uint64_t fields[12]={0};
        for (unsigned n=0;n<4;++n) fields[n]=vectors[i][n];
        globe_vm_math(fields);
        for (unsigned n=0;n<12;++n) printf("%s%" PRIx64,n?",":"",fields[n]);
        putchar('\n');
    }
    return 0;
}
