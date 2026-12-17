// aim_depth.hlsl - v1.0.28: reads the eye's depth buffer at up to 64 pixels (the game's aim ray projected into the eye) for the
// spray can aim marker. Compiled to DXIL with dxc into src/aim_depth_dxil.h (see shaders/build.cmd); SDL GPU register layout:
// sampled textures t/s space0, read-write storage buffers u space1, uniform buffers b space2.
Texture2D<float> Depth : register(t0, space0);
SamplerState Smp : register(s0, space0);
RWStructuredBuffer<float> Outv : register(u0, space1);
cbuffer Pts : register(b0, space2) { float4 pts[32]; };  // two pixel positions per entry; negative = skip

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    const uint i = id.x;
    const float2 p = (i & 1) ? pts[i >> 1].zw : pts[i >> 1].xy;
    float d = -1.0;
    if (p.x >= 0.0 && p.y >= 0.0) d = Depth.Load(int3(int2(p), 0));
    Outv[i] = d;
}
