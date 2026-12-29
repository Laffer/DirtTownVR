// air.hlsl - volumetric fog and clouds (src/air.h). Compiled to DXIL with dxc into src/air_*_dxil.h (see shaders/build.cmd).
// SDL GPU register layout: fragment textures/samplers t/s space2, fragment uniform buffers b space3.
struct AirParams {
    float4 rayC, rayX, rayY;    // the eye's view ray = C + x*X + y*Y (x, y -1..1, y up); its length along the view axis is 1
    float4 cam;                 // the eye in the world, w: time (s)
    float4 off;                 // the eye minus the game's camera (the shadow matrices start at that), w: 1 = shadow map bound
    float4 fog;                 // density at the ground (1/m), height it thins out over (m), ground height, patchiness 0..1
    float4 fog2;                // light shafts 0..1, how far it is marched (m), steps, 1 = fog on
    float4 cld;                 // cloud base (m), thickness (m), amount 0..1, 1 = clouds on
    float4 cld2;                // size of the pattern (m), edge softness, wind x, wind z (m/s)
    float4 cld3;                // steps, light steps, -, -
    float4 lit, shade;          // cloud colours in the sun and in shade
    float4 sunDir, sunCol, fogCol;
    float4 map;                 // cloud pattern map: centre x, z (moves with the wind), half size (m), 1 / its texels
    float4 size;                // low resolution w, h, full resolution w, h
    float4 shMain, shFar;       // the game's shadow map: main part, far part
    column_major float4x4 lightVP, farVP;
};
cbuffer A : register(b0, space3) { AirParams A; };

Texture2D<float4> T0 : register(t0, space2);  SamplerState S0 : register(s0, space2);
Texture2D<float4> T1 : register(t1, space2);  SamplerState S1 : register(s1, space2);
Texture2D<float4> T2 : register(t2, space2);  SamplerState S2 : register(s2, space2);
Texture3D<float4> T3 : register(t3, space2);  SamplerState S3 : register(s3, space2);

struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VOut vs_full(uint id : SV_VertexID) {
    VOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv.x * 2.0 - 1.0, 1.0 - o.uv.y * 2.0, 0.0, 1.0);
    return o;
}

// ---- the game's flat cloud pattern (sky_fs), so the clouds stand where the game's cloud shadows lie on the ground
float cellHash(float2 c) {
    float3 p = frac(float3(c.x, c.y, c.x) * float3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yzx + 33.33);
    return frac((p.x + p.y) * p.z);
}
float valueNoise(float2 p) {
    const float2 i = floor(p), f = frac(p), u = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(cellHash(i), cellHash(i + float2(1, 0)), u.x), lerp(cellHash(i + float2(0, 1)), cellHash(i + float2(1, 1)), u.x), u.y);
}
float fs_map(VOut v) : SV_Target0 {
    float2 p = (A.map.xy + (v.uv * 2.0 - 1.0) * A.map.z) / max(A.cld2.x, 1.0);
    float n = 0.0, a = 0.5;
    for (int i = 0; i < 3; i++) { n += valueNoise(p) * a; p = p * 2.03 + 17.0; a *= 0.5; }
    return n * 1.142857;
}

// ---- clouds
float cloudAt(float3 p, bool fine) {
    const float h = (p.y - A.cld.x) / A.cld.y;
    if (h <= 0.0 || h >= 1.0) return 0.0;
    const float2 q = p.xz + A.cld2.zw * A.cam.w;  // the pattern drifts with the wind
    const float n = T2.SampleLevel(S2, (q - A.map.xy) / (2.0 * A.map.z) + 0.5, 0).r;
    float e = n - 1.0 + A.cld.z + A.cld2.y * 0.5;        // over 0: cloud here
    e -= 0.40 * h * sqrt(h);                             // the thicker the pattern, the higher the cloud stands
    e -= 0.10 * saturate(1.0 - h / 0.10);                // rounded underside
    if (e <= -0.02) return 0.0;
    const float3 w = float3(q.x, p.y, q.y);
    const float3 lo = T3.SampleLevel(S3, w / 210.0, 0).rgb;
    e -= 0.26 * (1.0 - lo.g) + 0.10 * (lo.r - 0.5) - 0.12;
    if (fine) e -= 0.10 * (1.0 - T3.SampleLevel(S3, w / 61.0, 0).g) - 0.02;
    return saturate(e / 0.12);
}
float hg(float c, float g) { const float k = 1.0 + g * g - 2.0 * g * c; return (1.0 - g * g) / (k * sqrt(k)); }

// ---- the game's shadow map; p is relative to the game's camera
float sunAt(float3 p) {
    if (A.off.w < 0.5) return 1.0;
    float4 s = mul(A.lightVP, float4(p, 1.0));
    float2 u = float2(s.x, -s.y) * 0.5 + 0.5;
    if (all(u > 0.002) && all(u < 0.998) && s.z < 1.0) return T1.SampleLevel(S1, float2(u.x * A.shMain.x, u.y), 0).r > s.z - 0.0005 ? 1.0 : 0.0;
    if (A.shFar.x <= 0.0) return 1.0;
    s = mul(A.farVP, float4(p, 1.0));
    u = float2(s.x, -s.y) * 0.5 + 0.5;
    if (all(u > 0.004) && all(u < 0.996) && s.z < 1.0) return T1.SampleLevel(S1, float2(1.0 - A.shFar.w + u.x * A.shFar.w, 0.5 + 0.5 * u.y), 0).r > s.z - A.shFar.y ? 1.0 : 0.0;
    return 1.0;
}
float fogHeight(float y) { return exp(-max((y - A.fog.z) / A.fog.y, -0.5)); }
float fogAt(float3 p) {
    float d = fogHeight(p.y);
    if (A.fog.w > 0.0) {
        const float3 w = float3(p.x + A.cld2.z * 0.35 * A.cam.w, p.y * 1.7, p.z + A.cld2.w * 0.35 * A.cam.w);
        const float n = T3.SampleLevel(S3, w / 190.0, 0).r * 0.65 + T3.SampleLevel(S3, w / 47.0 + 0.37, 0).r * 0.35;
        d *= lerp(1.0, smoothstep(0.28, 0.72, n) * 2.0, A.fog.w);
    }
    return d;
}

struct AirOut { float4 c : SV_Target0; float d : SV_Target1; };  // c: light added, share of the scene that stays; d: distance along the view axis
AirOut fs_air(VOut v) {
    AirOut o;
    const float2 full = floor(v.uv * A.size.zw);
    const float vd = min(T0.Load(int3(int2(full), 0)).w, 60000.0);
    const bool sky = vd > 50000.0;
    const float3 r = A.rayC.xyz + (v.uv.x * 2.0 - 1.0) * A.rayX.xyz + (1.0 - v.uv.y * 2.0) * A.rayY.xyz;
    const float len = length(r);
    const float3 dir = r / len;
    const float dist = sky ? 30000.0 : vd * len;
    static const float bayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};  // smoothed away by fs_blur
    const uint2 px = uint2(v.pos.xy) & 3;
    const float j = (bayer[px.y * 4 + px.x] + 0.5) / 16.0;
    const float mu = dot(dir, A.sunDir.xyz);
    float3 L = 0.0;
    float T = 1.0;

    if (A.fog2.w > 0.5) {
        const float phase = 0.24 + 0.34 * pow(saturate(mu * 0.5 + 0.5), 8.0);  // brighter towards the sun
        const float3 sunL = A.sunCol.rgb * phase * A.fog2.x;
        const float end = min(dist, A.fog2.y);
        const int n = (int)A.fog2.z;
        float t0 = 0.0;
        for (int i = 0; i < n && T > 0.01; i++) {
            const float b = (i + 1.0) / n, t1 = end * b * b, t = lerp(t0, t1, j), dt = t1 - t0;
            const float3 p = dir * t;
            const float a = exp(-A.fog.x * fogAt(p + A.cam.xyz) * dt);
            const float s = A.fog2.x > 0.0 ? sunAt(p + A.off.xyz) : 1.0;
            L += T * (1.0 - a) * (A.fogCol.rgb + sunL * s);
            T *= a;
            t0 = t1;
        }
        if (dist > end) {  // the rest in one piece: even fog that thins out with the height
            const float y0 = A.cam.y + dir.y * end, dy = dir.y * (dist - end);
            const float h0 = fogHeight(y0), k = dy / A.fog.y;
            const float mean = abs(k) < 1e-3 ? h0 : (dy < 0.0 ? lerp(h0, fogHeight(y0 + dy), 0.5) : h0 * (1.0 - exp(-k)) / k);
            const float a = exp(-A.fog.x * mean * (dist - end));
            L += T * (1.0 - a) * (A.fogCol.rgb + sunL);
            T *= a;
        }
    }
    const float up = saturate((dir.y - 0.015) / 0.085), shown = up * up * (3.0 - 2.0 * up);  // fades out at the horizon like the game's
    if (sky && A.cld.w > 0.5 && shown > 0.0 && T > 0.01 && A.cam.y < A.cld.x) {
        const float t0 = (A.cld.x - A.cam.y) / dir.y, span = A.cld.y / dir.y;
        const int n = (int)A.cld3.x, m = (int)A.cld3.y;
        const float dt = span / n;
        const float sil = 0.05 * hg(mu, 0.75);
        float cT = 1.0;
        float3 cL = 0.0;
        for (int i = 0; i < n && cT > 0.02; i++) {
            const float3 p = A.cam.xyz + dir * (t0 + (i + j) * dt);
            const float d = cloudAt(p, true);
            if (d <= 0.0) continue;
            float tau = 0.0, ls = A.cld.y * 0.05, lt = ls;
            for (int k = 0; k < m; k++) { tau += cloudAt(p + A.sunDir.xyz * lt, false) * ls; ls *= 1.6; lt += ls; }
            tau *= 0.032;
            const float e = max(exp(-tau), 0.65 * exp(-0.3 * tau));  // light bounced inside keeps the shaded side from going black
            const float h = saturate((p.y - A.cld.x) / A.cld.y);
            const float3 c = lerp(A.shade.rgb * (0.86 + 0.22 * h), A.lit.rgb * 1.06, saturate(e * 1.12 - 0.06)) + A.sunCol.rgb * sil * exp(-tau * 0.8);
            const float a = exp(-d * 0.055 * min(dt, 60.0));
            cL += cT * (1.0 - a) * c;
            cT *= a;
        }
        cT = saturate((cT - 0.02) / 0.98);
        L += T * shown * cL;
        T *= lerp(1.0, cT, shown);
    }
    o.c = float4(L, T);
    o.d = vd;
    return o;
}

// 4 x 4 average over the dither pattern, only over pixels at about the same distance
float4 fs_blur(VOut v) : SV_Target0 {
    const int2 p = int2(v.pos.xy), hi = int2(A.size.xy) - 1;
    const float d = T1.Load(int3(p, 0)).r;
    float4 s = 0.0;
    float w = 0.0;
    for (int y = -2; y < 2; y++)
        for (int x = -2; x < 2; x++) {
            const int3 q = int3(clamp(p + int2(x, y), 0, hi), 0);
            const float k = max(1.0 - abs(T1.Load(q).r - d) / (0.08 * d + 0.3), 0.0) + 1e-4;
            s += T0.Load(q) * k;
            w += k;
        }
    return s / w;
}
// onto the full picture: the four nearest pixels of the small one, those at this pixel's distance first
float4 fs_up(VOut v) : SV_Target0 {
    const float d = min(T2.Load(int3(int2(v.pos.xy), 0)).w, 60000.0);
    const float2 f = v.uv * A.size.xy;  // fs_blur's average sits half a pixel up and to the left: cancels the half pixel of the centres
    const int2 b = int2(floor(f)), hi = int2(A.size.xy) - 1;
    const float2 t = frac(f);
    float4 s = 0.0;
    float w = 0.0;
    for (int i = 0; i < 4; i++) {
        const int2 o = int2(i & 1, i >> 1);
        const int3 q = int3(clamp(b + o, 0, hi), 0);
        const float2 g = lerp(1.0 - t, t, float2(o));
        const float k = (g.x * g.y + 1e-3) * (max(1.0 - abs(T1.Load(q).r - d) / (0.10 * d + 0.3), 0.0) + 1e-4);
        s += T0.Load(q) * k;
        w += k;
    }
    return s / w;
}
