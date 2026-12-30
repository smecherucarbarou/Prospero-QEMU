#version 450
/*
 * Prospero: write one sample of a multisampled depth target from rows whose
 * elements hold all samples of a pixel (gpu_vk_ms.c). Drawn once per sample.
 */
layout(push_constant) uniform Par { uint at, width, height, samples, z16, sample_no; } p;
layout(set = 0, binding = 0, std430) readonly buffer B { uint b[]; };

void main()
{
    uvec2 c = uvec2(gl_FragCoord.xy);
    uint i = (c.y * p.width + c.x) * p.samples + p.sample_no;

    if (p.z16 != 0u) {
        gl_FragDepth = float((b[p.at + (i >> 1)] >> ((i & 1u) * 16u)) & 0xffffu) / 65535.0;
    } else {
        gl_FragDepth = uintBitsToFloat(b[p.at + i]);
    }
    gl_SampleMask[0] = 1 << p.sample_no;
}
