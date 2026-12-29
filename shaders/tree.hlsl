// The game's tree_vs and tree_shadow_vs once more, with sway in the wind. Used in their place only when the game's files are exactly the ones
// these were written after (src/tree.h). With a strength of 0 they give what the game's give: tools/tree_check.cpp compares them.
//   dxc -T vs_6_0 -E vs_tree / vs_tree_shadow
cbuffer Cam : register(b0, space1) { float4 V[133]; };  // the camera block; 62.y: strength of the sway (tree::kSway), unused by the game
cbuffer Draw : register(b1, space1) { uint first, tinted; };
ByteAddressBuffer Inst : register(t0, space0);  // 112 bytes each: model matrix, two colours, ..

float hash12(float2 p) {
    float3 q = frac(float3(p.x, p.y, p.x) * float3(0.1031, 0.1030, 0.0973));
    q += dot(q, q.yzx + 33.33);
    return frac((q.x + q.y) * q.z);
}

// p: place, o: foot of the tree, both relative to the game's camera; up: the tree's own upwards. Everything comes from the place alone, so that
// corners shared by several triangles, and the tree and its shadow, move together.
float3 sway(float3 p, float3 o, float3 up) {
    const float h = max(p.y - o.y, 0.0);
    const float s = V[62].y * smoothstep(0.80, 0.95, up.y * rsqrt(max(dot(up, up), 1e-12)))  // felled and falling ones do not
                  * smoothstep(1.0, 4.0, length(o.xz));                                       // nor the one being climbed
    if (s <= 0.0 || h <= 0.0) return p;
    const float t = V[17].z;
    const float2 w = o.xz + V[16].xz, d = float2(0.8, 0.6);
    const float ph = w.x * 0.11 + w.y * 0.07;  // the wind runs over the wood
    const float gust = 0.6 + 0.4 * sin(t * 0.23 - ph * 0.35);
    const float along = gust * (0.35 + 0.65 * sin(t * 1.15 - ph)) + 0.18 * sin(t * 2.3 - ph * 1.7), across = 0.35 * gust * sin(t * 0.83 - ph * 1.3);
    const float bend = 0.025 * h * h / (h + 6.0);  // 0.16 m at 10 m, 0.38 m at 20 m
    const float2 move = s * bend * (along * d + across * float2(-d.y, d.x));
    const float leaf = 0.03 * s * saturate((length(p.xz - o.xz) - 0.4) / 1.5) * gust;  // branches a little on their own
    const float3 at = p + V[16].xyz;
    const float2 r = float2(sin(t * 2.9 + dot(at, float3(1.3, 0.9, 1.1))), sin(t * 3.7 + dot(at, float3(0.9, 1.4, 1.7))));
    p.xz += move + leaf * r.x * d;
    p.y += leaf * r.y - 0.5 * dot(move, move) / max(h, 0.5);  // a bent tree is lower, not longer
    return p;
}

struct TreeIn { float3 p : TEXCOORD0; float3 n : TEXCOORD1; float4 c : TEXCOORD2; float3 e : TEXCOORD3; uint id : SV_InstanceID; };
struct TreeOut {
    float4 pos : SV_Position;
    float3 n : TEXCOORD0, col : TEXCOORD1, at : TEXCOORD2, lp : TEXCOORD3, ln : TEXCOORD4;
    nointerpolation float mat : TEXCOORD5;
    nointerpolation float4 a : TEXCOORD6, b : TEXCOORD7;
    float3 e : TEXCOORD8;
};
TreeOut vs_tree(TreeIn v) {
    const uint at = (first + v.id) * 112;
    const float4 m0 = asfloat(Inst.Load4(at)), m1 = asfloat(Inst.Load4(at + 16)), m2 = asfloat(Inst.Load4(at + 32)), m3 = asfloat(Inst.Load4(at + 48));
    const float4 k0 = asfloat(Inst.Load4(at + 64)), k1 = asfloat(Inst.Load4(at + 80));
    float4 w = m0 * v.p.x + m1 * v.p.y + m2 * v.p.z + m3;
    w.xyz = sway(w.xyz, m3.xyz, m1.xyz);
    const float3 len2 = max(float3(dot(m0.xyz, m0.xyz), dot(m1.xyz, m1.xyz), dot(m2.xyz, m2.xyz)), 1e-12);
    const float3 q = v.n / len2;
    TreeOut o;
    o.pos = V[0] * w.x + V[1] * w.y + V[2] * w.z + V[3] * w.w;
    o.n = m0.xyz * q.x + m1.xyz * q.y + m2.xyz * q.z;
    float3 c = tinted ? k1.xyz : k0.xyz;
    const float size = sqrt(len2.x), amount = k1.w;
    if (tinted && amount > 0.0) {  // the game's own variation: every tree and every block of it a slightly other hue
        const float r1 = hash12(floor((V[16].xz + m3.xz) * 2.0));
        const float3 b = floor(size * v.p / max(V[63].z, 0.05));
        const float r2 = hash12(float2(b.x + r1 * 97.0 + b.y * 13.7, b.y * 7.3 + r1 * 97.0 + b.z));
        const float turn = ((r2 * 2.0 - 1.0) * V[63].y + V[63].x * (r1 * 2.0 - 1.0)) * amount;
        if (turn != 0.0 && max(max(c.x, c.y), c.z) - min(min(c.x, c.y), c.z) > 0.35) {
            const float Y = dot(c, float3(0.299, 0.587, 0.114)), I = dot(c, float3(0.596, -0.274, -0.322)), Q = dot(c, float3(0.211, -0.523, 0.312));
            const float i = I * cos(turn) - Q * sin(turn), q2 = Q * cos(turn) + I * sin(turn);
            c = saturate(float3(Y + 0.956 * i + 0.621 * q2, Y - 0.272 * i - 0.647 * q2, Y - 1.106 * i + 1.703 * q2));
        }
    }
    o.col = c;
    o.at = w.xyz; o.lp = v.p; o.ln = v.n;
    o.mat = k0.w;
    o.a = float4(0.0, 0.0, 0.0, asfloat(Inst.Load(at + 96)));
    o.b = float4(0.0, 0.0, tinted ? 1.0 : 0.0, amount < 0.0 ? 0.0 : size);
    o.e = v.e;
    return o;
}

float4 vs_tree_shadow(float3 p : TEXCOORD0, float3 n : TEXCOORD1, float4 c : TEXCOORD2, uint id : SV_InstanceID) : SV_Position {
    const uint at = (first + id) * 112;
    const float4 m1 = asfloat(Inst.Load4(at + 16)), m3 = asfloat(Inst.Load4(at + 48));
    float4 w = asfloat(Inst.Load4(at)) * p.x + m1 * p.y + asfloat(Inst.Load4(at + 32)) * p.z + m3;
    w.xyz = sway(w.xyz, m3.xyz, m1.xyz);
    return V[8] * w.x + V[9] * w.y + V[10] * w.z + V[11] * w.w;
}

// for tools/tree_check.cpp: everything the vertex shaders give, as colours
struct Four { float4 a : SV_Target0, b : SV_Target1, c : SV_Target2, d : SV_Target3; };
Four fs_check0(TreeOut v) { Four o = {v.pos, float4(v.n, 1.0), float4(v.col, 1.0), float4(v.at, 1.0)}; return o; }
Four fs_check1(TreeOut v) { Four o = {float4(v.lp, v.mat), float4(v.ln, 1.0), v.a, v.b}; return o; }
Four fs_check2(float4 pos : SV_Position) { Four o = {pos, pos, pos, pos}; return o; }
