/* SPDX-License-Identifier: MIT
 * binary synthetic request -> real Vulkan. */
#include "guest_bridge.h"
#include <stdio.h>
#include <string.h>
#define EXPECT(x) do { ++checks; if (!(x)) { fprintf(stderr,"Bridge failure line %d: %s\n",__LINE__,#x); return 1; } } while (0)
static void put(unsigned char *p, uint64_t v, unsigned n) { for (unsigned i=0;i<n;++i) { p[i]=v>>(8*i); } }
static void request(unsigned char *p, unsigned op, uint64_t seq, GpuResource h,
                    uint64_t address, uint64_t length, uint64_t offset, uint64_t dep, uint64_t generation)
{
    memset(p,0,80); put(p,0x31504750,4);put(p+4,1,2);put(p+6,op,2);put(p+8,80,4);
    put(p+16,seq,8);put(p+24,h.id,8);put(p+32,h.generation,8);put(p+40,address,8);
    put(p+48,length,8);put(p+56,offset,8);put(p+64,dep,8);put(p+72,generation,8);
}
int main(void)
{
    unsigned checks=0;
    GpuBackend *backend=NULL;
    GpuBackendConfig config={8*1024*1024,4096,UINT64_C(5000000000)};
    EXPECT(gpu_backend_create(&config,&backend)==GPU_OK);
    unsigned char window[65536],wire[80],reply_wire[48];
    memset(window,0,sizeof(window));
    for (unsigned i=0;i<4096;++i) { window[i]=(i*37)^0x5a; }
    GpuGuestBridge bridge;
    const uint64_t base=0x10000000;
    EXPECT(gpu_bridge_init(&bridge,backend,&gpu_vulkan_memory_operations,window,base,sizeof(window))==GPU_OK);
    GpuResource zero={0,0};
    request(wire,GPU_BRIDGE_ALLOCATE,1,zero,base,4096,0,0,1);
    GpuBridgeReply result=gpu_bridge_execute(&bridge,wire,80);
    EXPECT(result.status==GPU_OK);
    GpuResource handle=result.resource;
    EXPECT(handle.id!=0 && handle.generation!=0);
    EXPECT(gpu_bridge_encode_reply(&result,reply_wire,48)==GPU_OK);
    EXPECT(memcmp(reply_wire,"PGR1",4)==0);
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_INVALID_ARGUMENT); /* replay */
    request(wire,GPU_BRIDGE_UPLOAD,2,handle,base,4096,0,0,0);
    result=gpu_bridge_execute(&bridge,wire,80);
    EXPECT(result.status==GPU_OK && result.completion.value>0);
    uint64_t token=result.completion.value;
    request(wire,GPU_BRIDGE_READBACK,3,handle,base+4096,4096,0,token,0);
    result=gpu_bridge_execute(&bridge,wire,80);
    EXPECT(result.status==GPU_OK);
    EXPECT(memcmp(window,window+4096,4096)==0);
    request(wire,GPU_BRIDGE_WAIT,4,zero,0,0,0,token+999,0);
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_INVALID_ARGUMENT);
    request(wire,GPU_BRIDGE_READBACK,5,handle,UINT64_MAX-3,4096,0,token,0);
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_INVALID_ADDRESS);
    request(wire,GPU_BRIDGE_UPLOAD,6,handle,base,4096,UINT64_MAX,token,0);
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_INVALID_ARGUMENT);
    request(wire,999,7,zero,0,0,0,0,0);
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_UNSUPPORTED_PACKET);
    EXPECT(gpu_bridge_execute(&bridge,wire,79).status==GPU_INVALID_ARGUMENT);
    wire[0]^=1;
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_INVALID_ARGUMENT);
    request(wire,GPU_BRIDGE_RELEASE,8,handle,0,0,0,token,0);
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_OK);
    request(wire,GPU_BRIDGE_READBACK,9,handle,base+4096,4096,0,token,0);
    memset(window+4096,0xAA,4096);
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_STALE_MAPPING);
    EXPECT(window[4096]==0xAA);
    request(wire,GPU_BRIDGE_ALLOCATE,10,zero,base,4096,0,0,2);
    result=gpu_bridge_execute(&bridge,wire,80);
    EXPECT(result.status==GPU_OK && result.resource.generation!=handle.generation);
    GpuResource foreign;
    EXPECT(gpu_vulkan_memory_operations.allocate(backend,(GpuGuestRange){base+16384,4096,1},&foreign)==GPU_OK);
    request(wire,GPU_BRIDGE_RELEASE,11,foreign,0,0,0,token,0);
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_STALE_MAPPING);
    EXPECT(gpu_bridge_close(&bridge)==GPU_OK); /* release owned remaining resource */
    EXPECT(gpu_bridge_execute(&bridge,wire,80).status==GPU_INVALID_ARGUMENT);
    EXPECT(gpu_vulkan_memory_operations.release(backend,foreign,(GpuCompletion){token})==GPU_OK);
    GpuBackendStats stats;
    EXPECT(gpu_backend_stats(backend,&stats)==GPU_OK && stats.live_resources==0);
    EXPECT(gpu_backend_destroy(backend)==GPU_OK);
    printf("{\"verified\":true,\"native_checks\":%u,\"protocol\":\"ps5lab-memory-v1\",\"gpu_roundtrip_bytes\":4096,\"live_resources_before_destroy\":0,\"ps5_commands_interpreted\":false}\n",checks);
    return 0;
}
