/* SPDX-License-Identifier: MIT
 * guest BGRX scanout through the real Vulkan image backend. */
#include "backend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define REQUIRE(x) do{if(!(x)){fprintf(stderr,"framebuffer transfer failed, line %d\n",__LINE__);return 1;}}while(0)
static unsigned number(const char *s)
{
    char *end;unsigned long value=strtoul(s,&end,10);
    if(!*s || *end || value>16384){return 0;}return (unsigned)value;
}
int main(int argc,char **argv)
{
    REQUIRE(argc==6);unsigned width=number(argv[2]),height=number(argv[3]),stride=number(argv[4]);
    REQUIRE(width>=512 && width<=1600 && height>=384 && height<=1200 && stride>=width*4 && stride<=(width+256)*4);
    size_t packed=(size_t)width*height*4,raw_bytes=(size_t)stride*height;
    unsigned char *raw=malloc(raw_bytes),*rgba=malloc(packed),*back=malloc(packed);REQUIRE(raw&&rgba&&back);
    FILE *input=fopen(argv[1],"rb");REQUIRE(input);REQUIRE(fread(raw,1,raw_bytes,input)==raw_bytes && fgetc(input)==EOF);fclose(input);
    for(unsigned y=0;y<height;++y){for(unsigned x=0;x<width;++x){
        size_t a=(size_t)y*stride+x*4,b=((size_t)y*width+x)*4;
        rgba[b]=raw[a+2];rgba[b+1]=raw[a+1];rgba[b+2]=raw[a];rgba[b+3]=255;
    }}
    GpuBackend *backend=NULL;GpuBackendConfig config={32*1024*1024,packed,5000000000};
    REQUIRE(gpu_backend_create(&config,&backend)==GPU_OK);GpuResource image;
    REQUIRE(gpu_texture_allocate(backend,(GpuGuestRange){0x40000000,packed,1},width,height,&image)==GPU_OK);
    GpuCompletion token;REQUIRE(gpu_texture_upload(backend,image,rgba,packed,width*4,&token)==GPU_OK);
    REQUIRE(gpu_texture_readback(backend,image,back,packed,width*4,token)==GPU_OK);
    REQUIRE(memcmp(rgba,back,packed)==0);FILE *output=fopen(argv[5],"wb");REQUIRE(output);
    REQUIRE(fwrite(back,1,packed,output)==packed);REQUIRE(fclose(output)==0);
    REQUIRE(gpu_vulkan_memory_operations.release(backend,image,token)==GPU_OK);
    GpuBackendStats stats;REQUIRE(gpu_backend_stats(backend,&stats)==GPU_OK && stats.live_resources==0);
    REQUIRE(gpu_backend_destroy(backend)==GPU_OK);free(raw);free(rgba);free(back);
    printf("{\"guest_frame_roundtrip_verified\":true,\"width\":%u,\"height\":%u,\"bytes\":%zu,\"completion_token\":%llu,\"presentation_path\":\"QEMU SDL/pixman; Vulkan transfer validation only\",\"ps5_commands_interpreted\":false}\n",width,height,packed,(unsigned long long)token.value);
    return 0;
}
