/* SPDX-License-Identifier: MIT
 * real Vulkan image transfer, synthetic pixels. */
#include "backend.h"
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
static unsigned checks;
#define CHECK(x) do{++checks;if(!(x)){fprintf(stderr,"texture line %d\n",__LINE__);return 1;}}while(0)
int main(void)
{
    GpuBackend *b=NULL;GpuBackendConfig config={8*1024*1024,4096,5000000000};
    CHECK(gpu_backend_create(&config,&b)==GPU_OK);
    GpuGuestRange range={0x20000000,16*16*4,1};GpuResource texture={0,0};
    CHECK(gpu_texture_allocate(b,range,0,16,&texture)==GPU_INVALID_ARGUMENT);
    CHECK(gpu_texture_allocate(b,(GpuGuestRange){0x30000000,64*64*4,1},64,64,&texture)==GPU_OUT_OF_BUDGET);
    CHECK(gpu_texture_allocate(b,range,16,16,&texture)==GPU_OK);
    const GpuMemoryOperations *ops=&gpu_vulkan_memory_operations;
    GpuResource overlap;CHECK(ops->allocate(b,range,&overlap)==GPU_INVALID_ADDRESS);
    unsigned char pixels[16*80],output[16*80];memset(pixels,0x77,sizeof(pixels));memset(output,0xcc,sizeof(output));
    for(unsigned y=0;y<16;++y){for(unsigned x=0;x<64;++x){pixels[y*80+x]=(unsigned char)(x*13+y*7);}}
    CHECK(gpu_texture_readback(b,texture,output,sizeof(output),80,(GpuCompletion){0})==GPU_INVALID_ARGUMENT);
    GpuCompletion token={0};
    CHECK(gpu_texture_upload(b,texture,pixels,sizeof(pixels),63,&token)==GPU_INVALID_ARGUMENT);
    CHECK(gpu_texture_upload(b,texture,pixels,sizeof(pixels),80,&token)==GPU_OK && token.value==1);
    CHECK(gpu_texture_readback(b,texture,output,sizeof(output),80,(GpuCompletion){99})==GPU_INVALID_ARGUMENT);
    CHECK(gpu_texture_readback(b,texture,output,sizeof(output),80,token)==GPU_OK);
    bool exact=true,padding=true;
    for(unsigned y=0;y<16;++y){exact&=memcmp(pixels+y*80,output+y*80,64)==0;for(unsigned x=64;x<80;++x){padding&=output[y*80+x]==0xcc;}}
    CHECK(exact && padding);
    CHECK(ops->upload(b,texture,0,pixels,1024,&token)==GPU_INVALID_ARGUMENT);
    memset(pixels,0x34,sizeof(pixels));CHECK(gpu_texture_upload(b,texture,pixels,sizeof(pixels),80,&token)==GPU_OK && token.value==2);
    CHECK(gpu_texture_readback(b,texture,output,sizeof(output),80,token)==GPU_OK && output[0]==0x34);
    CHECK(gpu_texture_readback(b,texture,output,sizeof(output),SIZE_MAX,token)==GPU_INVALID_ARGUMENT);
    CHECK(gpu_invalidate_range(b,range)==GPU_OK);
    CHECK(gpu_texture_readback(b,texture,output,sizeof(output),80,token)==GPU_STALE_MAPPING);
    CHECK(gpu_texture_allocate(b,(GpuGuestRange){range.guest_physical_base,range.byte_length,2},16,16,&overlap)==GPU_OK);
    CHECK(overlap.generation!=texture.generation);
    CHECK(ops->release(b,overlap,token)==GPU_OK);
    GpuBackendStats stats;CHECK(gpu_backend_stats(b,&stats)==GPU_OK && stats.live_resources==0);
    CHECK(gpu_backend_destroy(b)==GPU_OK);
    printf("{\"verified\":true,\"native_checks\":%u,\"rgba8_texels\":256,\"row_padding_preserved\":true,\"ps5_commands_interpreted\":false}\n",checks);
    return 0;
}
