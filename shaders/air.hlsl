// air.hlsl - volumetric clouds and water reflections (src/air.h). Compiled to DXIL with dxc into src/air_*_dxil.h (see shaders/build.cmd).
// SDL GPU register layout: fragment textures/samplers t/s space2, fragment uniform buffers b space3.
struct AirParams {
    float4 rayC, rayX, rayY;    // the eye's view ray = C + x*X + y*Y (x, y -1..1, y up); its length along the view axis is 1
    float4 cam;                 // the eye in the world, w: time (s)
    float4 off;                 // the eye minus the game's camera (the shadow matrices start at that), w: 1 = shadow map bound
    float4 cld;                 // cloud base (m), thickness (m), amount 0..1, 1 = clouds on
    float4 cld2;                // size of the pattern (m), edge softness, wind x, wind z (m/s)
    float4 cld3;                // steps, light steps, clouds in reflections: 0 none, 1 the game's flat ones, 2 ours; the game's amount
    float4 lit, shade;          // cloud colours in the sun and in shade
    float4 sunDir, sunCol;      // sunCol.w: how dark the shadows of the clouds are, 0..1
    float4 map;                 // cloud pattern map: centre x, z (moves with the wind), half size (m), 1 / its texels
    float4 size;                // zw: full resolution w, h
    float4 shMain, shFar;       // the game's shadow map: main part, far part
    float4 invX, invY, invZ;    // from a place relative to the eye to x*z, y*z and z of the picture
    float4 wat;                 // water: extra mirror 0..1, size of the waves (slope), steps, angle of a pixel; steps 0 = off
    float4 skyLow, skyHigh;     // the game's sky; w: how fast it goes from low to high, haze density
    float4 skySun, haze;        // its sun; w: glow, how narrow. haze: tint near by
    float4 wsize;               // reflection picture w, h
    column_major float4x4 lightVP, farVP;
    float4 vm0, vm1, vm2;       // from the camera's axes to the world's
    float4 look;                // layers of cloud 1..3, rain on the water 0..1, wet shores, ground detail, each 0..1
    float4 look2;               // shine 0..1, nearest it is drawn (m), rays for each pixel of the mirrored picture
    float4 look3;               // yz: half-size picture w, h, w: angle of a full pixel
    float4 gnd;                 // light from the ground
    float4 veg;                 // light through leaves, patches of colour, each 0..1
    float4 dome;                // the pictures of the sky: how far the newer one is faded in, angle of a pixel of theirs, their width in pixels
    float4 domeA, domeB;        // where the eye was for the older and the newer one, w: when
};
cbuffer A : register(b0, space3) { AirParams A; };

Texture2D<float4> T0 : register(t0, space2);  SamplerState S0 : register(s0, space2);
Texture2D<float4> T1 : register(t1, space2);  SamplerState S1 : register(s1, space2);
Texture2D<float4> T2 : register(t2, space2);  SamplerState S2 : register(s2, space2);
Texture3D<float4> T3 : register(t3, space2);  SamplerState S3 : register(s3, space2);
Texture2D<float4> T4 : register(t4, space2);  SamplerState S4 : register(s4, space2);
Texture2D<float4> T5 : register(t5, space2);  SamplerState S5 : register(s5, space2);

// A picture of so many pixels through a soft filter that hides them (cubic B-spline, four linear samples).
float4 soft(Texture2D<float4> t, SamplerState l, float2 uv, float2 size) {
    const float2 p = uv * size - 0.5, i = floor(p), f = p - i, f2 = f * f, f3 = f2 * f;
    const float2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0, w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0, w3 = f3 / 6.0, w2 = 1.0 - w0 - w1 - w3;
    const float2 a = w0 + w1, b = w2 + w3, ua = (i - 0.5 + w1 / a) / size, ub = (i + 1.5 + w3 / b) / size;
    return (t.SampleLevel(l, ua, 0) * a.x + t.SampleLevel(l, float2(ub.x, ua.y), 0) * b.x) * a.y
         + (t.SampleLevel(l, float2(ua.x, ub.y), 0) * a.x + t.SampleLevel(l, ub, 0) * b.x) * b.y;
}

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
float pattern(float2 p) {
    float n = 0.0, a = 0.5;
    for (int i = 0; i < 3; i++) { n += valueNoise(p) * a; p = p * 2.03 + 17.0; a *= 0.5; }
    return n * 1.142857;
}
float2 fs_map(VOut v) : SV_Target0 {  // x: the game's pattern, y: one of our own, wider, for the layer above
    const float2 w = A.map.xy + (v.uv * 2.0 - 1.0) * A.map.z;
    return float2(pattern(w / max(A.cld2.x, 1.0)), pattern(float2(0.82 * w.x + 0.57 * w.y, 0.82 * w.y - 0.57 * w.x) / (2.3 * max(A.cld2.x, 1.0)) + 311.7));
}

// ---- clouds
// A layer of clouds: its lowest underside, how thick it is, how far undersides differ in height, 0 the lower one or 1 the one above it (m).
float4 lowLayer() { return float4(A.cld.x, A.cld.y, A.look.x > 1.5 ? 130.0 : 0.0, 0.0); }
float4 midLayer() { return float4(A.cld.x * 2.4 + A.cld.y + 130.0, 0.55 * A.cld.y + 30.0, 260.0, 1.0); }
// foot: size (m) of a pixel there. Detail smaller than that only flickers: its average instead.
float cloudAt(float3 p, bool fine, float foot, float4 lay) {
    const float2 q = p.xz + A.cld2.zw * A.cam.w;  // the pattern drifts with the wind
    const float2 m = T2.SampleLevel(S2, (q - A.map.xy) / (2.0 * A.map.z) + 0.5, 0).rg;
    const bool upper = lay.w > 0.5;
    const float h = (p.y - lay.x - lay.z * smoothstep(0.3, 0.7, upper ? m.x : m.y)) / lay.y;
    if (h <= 0.0 || h >= 1.0) return 0.0;
    float e = (upper ? m.y - 0.06 : m.x) - 1.0 + A.cld.z + A.cld2.y * 0.5;  // over 0: cloud here
    e -= 0.40 * h * sqrt(h);                             // the thicker the pattern, the higher the cloud stands
    e -= 0.10 * saturate(1.0 - h / 0.10);                // rounded underside
    if (e <= -0.02) return 0.0;
    const float3 w = float3(q.x, p.y, q.y);
    const float3 lo = T3.SampleLevel(S3, w / 210.0, 0).rgb;
    e -= lerp(0.02, 0.26 * (1.0 - lo.g) + 0.10 * (lo.r - 0.5) - 0.12, saturate(1.6 - foot / 25.0));
    const float k = fine ? saturate(1.5 - foot / 6.0) : 0.0;
    if (k > 0.0 && e < 0.24) e -= k * (0.16 * (1.0 - T3.SampleLevel(S3, w / 61.0, 0).g) - 0.08);
    const float k2 = fine ? saturate(1.5 - foot / 2.2) : 0.0;
    if (k2 > 0.0 && e > -0.05 && e < 0.20) e -= k2 * (0.11 * (1.0 - T3.SampleLevel(S3, w.zxy / 23.0, 0).g) - 0.058);
    if (fine) e -= 0.03;
    return saturate(e / (0.12 - 0.035 * A.shade.w)) * (upper ? 0.6 : 1.0);
}
// Clouds far away take on the colour of the sky in front of them (t: m), and are gone where the pattern map ends.
float cloudVeil(float t) { const float q = t / 7500.0; return 1.0 - exp(-q * sqrt(q)); }
float cloudShown(float t) { return 1.0 - smoothstep(8500.0, 13000.0, t); }
// The shadow the clouds throw at a place in the world, as the game's own shaders work it out: 1 = sun.
float cloudShade(float3 w) {
    if (A.sunCol.w <= 0.0 || A.cld.z <= 0.0) return 1.0;
    const float n = pattern((w.xz + A.sunDir.xz * (max(A.cld.x - w.y, 0.0) / max(A.sunDir.y, 0.1)) + A.cld2.zw * A.cam.w) / max(A.cld2.x, 1.0));
    const float e = max(A.cld2.y, 1e-3);
    return 1.0 - A.sunCol.w * smoothstep(0.0, 1.0, (n - 1.0 + A.cld.z + e) / (2.0 * e));
}
float3 skyAt(float3 d) {  // sky_fs without sun disc and clouds
    const float mu = saturate(dot(d, A.sunDir.xyz));
    const float k = pow(max(saturate(d.y), 1e-6), max(A.skyLow.w, 0.001));
    return lerp(A.skyLow.rgb, A.skyHigh.rgb, k) + A.skySun.rgb * (0.18 * pow(max(mu, 1e-6), 8.0) + A.skySun.w * pow(max(mu, 1e-6), max(A.haze.w, 0.1)));
}
float hg(float c, float g) { const float k = 1.0 + g * g - 2.0 * g * c; return (1.0 - g * g) / (k * sqrt(k)); }

// ---- the game's shadow map; p is relative to the game's camera
float mapSun(float3 p) {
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
float sunAt(float3 p) { return mapSun(p) * cloudShade(p - A.off.xyz + A.cam.xyz); }
// Thin streaks of ice far above, as a flat sheet: light (times its share) and share.
float4 wisps(float3 d) {
    const float base = A.cld.x * 7.0 + 600.0, t = (base - A.cam.y) / max(d.y, 0.01), show = 1.0 - smoothstep(14000.0, 30000.0, t);
    if (d.y < 0.03 || show <= 0.0) return 0.0;
    const float2 wd = normalize(A.cld2.zw + float2(1e-3, 0.0)), q = A.cam.xz + d.xz * t + A.cld2.zw * A.cam.w;
    const float2 u = float2(dot(q, wd), dot(q, float2(-wd.y, wd.x)));
    const float bend = T3.SampleLevel(S3, float3(u / 7300.0, 0.31), 0).r - 0.5;
    const float2 b = float2(u.x, u.y + 1500.0 * bend);
    const float where = T3.SampleLevel(S3, float3(u.yx / 15100.0, 0.77), 0).r, streak = T3.SampleLevel(S3, float3(b.x / 9800.0, b.y / 2600.0, 0.13), 0).r;
    const float thin = T3.SampleLevel(S3, float3(b.x / 3100.0, b.y / 640.0, 0.59), 0).r;
    const float a = show * 0.55 * smoothstep(0.42, 0.68, where + 0.25 * A.cld.z) * saturate(2.6 * (0.6 * streak + 0.4 * thin) - 0.95);
    const float mu = saturate(dot(d, A.sunDir.xyz));
    return float4(a * lerp(lerp(A.shade.rgb, A.lit.rgb, 0.8) + A.sunCol.rgb * 0.25 * pow(mu, 12.0), skyAt(d), 0.6 * cloudVeil(0.45 * t)), a);
}
// one layer along dir, in front of what is there already behind T; j: 0..1, a different place in the step for each pixel of the sky's picture.
// H: height of the cloud seen, times its share, and that share.
void cloudLayer(float3 dir, float j, float4 lay, int n, int m, inout float3 L, inout float T, inout float2 H) {
    const float t0 = (lay.x - A.cam.y) / dir.y, shown = cloudShown(t0);
    if (shown <= 0.0 || T < 0.01 || A.cam.y >= lay.x) return;
    const float mu = dot(dir, A.sunDir.xyz), sil = 0.05 * hg(mu, 0.75);
    const float dt = (lay.y + lay.z) / dir.y / n;
    float cT = 1.0, veil = 0.0, empty = 1.0, tau = 0.0, high = 0.0;
    bool lightNow = true;
    float3 cL = 0.0;
    for (int i = 0; i < n && cT > 0.02; i++) {
        const float at = t0 + (i + j) * dt, foot = max(at * A.dome.y, 0.2 * dt);  // nor detail finer than the steps
        const float3 p = A.cam.xyz + dir * at;
        const float d = cloudAt(p, true, foot, lay);
        if (d <= 0.0) { empty = 1.0; lightNow = true; continue; }
        float len = dt;
        if (empty > 0.5) {  // where the cloud begins, not where the step happened to land
            float lo = max(at - dt, t0), hi = at;
            for (int k = 0; k < 3; k++) { const float h = 0.5 * (lo + hi); if (cloudAt(A.cam.xyz + dir * h, true, foot, lay) > 0.0) hi = h; else lo = h; }
            len = at - hi + 0.5 * dt;
            empty = 0.0;
        }
        if (lightNow) {  // the sun's way through the cloud changes little from one step to the next: every other one will do
            float ls = lay.y * 0.05, lt = ls;
            tau = 0.0;
            for (int k = 0; k < m; k++) { tau += cloudAt(p + A.sunDir.xyz * lt, k < 1, foot, lay) * ls; ls *= 1.6; lt += ls; }
            tau *= 0.032 * (1.0 + 0.35 * A.shade.w);
        }
        lightNow = !lightNow;
        const float e = max(exp(-tau), (0.65 - 0.12 * A.shade.w) * exp(-0.3 * tau));  // light bounced inside keeps the shaded side from going black
        const float h = saturate((p.y - lay.x) / (lay.y + lay.z));
        const float3 c = lerp(A.shade.rgb * (0.86 - 0.06 * A.shade.w + (0.22 + 0.18 * A.shade.w) * h), A.lit.rgb * 1.06, saturate(e * 1.12 - 0.06)) + A.sunCol.rgb * sil * exp(-tau * 0.8);
        const float a = exp(-d * 0.055 * min(len, 60.0));
        veil += cT * (1.0 - a) * cloudVeil(at);
        high += cT * (1.0 - a) * p.y;
        cL += cT * (1.0 - a) * c;
        cT *= a;
    }
    const float full = 1.0 - cT;
    cT = saturate((cT - 0.02) / 0.98);
    if (full > 1e-4) {
        cL = lerp(cL * ((1.0 - cT) / full), (1.0 - cT) * skyAt(dir), veil / full);
        H += T * shown * (1.0 - cT) * float2(high / full, 1.0);
    }
    L += T * shown * cL;
    T *= lerp(1.0, cT, shown);
}
// The sky is drawn once for both eyes, as a picture that lies still in the world: the upper half of an octahedron, unfolded into a square
// (straight up in the middle, the horizon along the edges). A few rows of it each frame; meanwhile the last two finished ones are shown.
float3 domeDir(float2 uv) {
    const float2 e = uv * 2.0 - 1.0, p = 0.5 * float2(e.x + e.y, e.x - e.y);
    return normalize(float3(p.x, 1.0 - abs(p.x) - abs(p.y), p.y));
}
float2 domeUv(float3 d) { const float2 p = d.xz / (abs(d.x) + abs(d.y) + abs(d.z)); return 0.5 + 0.5 * float2(p.x + p.y, p.x - p.y); }
float lowMiddle() { return A.cld.x + 0.3 * (A.cld.y + lowLayer().z); }
struct DomeOut { float4 c : SV_Target0; float h : SV_Target1; };  // c: light added, share of the scene that stays; h: height of what is seen (m)
DomeOut fs_dome(VOut v) {
    DomeOut o;
    const float3 dir = domeDir(v.uv);
    float3 L = 0.0;
    float T = 1.0;
    static const float bayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};  // smoothed away by soft()
    const uint2 px = uint2(v.pos.xy) & 3;
    const float j = (bayer[px.y * 4 + px.x] + 0.5) / 16.0;
    float2 H = float2(0.02 * lowMiddle(), 0.02);
    if (dir.y > 0.01) {
        const int n = (int)A.cld3.x, m = (int)A.cld3.y;
        cloudLayer(dir, j, lowLayer(), n, m, L, T, H);
        if (A.look.x > 1.5) cloudLayer(dir, j, midLayer(), n / 2, 3, L, T, H);
        if (A.look.x > 2.5 && T > 0.01) { const float4 w = wisps(dir); L += T * w.rgb; H += T * w.a * float2(A.cld.x * 7.0 + 600.0, 1.0); T *= 1.0 - w.a; }
    }
    o.c = float4(L, T);
    o.h = H.x / H.y;
    return o;
}
// Where a picture taken from eye.xyz at the time eye.w shows the cloud that is seen along d now: the wind has carried it on and the eye has moved.
float2 domeThen(float3 d, float h, float4 eye) {
    const float3 p = A.cam.xyz + d * ((h - A.cam.y) / max(d.y, 0.004));
    float3 then = p - eye.xyz;
    then.xz += A.cld2.zw * (A.cam.w - eye.w);
    then.y = max(then.y, 1.0);
    return domeUv(then);
}
float4 domeLook(Texture2D<float4> c, Texture2D<float4> high, SamplerState s, float3 d, float4 eye) {
    const float h = soft(high, s, domeThen(d, lowMiddle(), eye), A.dome.z).r;
    return soft(c, s, domeThen(d, max(h, A.cam.y + 1.0), eye), A.dome.z);
}
// onto the full picture (light + scene * a). T0: normal / distance, T1, T2: the older picture of the sky and its heights, T4, T5: the newer
float4 fs_sky(VOut v) : SV_Target0 {
    if (T0.Load(int3(int2(v.pos.xy), 0)).w <= 50000.0) discard;
    const float3 d = normalize(A.rayC.xyz + (v.uv.x * 2.0 - 1.0) * A.rayX.xyz + (1.0 - v.uv.y * 2.0) * A.rayY.xyz);
    if (d.y <= 0.01) discard;
    return lerp(domeLook(T1, T2, S1, d, A.domeA), domeLook(T4, T5, S1, d, A.domeB), A.dome.x);
}

// ---- water. The game's shaders mix in a plain sky colour by the angle, as if the water were flat. This takes that out again and puts in
// what a rippled surface would mirror: the picture itself where the ray meets it, else the sky with its clouds.
bool isWater(float4 nd) { const float l = length(nd.xyz); return abs(l - 0.36) < 0.004 && nd.w < 50000.0; }  // air::markWater: the game writes 0.4 for water, but for some ground and machines too
float4 cloudsQuick(float3 d, float4 lay, int n) {  // for the mirror in the water: light (times its share) and share
    const float t0 = (lay.x - A.cam.y) / d.y, shown = cloudShown(t0), dt = (lay.y + lay.z) / d.y / n;
    if (shown <= 0.0 || A.cam.y >= lay.x) return 0.0;
    float T = 1.0;
    float3 L = 0.0;
    for (int i = 0; i < n && T > 0.03; i++) {
        const float3 p = A.cam.xyz + d * (t0 + (i + 0.5) * dt);
        const float a = 1.0 - exp(-cloudAt(p, false, 8.0, lay) * 0.055 * min(dt, 60.0));
        L += T * a * lerp(A.shade.rgb, A.lit.rgb, 0.35 + 0.6 * saturate((p.y - lay.x) / (lay.y + lay.z)));
        T *= 1.0 - a;
    }
    return shown * float4(lerp(L, (1.0 - T) * skyAt(d), cloudVeil(t0 + 0.3 * n * dt)), 1.0 - T);
}
float3 skyClouds(float3 d, float3 c) {
    if (A.cld3.z < 0.5 || d.y < 0.01 || A.cam.y >= A.cld.x) return c;
    if (A.cld3.z < 1.5) {  // the game's flat ones
        const float up = saturate((d.y - 0.015) / 0.085), shown = up * up * (3.0 - 2.0 * up);
        const float2 q = A.cam.xz + d.xz * ((A.cld.x - A.cam.y) / d.y) + A.cld2.zw * A.cam.w;
        const float n = T2.SampleLevel(S2, (q - A.map.xy) / (2.0 * A.map.z) + 0.5, 0).r;
        const float a = smoothstep(0.0, 1.0, (n - 1.0 + A.cld3.w + A.cld2.y * 0.5) / max(A.cld2.y, 1e-3));
        return lerp(c, lerp(A.shade.rgb, A.lit.rgb, smoothstep(0.0, 1.0, (0.85 - a) * 1.3333)), a * shown);
    }
    if (A.look.x > 2.5) { const float4 w = wisps(d); c = c * (1.0 - w.a) + w.rgb; }
    if (A.look.x > 1.5) { const float4 w = cloudsQuick(d, midLayer(), 6); c = c * (1.0 - w.a) + w.rgb; }
    const float4 w = cloudsQuick(d, lowLayer(), 10);
    return c * (1.0 - w.a) + w.rgb;
}
float3 noised(float2 p) {  // smooth noise and its slope
    const float2 i = floor(p), f = frac(p);
    const float2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0), du = 30.0 * f * f * (f * (f - 2.0) + 1.0);
    const float a = cellHash(i), b = cellHash(i + float2(1, 0)), c = cellHash(i + float2(0, 1)), d = cellHash(i + float2(1, 1)), k = a - b - c + d;
    return float3(a + (b - a) * u.x + (c - a) * u.y + k * u.x * u.y, du * (float2(b - a, c - a) + k * u.yx));
}
// Height (m, around 0) and slope of the surface at xz (world): five sizes of waves, the larger ones as two crossing trains, whose crests are longer than
// they are deep. foot: size of a pixel on the water, smaller waves are left out. gust: how rough the wind makes the short ones here.
float3 waves(float2 xz, float foot, int sizes, float gust) {
    static const float2 turn[5] = {float2(0.95, 0.31), float2(0.80, 0.60), float2(0.99, 0.14), float2(0.70, 0.71), float2(0.88, 0.47)};
    static const float slope[5] = {0.34, 0.46, 0.50, 0.55, 0.45};
    const float t = A.cam.w;
    const float2 wd = normalize(A.cld2.zw + float2(1e-3, 0.0)), wq = float2(-wd.y, wd.x);
    float3 o = 0.0;
    float len = 6.5;
    for (int i = 0; i < sizes; i++) {
        const float k = saturate(1.5 - 3.0 * foot / len) * slope[i] * (i < 2 ? 1.0 : gust);
        if (k > 0.0) {
            const float v = 0.55 * sqrt(len) * t;
            for (int m = 0; m < (i < 3 ? 2 : 1); m++) {
                const float2 d = wd * turn[i].x + wq * (m ? -turn[i].y : turn[i].y), q = float2(-d.y, d.x);
                const float3 n = noised(float2((dot(xz, d) - v) / len, dot(xz, q) / (2.2 * len)) + 7.3 * i + 31.7 * m);
                o += k * float3((n.x - 0.5) * len, d * n.y + q * (n.z / 2.2));
            }
        }
        len *= 0.42;
    }
    return o * A.wat.y;
}
// The surface seen at xz along dir, x: height, yzw: normal. The place slides along the ray by the height of the waves there, so they
// stand up and lie at their own distance for each eye.
float4 surface(float2 xz, float3 dir, float dist) {
    const float foot = dist * A.wat.w / -dir.y;
    const float2 wind = A.cld2.zw * (0.12 * A.cam.w);
    const float gust = lerp(0.35, 1.45, smoothstep(0.25, 0.75, noised((xz - wind) / 19.0).x));  // calm and rough patches
    const float2 slide = dir.xz / max(-dir.y, 0.22);
    const float2 q = xz - slide * waves(xz, foot, 2, gust).x;
    const float3 w = waves(q, foot, 5, gust);
    return float4(w.x, normalize(float3(-w.y, 1.0, -w.z)));
}
float3 toPic(float3 p) { return float3(dot(A.invX.xyz, p), dot(A.invY.xyz, p), dot(A.invZ.xyz, p)); }
float2 picUv(float3 q) { return float2(0.5 + 0.5 * q.x / q.z, 0.5 - 0.5 * q.y / q.z); }
float edge(float2 uv) { const float2 e = saturate(min(uv, 1.0 - uv) / 0.14); return e.x * e.y; }
float depthAt(float2 uv) { return T0.Load(int3(int2(min(uv * A.size.zw, A.size.zw - 1.0)), 0)).w; }

// the mirrored light at one place of the picture; a: 1 = water here. j: 0..1, where in its steps the ray looks.
// T0 normal / distance, T1 shadow map, T2 cloud pattern, T3 noise, T4 scene
float4 mirrorAt(float2 at, float j) {
    const float4 nd = T0.Load(int3(int2(floor(at * A.size.zw)), 0));
    if (!isWater(nd)) return 0.0;
    const float3 r = A.rayC.xyz + (at.x * 2.0 - 1.0) * A.rayX.xyz + (1.0 - at.y * 2.0) * A.rayY.xyz;
    const float3 P = r * nd.w, dir = normalize(r);
    if (dir.y > -0.002) return 0.0;  // seen from below
    const float dist = length(P);
    float3 R = reflect(dir, surface(P.xz + A.cam.xz, dir, dist).yzw);
    R.y = max(R.y, 0.015);
    R = normalize(R);
    float3 c = skyClouds(R, skyAt(R));
    const float3 far = toPic(R);
    if (far.z > 0.02) {  // the picture in that direction, when it is the sky or far away
        const float2 uv = picUv(far);
        if (all(uv > 0.0) && all(uv < 1.0) && depthAt(uv) > max(300.0, 4.0 * nd.w)) c = lerp(c, min(T4.SampleLevel(S4, uv, 0).rgb, 4.0), edge(uv));
    }
    const float3 a = toPic(P + float3(0.0, 0.01 + 0.002 * dist, 0.0)), g = toPic(R);
    float L = 1500.0;
    if (a.z + g.z * L < 0.1) L = (0.1 - a.z) / min(g.z, -1e-5);
    const float3 b = a + g * max(L, 0.0);
    if (a.z > 0.1 && b.z > 0.05) {
        const float2 ua = picUv(a), ub = picUv(b), d = ub - ua;
        float m = 1.0;  // up to the edge of the picture
        if (d.x > 1e-6) m = min(m, (1.0 - ua.x) / d.x); else if (d.x < -1e-6) m = min(m, -ua.x / d.x);
        if (d.y > 1e-6) m = min(m, (1.0 - ua.y) / d.y); else if (d.y < -1e-6) m = min(m, -ua.y / d.y);
        m = saturate(m);
        const float ka = 1.0 / a.z, kb = 1.0 / b.z;
        const int n = (int)A.wat.z;
        float s0 = 0.0, z0 = a.z;
        bool behind = false;
        for (int i = 0; i < n; i++) {
            const float s = m * (i + j) / n, z = 1.0 / lerp(ka, kb, s), df = z - depthAt(ua + d * s);
            if (df > 0.0 && (!behind || df < 0.25 + 0.03 * z + 1.5 * abs(z - z0))) {  // it went behind something in this step, or is just behind: where exactly?
                float lo = s0, hi = s;
                for (int k = 0; k < 6; k++) {
                    const float h = 0.5 * (lo + hi);
                    if (1.0 / lerp(ka, kb, h) > depthAt(ua + d * h)) hi = h; else lo = h;
                }
                float zh = 1.0 / lerp(ka, kb, hi);
                float2 uv = ua + d * hi;
                if (abs(zh - depthAt(uv)) >= 0.25 + 0.03 * zh && df < 0.25 + 0.03 * z + 1.5 * abs(z - z0)) { zh = z - df; uv = ua + d * s; }  // it came out from behind something: what it meets there
                if (abs(zh - depthAt(uv)) < 0.25 + 0.03 * zh) {
                    c = lerp(c, min(T4.SampleLevel(S4, uv, 0).rgb, 4.0), edge(uv) * saturate((g.z + 0.5) * 3.0));
                    break;
                }
            }
            s0 = s; z0 = z; behind = df > 0.0;
        }
    }
    const float mu = saturate(dot(R, A.sunDir.xyz));
    if (mu > 0.95) c += A.sunCol.rgb * (3.0 * pow(mu, 1500.0) + 0.45 * pow(mu, 220.0)) * sunAt(P + A.off.xyz);  // the sun on the ripples
    return float4(c, 1.0);
}
// The small picture: the average of a few rays, each a little beside the others, so the edges of what is mirrored are no staircases.
float4 fs_water(VOut v) : SV_Target0 {
    static const float2 beside[4] = {float2(-0.25, -0.25), float2(0.25, 0.25), float2(0.25, -0.25), float2(-0.25, 0.25)};
    const int n = (int)A.look2.z;
    float4 s = 0.0;
    for (int i = 0; i < n; i++) s += mirrorAt(v.uv + beside[i] / A.wsize.xy, (i + 0.5) / n);
    return s / n;  // light times the share of water, and that share
}
// onto the full picture (light + scene * a). T0: the small picture, T1: normal / distance
// The slope (x, z) that raindrops give the surface at xz (world): in every cell of six grids now and then a drop falls, and a ring runs outward and
// dies away. Two sizes. foot: size of a pixel there; rings finer than that are left out. s: how hard it rains.
float2 rings(float2 xz, float foot, float s) {
    float2 o = 0.0;
    for (int l = 0; l < 6; l++) {
        const bool big = l < 3;
        const float cell = big ? 0.62 : 0.27, wide = big ? 0.026 : 0.014, k = saturate(1.6 - foot / wide);
        if (k <= 0.0) continue;
        const float2 p = (l & 1 ? float2(xz.y, -xz.x) : xz) / cell + float2(0.37, 0.71) * l, i = floor(p);
        const float t = A.cam.w / (big ? 1.15 : 0.6) + cellHash(i + 19.7 * l), turn = fmod(floor(t), 61.0), age = frac(t);
        const float2 c = i + 3.1 * turn + 7.3 * l;
        if (cellHash(c + 0.5) > 0.12 + 0.88 * s) continue;
        const float2 d = (p - i - 0.35 - 0.3 * float2(cellHash(c + 11.3), cellHash(c + 23.9))) * cell;
        const float len = length(d), x = (len - 0.33 * cell * age) / wide;
        if (abs(x) > 2.2) continue;
        const float2 q = d / max(len, 1e-3) * (k * 0.55 * (1.0 - age) * (1.0 - age) * exp(-x * x) * cos(2.6 * x) * saturate(len / 0.01));
        o += l & 1 ? float2(-q.y, q.x) : q;
    }
    return o;
}
// The small picture there, a: how much of it is water.
float4 mirrored(float2 uv, float3 was) {
    const float4 s = soft(T0, S0, uv, A.wsize.xy);
    return s.a > 1e-3 ? float4(s.rgb / s.a, s.a) : float4(was, 0.0);
}
float4 fs_wmix(VOut v) : SV_Target0 {
    const float4 nd = T1.Load(int3(int2(v.pos.xy), 0));
    if (!isWater(nd)) discard;
    const float3 r = A.rayC.xyz + (v.uv.x * 2.0 - 1.0) * A.rayX.xyz + (1.0 - v.uv.y * 2.0) * A.rayY.xyz;
    const float3 P = r * nd.w, dir = normalize(r);
    if (dir.y > -0.002) discard;
    const float3 flat = float3(dir.x, -dir.y, dir.z), was = skyAt(flat);
    const float dist = length(P);
    const float4 w = surface(P.xz + A.cam.xz, dir, dist);
    float3 n = w.yzw, now = mirrored(v.uv, was).rgb;
    if (A.look.y > 0.0) {  // rain: rings close by; further away, where they are too small to see, the many of them blur what the water mirrors
        const float foot = dist * A.look3.w / sqrt(-dir.y);
        const float2 g = rings(P.xz + A.cam.xz, foot, A.look.y);
        if (any(g != 0.0)) {
            n = normalize(n + float3(-g.x, 0.0, -g.y));
            const float3 q = toPic(P - float3(g.x, 0.0, g.y) * min(1.3 * dist, 6.0));  // a tilted surface shows what its neighbour mirrors
            const float2 uv = q.z > 0.1 ? picUv(q) : v.uv;
            if (all(uv > 0.0) && all(uv < 1.0)) { const float4 m = mirrored(uv, was); now = lerp(now, m.rgb, saturate(m.a * 2.0)); }
        }
        now = lerp(now, lerp(was, skyAt(float3(dir.x, 0.35, dir.z)), 0.5), 0.45 * A.look.y * smoothstep(0.006, 0.04, foot));
    }
    const float f0 = min(0.02 + 0.98 * pow(1.0 - saturate(-dir.y), 5.0), 0.995);
    float f1 = 0.02 + 0.98 * pow(1.0 - saturate(dot(-dir, n)), 5.0);
    const float graze = 1.0 - saturate(dot(-dir, n));
    f1 = min(f1 + (1.0 - f1) * A.wat.x * lerp(0.6, 1.5, graze * graze), 0.995);  // less mirror looking down, more along the water
    // the water itself: lighter where a wave leans to the sun and at its top, darker in the troughs
    const float body = clamp(1.0 + 1.6 * dot(n.xz, A.sunDir.xz) + 1.2 * w.x, 0.6, 1.5);
    const float a = body * (1.0 - f1) / (1.0 - f0), clear = exp(-1.442695 * 0.693147 * dist * A.skyHigh.w);
    const float3 hz = skyAt(float3(dir.x, 0.0, dir.z)) * lerp(1.0, A.haze.rgb, saturate(5.0 * clear));
    return float4(clear * (f1 * now - a * f0 * was) + (1.0 - clear) * (1.0 - a) * hz, a);
}

// ---- looks (v1.1.8-test8): wet shores, ground detail, shine, plants. A half-size pass finds the wetness and the sun on metal and leaves;
// fs_lblur smooths them; fs_lmix puts them on the full picture as light + scene * a.
float len3(float4 nd) { return length(nd.xyz); }
static const float kLongest = 4.0;  // what the game highlights (the machine within reach) is 1.5 long and more: 1 + half its kind of highlight
bool isGround(float l) { return abs(l - 0.38) < 0.003; }                         // air::kGroundMark
// k: the scene's alpha as air::markKind leaves it (1: nothing special). The normals' lengths say nothing here: the game keeps the weight of its ink in them.
float kindOf(float a) { const float q = round(a * 4.0); return q > 0.5 && q < 3.5 && abs(a * 4.0 - q) < 0.08 ? q : 0.0; }
bool isTree(float k) { return k == 1.0; }     // air::kTreeMark
bool isMachine(float k) { return k == 2.0; }  // air::kMachineMark
bool isGrass(float k) { return k == 3.0; }    // air::kGrassMark
float3 rayAt(float2 uv) { return A.rayC.xyz + (uv.x * 2.0 - 1.0) * A.rayX.xyz + (1.0 - uv.y * 2.0) * A.rayY.xyz; }
float3 worldN(float3 n) { return normalize(float3(dot(A.vm0.xyz, n), dot(A.vm1.xyz, n), dot(A.vm2.xyz, n))); }  // the game's normals are the camera's
float dither(float2 p) { return frac(52.9829189 * frac(dot(floor(p), float2(0.06711056, 0.00583715)))); }

float2 fs_lum(VOut v) : SV_Target0 {  // brightness; what it is + how green (0 .. 0.9) (T1: the scene before the ink lines)
    const float3 c = min(T0.Load(int3(int2(v.pos.xy), 0)).rgb, 8.0);
    const float y = dot(c, float3(0.30, 0.59, 0.11));
    return float2(y, kindOf(T1.Load(int3(int2(v.pos.xy), 0)).a) + clamp((c.g - 0.5 * (c.r + c.b)) / max(y, 1e-4), 0.0, 0.9));
}

// x: wetness, y: sun on metal and leaves
float4 fs_look(VOut v) : SV_Target0 {
    float4 o = float4(0.0, 1.0, 0.0, 1.0);
    const float2 uv = (floor(v.uv * A.size.zw) + 0.5) / A.size.zw;
    const float4 nd = T0.Load(int3(int2(uv * A.size.zw), 0));
    const float z = nd.w, l = len3(nd);
    if (z > 400.0 || z < 0.05 || l < 0.2 || l > kLongest || isWater(nd)) return o;
    const float3 P = rayAt(uv) * z, n = worldN(nd.xyz);
    const float j = dither(v.pos.xy), turn = 6.2831853 * j;
    const float kind = floor(T2.Load(int3(int2(uv * A.size.zw), 0)).g);
    const bool machine = isMachine(kind);
    const bool grassy = isGrass(kind), tree = isTree(kind);
    if (machine && A.look2.x > 0.0) o.y = sunAt(P + A.off.xyz + n * 0.08);
    if ((grassy || tree) && A.veg.x > 0.0) o.y = sunAt(P + A.off.xyz + A.sunDir.xyz * (tree ? 1.2 : 0.25));  // only what lies deep in the shade stays dark

    if (A.look.z > 0.0 && !machine && z < 60.0) {  // water close by and hardly lower: wet ground
        float wet = 0.0;
        for (int i = 0; i < 12; i++) {
            const float w = turn + 2.39996 * i, r = 0.75 * sqrt((i + 0.5) / 12.0);
            const float3 q = toPic(P + r * float3(cos(w), 0.0, sin(w)));
            if (q.z < 0.1) continue;
            const float2 u = picUv(q);
            if (any(u < 0.0) || any(u > 1.0)) continue;
            const float4 m = T0.Load(int3(int2(u * A.size.zw), 0));
            if (!isWater(m)) continue;
            const float3 d = P - rayAt(u) * m.w;
            wet = max(wet, saturate(1.15 - length(d.xz) / 0.75) * saturate(1.2 - max(d.y, 0.0) / 0.22) * saturate(1.0 + d.y / 0.1));
        }
        o.x = wet;
    }
    return o;
}
float4 fs_lblur(VOut v) : SV_Target0 {  // T0: fs_look's; T1: normal / distance
    const int2 p = int2(v.pos.xy), hi = int2(A.look3.yz) - 1;
    const float2 up = A.size.zw / A.look3.yz;
    const float d = T1.Load(int3(int2(v.uv * A.size.zw), 0)).w;
    float4 s = 0.0;
    float w = 0.0;
    for (int y = -2; y < 2; y++)
        for (int x = -2; x < 2; x++) {
            const int2 c = clamp(p + int2(x, y), 0, hi);
            const float k = max(1.0 - abs(T1.Load(int3(int2((c + 0.5) * up), 0)).w - d) / (0.04 * d + 0.05), 0.0) + 1e-4;
            s += T0.Load(int3(c, 0)) * k;
            w += k;
        }
    return s / w;
}
// The noise is a block that repeats. Every use of it on the ground is turned its own way, by angles that never bring two copies in line.
static const float3x3 kTurn1 = {0.6533, 0.4193, 0.6305, -0.7071, 0.6409, 0.3065, -0.2756, -0.6461, 0.7151};
static const float3x3 kTurn2 = {0.8021, -0.3772, 0.4629, 0.5736, 0.6816, -0.4544, -0.1441, 0.6300, 0.7631};
static const float3x3 kTurn3 = {0.3569, 0.7880, 0.5017, -0.8910, 0.1360, 0.4331, 0.2730, -0.6006, 0.7515};
static const float3 kStep = float3(0.6180, 0.7549, 0.5698);
// grain, small stones and grit at a place of the ground, taken from "from" on in the noise; k: how much of each
float grain(float3 W, float3 sun, float3 from, float3 k, float lit) {
    const float3 w1 = mul(kTurn1, W) / 1.3 + from, h1 = mul(kTurn1, sun);
    const float h = T3.SampleLevel(S3, w1, 0).r;
    float d = k.x * (0.42 * (h - 0.5) + 2.2 * (h - T3.SampleLevel(S3, w1 + h1 * (0.03 / 1.3), 0).r) * lit);
    if (k.y > 0.0) {
        const float3 w = mul(kTurn2, W) / 0.27 + from.yzx;
        const float g = T3.SampleLevel(S3, w, 0).g;
        d += k.y * (0.55 * (g - 0.45) + 1.5 * (g - T3.SampleLevel(S3, w + mul(kTurn2, sun) * (0.006 / 0.27), 0).g) * lit);
    }
    if (k.z > 0.0) {
        const float3 w = mul(kTurn3, W) / 0.083 + from.zxy;
        const float g = T3.SampleLevel(S3, w, 0).g;
        d += k.z * (0.45 * (g - 0.45) + 1.3 * (g - T3.SampleLevel(S3, w + mul(kTurn3, sun) * (0.002 / 0.083), 0).g) * lit);
    }
    return d;
}

// T0: normal / distance, T1: fs_lblur's, T2: brightness of the scene, T3: noise
float4 fs_lmix(VOut v) : SV_Target0 {
    const float4 nd = T0.Load(int3(int2(v.pos.xy), 0));
    const float z = nd.w, l = len3(nd);
    if (z > 400.0 || z < 0.05 || l < 0.2 || l > kLongest || isWater(nd)) discard;
    const float2 up = A.size.zw / A.look3.yz, f = v.uv * A.look3.yz, t = frac(f);
    const int2 b = int2(floor(f)), hi = int2(A.look3.yz) - 1;
    float2 s = 0.0;
    float w = 0.0;
    for (int i = 0; i < 4; i++) {
        const int2 o = int2(i & 1, i >> 1), c = clamp(b + o, 0, hi);
        const float2 g = lerp(1.0 - t, t, float2(o));
        const float k = (g.x * g.y + 1e-3) * (max(1.0 - abs(T0.Load(int3(int2((c + 0.5) * up), 0)).w - z) / (0.04 * z + 0.05), 0.0) + 1e-4);
        s += T1.Load(int3(c, 0)).xy * k;
        w += k;
    }
    s /= w;
    const float wetness = s.x, sunny = s.y;
    const float3 r = rayAt(v.uv), P = r * z, dir = normalize(r), n = worldN(nd.xyz);
    const float dist = length(P), foot = dist * A.look3.w, nv = saturate(-dot(dir, n));
    float a = 1.0;
    float3 L = 0.0;

    const float2 got = T2.Load(int3(int2(v.pos.xy), 0)).rg;
    const float3 seen = float3(got.x, frac(got.y), floor(got.y));
    const bool grassy = isGrass(seen.z), tree = isTree(seen.z);
    const float lum = seen.x;
    const float flat = foot / max(nv, 0.12), wide = lerp(foot, flat, 0.6);  // a pixel's length on the ground, seen at a low angle
    if (A.look.w > 0.0 && isGround(l) && wide < 0.034) {  // grain and small bumps, lying still on the ground
        const float3 W = P + A.cam.xyz, sd = A.sunDir.xyz - n * dot(n, A.sunDir.xyz), sun = sd / max(length(sd), 0.2);
        const float k1 = saturate(2.0 - wide / 0.017), k2 = saturate(2.0 - wide / 0.0035), k3 = saturate(2.0 - wide / 0.0012);
        // the ground in patches a metre or two wide that run into one another, each with its grain from another place, some stronger than others
        const float2 low = T3.SampleLevel(S3, mul(kTurn2, W) / 9.7, 0).rg;
        const float at = low.r * 8.0, b = smoothstep(0.1, 0.9, frac(at));
        const float3 k = float3(k1, k2, k3);
        float d = 0.0;
        if (b < 1.0) d += (1.0 - b) * grain(W, sun, frac(floor(at) * kStep), k, 1.0);
        if (b > 0.0) d += b * grain(W, sun, frac((floor(at) + 1.0) * kStep), k, 1.0);
        d *= (0.7 + 0.65 * low.g) / sqrt(b * b + (1.0 - b) * (1.0 - b));  // two mixed are flatter than one
        a *= clamp(1.0 + A.look.w * d, 0.6, 1.5);
    }
    const float leaf = grassy ? 1.0 : tree || isGround(l) ? smoothstep(0.08, 0.30, seen.y) : 0.0;  // trunks and bare dirt are left alone
    if (A.veg.y > 0.0 && leaf > 0.0) {  // patches, metres to tens of metres wide
        const float3 W = float3(P.x + A.cam.x, 0.0, P.z + A.cam.z);
        const float v1 = T3.SampleLevel(S3, mul(kTurn1, W) / 61.0 + 0.37, 0).r - 0.5, v2 = T3.SampleLevel(S3, mul(kTurn2, W) / 13.0 + 0.11, 0).r - 0.5, dry = T3.SampleLevel(S3, mul(kTurn3, W) / 83.0 + 0.71, 0).r - 0.45;
        const float k = A.veg.y * leaf, far = foot / (isGround(l) ? max(nv, 0.05) : 1.0);  // gone before a pixel covers more than their detail
        const float f1 = saturate(1.5 - far / 0.8), f2 = saturate(1.5 - far / 0.17);
        a *= clamp(1.0 + k * (1.3 * v1 * f1 + 0.9 * v2 * f2), 0.55, 1.5);
        L += k * lum * f1 * saturate(2.5 * dry + 0.6 * v2 * f2) * float3(0.55, 0.24, 0.0);
    }
    if (A.veg.x > 0.0 && (grassy || tree) && leaf > 0.0 && A.sunDir.y > 0.0) {  // the sun behind them shines through
        const float back = pow(saturate(dot(dir, A.sunDir.xyz) * 0.6 + 0.4), 4.0), k = A.veg.x * leaf * back * sunny * saturate(A.sunDir.y * 12.0);
        a *= 1.0 + 1.3 * k;
        L += k * lum * float3(0.75, 0.70, 0.05);
    }
    const float wet = wetness * A.look.z;
    if (wet > 0.0) {
        const float3 R = reflect(dir, n);
        a *= 1.0 - 0.62 * wet;
        L += wet * (0.02 + 0.45 * pow(1.0 - nv, 5.0)) * skyAt(float3(R.x, max(R.y, 0.02), R.z));
    }
    if (A.look2.x > 0.0 && isMachine(seen.z) && z > A.look2.y) {  // seen from the seat the cab itself is left out: no sky in there
        const float k = A.look2.x * (A.look2.y > 0.0 ? saturate((z - A.look2.y) / 1.2) : 1.0) * smoothstep(0.02, 0.12, lum);  // rubber stays dull
        const float3 R = reflect(dir, n);
        const float3 env = lerp(A.gnd.rgb, skyAt(float3(R.x, max(R.y, 0.0), R.z)), smoothstep(-0.12, 0.12, R.y));
        const float F = k * (0.18 + 0.62 * pow(1.0 - nv, 3.0));
        const float mu = saturate(dot(R, A.sunDir.xyz));
        a *= 1.0 - F;
        L += F * env;
        if (mu > 0.8) L += k * A.sunCol.rgb * (1.4 * pow(mu, 180.0) + 0.25 * pow(mu, 20.0)) * sunny;
    }
    const float clear = exp(-dist * A.skyHigh.w);  // behind the haze
    return float4(L * clear, lerp(1.0, a, clear));
}
