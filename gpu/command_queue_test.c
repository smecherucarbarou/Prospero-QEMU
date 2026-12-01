/* SPDX-License-Identifier: MIT */
#include "command_queue.h"
#include <stdio.h>
#include <string.h>
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr,"queue line %d\n",__LINE__); return 1; } } while(0)
static void put(unsigned char *p,uint64_t v,unsigned n) { for(unsigned i=0;i<n;++i){p[i]=v>>(8*i);} }
static void request(unsigned char *p,unsigned op,uint64_t seq,GpuResource h,uint64_t addr,uint64_t len,uint64_t dep)
{
    memset(p,0,80);put(p,0x31504750,4);put(p+4,1,2);put(p+6,op,2);put(p+8,80,4);put(p+16,seq,8);
    put(p+24,h.id,8);put(p+32,h.generation,8);put(p+40,addr,8);put(p+48,len,8);put(p+64,dep,8);
    if(op==GPU_BRIDGE_ALLOCATE){put(p+72,1,8);}
}
int main(void)
{
    GpuBackend *backend=NULL;GpuBackendConfig config={8*1024*1024,4096,5000000000};
    CHECK(gpu_backend_create(&config,&backend)==GPU_OK);
    unsigned char memory[8192], wire[80]; memset(memory,0x5a,4096);memset(memory+4096,0,4096);
    GpuGuestBridge bridge;GpuCommandQueue queue;GpuResource zero={0,0};uint64_t base=0x10000000;
    CHECK(gpu_bridge_init(&bridge,backend,&gpu_vulkan_memory_operations,memory,base,sizeof(memory))==GPU_OK);
    request(wire,GPU_BRIDGE_ALLOCATE,1,zero,base,4096,0);
    GpuBridgeReply reply=gpu_bridge_execute(&bridge,wire,80);CHECK(reply.status==GPU_OK);GpuResource handle=reply.resource;
    CHECK(gpu_queue_init(&queue,&bridge)==GPU_OK);
    request(wire,GPU_BRIDGE_UPLOAD,2,handle,base,4096,0);
    CHECK(gpu_queue_enqueue(&queue,wire,80)==GPU_OK);wire[6]=255; /* enqueued copy must survive */
    request(wire,GPU_BRIDGE_READBACK,3,handle,base+4096,4096,1);
    CHECK(gpu_queue_enqueue(&queue,wire,80)==GPU_OK);
    GpuSubmission result=gpu_queue_submit(&queue);
    CHECK(result.status==GPU_OK && result.commands_completed==2 && result.completion.value==1);
    CHECK(memcmp(memory,memory+4096,4096)==0);
    CHECK(gpu_queue_submit(&queue).status==GPU_INVALID_ARGUMENT); /* no duplicate submission */
    CHECK(gpu_queue_reset(&queue)==GPU_OK);
    request(wire,GPU_BRIDGE_UPLOAD,4,handle,base,4096,1);CHECK(gpu_queue_enqueue(&queue,wire,80)==GPU_OK);
    request(wire,GPU_BRIDGE_WAIT,5,zero,0,0,999);CHECK(gpu_queue_enqueue(&queue,wire,80)==GPU_OK);
    request(wire,GPU_BRIDGE_READBACK,6,handle,base+4096,4096,2);CHECK(gpu_queue_enqueue(&queue,wire,80)==GPU_OK);
    memset(memory+4096,0x77,4096);result=gpu_queue_submit(&queue);
    CHECK(result.status==GPU_INVALID_ARGUMENT && result.failed_index==1 && result.commands_completed==1);
    CHECK(result.completion.value==2 && memory[4096]==0x77); /* no execution beyond failed command */
    CHECK(gpu_queue_reset(&queue)==GPU_OK);
    request(wire,GPU_BRIDGE_RELEASE,7,handle,0,0,2);CHECK(gpu_queue_enqueue(&queue,wire,80)==GPU_OK);
    CHECK(gpu_queue_submit(&queue).status==GPU_OK);
    CHECK(gpu_bridge_close(&bridge)==GPU_OK);
    CHECK(gpu_queue_enqueue(&queue,wire,80)==GPU_INVALID_ARGUMENT);
    GpuBackendStats stats;CHECK(gpu_backend_stats(backend,&stats)==GPU_OK && stats.live_resources==0);
    CHECK(gpu_backend_destroy(backend)==GPU_OK);
    printf("{\"verified\":true,\"native_checks\":%u,\"gpu_roundtrip_bytes\":4096,\"failed_prefix_preserved\":true,\"ps5_commands_interpreted\":false}\n",checks);
    return 0;
}
