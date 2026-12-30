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
    float4 sunDir, sunCol;
    float4 map;                 // cloud pattern map: centre x, z (moves with the wind), half size (m), 1 / its texels
    float4 size;                // low resolution w, h, full resolution w, h
    float4 shMain, shFar;       // the game's shadow map: main part, far part
    float4 invX, invY, invZ;    // from a place relative to the eye to x*z, y*z and z of the picture
    float4 wat;                 // water: extra mirror 0..1, size of the waves (slope), steps, angle of a pixel; steps 0 = off
    float4 skyLow, skyHigh;     // the game's sky; w: how fast it goes from low to high, haze density
    float4 skySun, haze;        // its sun; w: glow, how narrow. haze: tint near by
    float4 wsize;               // reflection picture w, h
    column_major float4x4 lightVP, farVP;
    float4 vm0, vm1, vm2;       // from the camera's axes to the world's
    float4 look;                // contact shadows, soft shadow edges, wet shores, ground detail, each 0..1
    float4 look2;               // shine 0..1, nearest it is drawn (m), samples, metres in the depth of the shadow map
    float4 look3;               // size of a shadow map texel (m), half-size picture w, h, angle of a full pixel
    float4 gnd;                 // light from the ground
    float4 veg;                 // light through leaves, patches of colour, shade inside grass and trees, each 0..1
};
cbuffer A : register(b0, space3) { AirParams A; };

Texture2D<float4> T0 : register(t0, space2);  SamplerState S0 : register(s0, space2);
Texture2D<float4> T1 : register(t1, space2);  SamplerState S1 : register(s1, space2);
Texture2D<float4> T2 : register(t2, space2);  SamplerState S2 : register(s2, space2);
Texture3D<float4> T3 : register(t3, space2);  SamplerState S3 : register(s3, space2);
Texture2D<float4> T4 : register(t4, space2);  SamplerState S4 : register(s4, space2);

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
    return saturate(e / (0.12 - 0.035 * A.shade.w));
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
struct AirOut { float4 c : SV_Target0; float d : SV_Target1; };  // c: light added, share of the scene that stays; d: distance along the view axis
AirOut fs_air(VOut v) {
    AirOut o;
    const float2 full = floor(v.uv * A.size.zw);
    const float vd = min(T0.Load(int3(int2(full), 0)).w, 60000.0);
    const bool sky = vd > 50000.0;
    const float3 r = A.rayC.xyz + (v.uv.x * 2.0 - 1.0) * A.rayX.xyz + (1.0 - v.uv.y * 2.0) * A.rayY.xyz;
    const float3 dir = normalize(r);
    static const float bayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};  // smoothed away by fs_blur
    const uint2 px = uint2(v.pos.xy) & 3;
    const float j = (bayer[px.y * 4 + px.x] + 0.5) / 16.0;
    const float mu = dot(dir, A.sunDir.xyz);
    float3 L = 0.0;
    float T = 1.0;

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
            tau *= 0.032 * (1.0 + 0.35 * A.shade.w);
            const float e = max(exp(-tau), (0.65 - 0.12 * A.shade.w) * exp(-0.3 * tau));  // light bounced inside keeps the shaded side from going black
            const float h = saturate((p.y - A.cld.x) / A.cld.y);
            const float3 c = lerp(A.shade.rgb * (0.86 - 0.06 * A.shade.w + (0.22 + 0.18 * A.shade.w) * h), A.lit.rgb * 1.06, saturate(e * 1.12 - 0.06)) + A.sunCol.rgb * sil * exp(-tau * 0.8);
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

// ---- water. The game's shaders mix in a plain sky colour by the angle, as if the water were flat. This takes that out again and puts in
// what a rippled surface would mirror: the picture itself where the ray meets it, else the sky with its clouds.
bool isWater(float4 nd) { const float l = length(nd.xyz); return abs(l - 0.36) < 0.004 && nd.w < 50000.0; }  // air::markWater: the game writes 0.4 for water, but for some ground and machines too
float3 skyAt(float3 d) {  // sky_fs without sun disc and clouds
    const float mu = saturate(dot(d, A.sunDir.xyz));
    const float k = pow(max(saturate(d.y), 1e-6), max(A.skyLow.w, 0.001));
    return lerp(A.skyLow.rgb, A.skyHigh.rgb, k) + A.skySun.rgb * (0.18 * pow(max(mu, 1e-6), 8.0) + A.skySun.w * pow(max(mu, 1e-6), max(A.haze.w, 0.1)));
}
float3 skyClouds(float3 d, float3 c) {
    const float up = saturate((d.y - 0.015) / 0.085), shown = up * up * (3.0 - 2.0 * up);
    if (A.cld3.z < 0.5 || shown <= 0.0 || A.cam.y >= A.cld.x) return c;
    const float t0 = (A.cld.x - A.cam.y) / d.y;
    if (A.cld3.z < 1.5) {
        const float2 q = A.cam.xz + d.xz * t0 + A.cld2.zw * A.cam.w;
        const float n = T2.SampleLevel(S2, (q - A.map.xy) / (2.0 * A.map.z) + 0.5, 0).r;
        const float a = smoothstep(0.0, 1.0, (n - 1.0 + A.cld3.w + A.cld2.y * 0.5) / max(A.cld2.y, 1e-3));
        return lerp(c, lerp(A.shade.rgb, A.lit.rgb, smoothstep(0.0, 1.0, (0.85 - a) * 1.3333)), a * shown);
    }
    const int n = 10;
    const float dt = A.cld.y / d.y / n;
    float T = 1.0;
    float3 L = 0.0;
    for (int i = 0; i < n && T > 0.03; i++) {
        const float3 p = A.cam.xyz + d * (t0 + (i + 0.5) * dt);
        const float a = 1.0 - exp(-cloudAt(p, false) * 0.055 * min(dt, 60.0));
        L += T * a * lerp(A.shade.rgb, A.lit.rgb, 0.35 + 0.6 * saturate((p.y - A.cld.x) / A.cld.y));
        T *= 1.0 - a;
    }
    return lerp(c, L + c * T, shown);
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

// the mirrored light at one place of the small picture; a: 1 = water here. T0 normal / distance, T1 shadow map, T2 cloud pattern, T3 noise, T4 scene
float4 fs_water(VOut v) : SV_Target0 {
    const float4 nd = T0.Load(int3(int2(floor(v.uv * A.size.zw)), 0));
    if (!isWater(nd)) return 0.0;
    const float3 r = A.rayC.xyz + (v.uv.x * 2.0 - 1.0) * A.rayX.xyz + (1.0 - v.uv.y * 2.0) * A.rayY.xyz;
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
        static const float bayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
        const uint2 px = uint2(v.pos.xy) & 3;
        const float j = (bayer[px.y * 4 + px.x] + 0.5) / 16.0;
        float s0 = 0.0, z0 = a.z;
        for (int i = 0; i < n; i++) {
            const float s = m * (i + j) / n, z = 1.0 / lerp(ka, kb, s), df = z - depthAt(ua + d * s);
            if (df > 0.0 && df < 0.25 + 0.03 * z + 1.5 * abs(z - z0)) {
                float lo = s0, hi = s;
                for (int k = 0; k < 6; k++) {
                    const float h = 0.5 * (lo + hi);
                    if (1.0 / lerp(ka, kb, h) > depthAt(ua + d * h)) hi = h; else lo = h;
                }
                const float zh = 1.0 / lerp(ka, kb, hi);
                const float2 uv = ua + d * hi;
                if (abs(zh - depthAt(uv)) < 0.25 + 0.03 * zh) {
                    c = lerp(c, min(T4.SampleLevel(S4, uv, 0).rgb, 4.0), edge(uv) * saturate((g.z + 0.5) * 3.0));
                    break;
                }
            }
            s0 = s; z0 = z;
        }
    }
    const float mu = saturate(dot(R, A.sunDir.xyz));
    if (mu > 0.95) c += A.sunCol.rgb * (3.0 * pow(mu, 1500.0) + 0.45 * pow(mu, 220.0)) * sunAt(P + A.off.xyz);  // the sun on the ripples
    return float4(c, 1.0);
}
// onto the full picture (light + scene * a). T0: the small picture, T1: normal / distance
float4 fs_wmix(VOut v) : SV_Target0 {
    const float4 nd = T1.Load(int3(int2(v.pos.xy), 0));
    if (!isWater(nd)) discard;
    const float3 r = A.rayC.xyz + (v.uv.x * 2.0 - 1.0) * A.rayX.xyz + (1.0 - v.uv.y * 2.0) * A.rayY.xyz;
    const float3 P = r * nd.w, dir = normalize(r);
    if (dir.y > -0.002) discard;
    const float2 f = v.uv * A.wsize.xy - 0.5, t = frac(f);
    const int2 b = int2(floor(f)), hi = int2(A.wsize.xy) - 1;
    float4 s = 0.0;
    for (int i = 0; i < 4; i++) {
        const int2 o = int2(i & 1, i >> 1);
        const float2 g = lerp(1.0 - t, t, float2(o));
        s += T0.Load(int3(clamp(b + o, 0, hi), 0)) * (g.x * g.y + 1e-4);
    }
    const float3 flat = float3(dir.x, -dir.y, dir.z), was = skyAt(flat);
    const float3 now = s.a > 1e-4 ? s.rgb / s.a : was;
    const float dist = length(P);
    const float4 w = surface(P.xz + A.cam.xz, dir, dist);
    const float3 n = w.yzw;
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

// ---- looks (v1.1.8-test8): contact shadows, soft shadow edges, wet shores, ground detail, shine. A half-size pass finds the shade, the wetness
// and the light around a shadow's edge; fs_lblur smooths them; fs_lmix puts them on the full picture as light + scene * a.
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

// how far (m) the sun's light is blocked above p (relative to the game's camera), -1: lit
float blockAt(float3 p) {
    const float4 s = mul(A.lightVP, float4(p, 1.0));
    const float2 u = float2(s.x, -s.y) * 0.5 + 0.5;
    if (any(u < 0.004) || any(u > 0.996) || s.z >= 1.0) return -1.0;
    const float d = T1.SampleLevel(S1, float2(u.x * A.shMain.x, u.y), 0).r;
    return d > s.z - 0.0005 ? -1.0 : (s.z - d) * A.look2.w;
}
struct LookOut { float4 a : SV_Target0; float4 b : SV_Target1; };  // a: contact shade, wetness, sun 0..1 (softened), sun on metal and leaves; b: shaded and lit brightness * weight, weight
LookOut fs_look(VOut v) {
    LookOut o;
    o.a = float4(1.0, 0.0, 1.0, 1.0);
    o.b = 0.0;
    const float2 uv = (floor(v.uv * A.size.zw) + 0.5) / A.size.zw;
    const float4 nd = T0.Load(int3(int2(uv * A.size.zw), 0));
    const float z = nd.w, l = len3(nd);
    if (z > 400.0 || z < 0.05 || l < 0.2 || l > kLongest || isWater(nd)) return o;
    const float3 P = rayAt(uv) * z, n = worldN(nd.xyz);
    const float j = dither(v.pos.xy), turn = 6.2831853 * j;
    const float kind = floor(T2.Load(int3(int2(uv * A.size.zw), 0)).g);
    const bool machine = isMachine(kind);
    const int N = (int)A.look2.z;
    const bool grassy = isGrass(kind), tree = isTree(kind);
    if (machine && A.look2.x > 0.0) o.a.w = sunAt(P + A.off.xyz + n * 0.08);
    if ((grassy || tree) && A.veg.x > 0.0) o.a.w = sunAt(P + A.off.xyz + A.sunDir.xyz * (tree ? 1.2 : 0.25));  // only what lies deep in the shade stays dark

    const float close = grassy || tree ? max(A.look.x, A.veg.z) : A.look.x;
    if (close > 0.0) {  // what stands close in front of this place keeps the light of the sky away
        const float R = grassy ? lerp(0.75, 0.4, A.veg.z) : tree ? lerp(0.75, 1.6, A.veg.z) : 0.75;
        const float2 ur = min(0.5 * R / (z * float2(length(A.rayX.xyz), length(A.rayY.xyz))), 0.15);
        const float seen = saturate(ur.y * A.size.w / 6.0 - 0.5);
        if (seen > 0.0) {
            float s = 0.0;
            for (int i = 0; i < N; i++) {
                const float k = (i + 0.5) / N, w = turn + 2.39996 * i;
                const float2 q = uv + ur * k * float2(cos(w), sin(w));
                if (any(q < 0.0) || any(q > 1.0)) continue;
                const float3 d = rayAt(q) * depthAt(q) - P;
                const float dd = dot(d, d), f = saturate(1.0 - dd / (R * R));
                s += f * max(dot(d, n) - 0.012 - 0.004 * z, 0.0) / (sqrt(dd) + 0.03);
            }
            o.a.x = 1.0 - min(close * seen * 5.0 * s / N, 0.8);
        }
    }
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
        o.a.y = wet;
    }
    // edges of shadows: the wider, the higher what casts it. Not in the cab one sits in, whose shadows come from a finer map of the game's, nor on grass
    const float near = saturate((38.0 - z) / 10.0), away = machine && A.look2.y > 0.0 ? saturate((z - 2.5) / 1.0) : 1.0;
    const bool grass = grassy;
    if (A.look.y > 0.0 && A.off.w > 0.5 && near * away > 0.0 && !grass && dot(n, A.sunDir.xyz) > 0.08) {
        const float3 t = normalize(cross(n, abs(n.x) < 0.7 ? float3(1, 0, 0) : float3(0, 0, 1))), b = cross(n, t);
        const float texel = A.look3.x, wide = max(0.30 * A.look.y, 1.5 * texel);
        const float3 base = P + A.off.xyz + n * (0.5 * texel) + A.sunDir.xyz * 0.02;
        float hit = 0.0, high = 0.0, nl = 0.0, ns = 0.0, ll = 0.0, ls = 0.0, lo = 1e3, hi = 0.0;
        float seen[16];
        for (int i = 0; i < N; i++) {
            const float w = turn + 2.39996 * i, r = 1.6 * wide * sqrt((i + 0.5) / N);
            const float3 d = r * (cos(w) * t + sin(w) * b);
            const float h = blockAt(base + d);
            seen[i] = -1.0;
            if (h >= 0.0) { hit += 1.0; high += h; }
            const float3 q = toPic(P + d);
            const float2 u = picUv(q);
            if (q.z < 0.1 || any(u < 0.0) || any(u > 1.0)) continue;
            const float4 m = T0.Load(int3(int2(u * A.size.zw), 0));
            if (abs(m.w - q.z) > 0.03 + 0.02 * q.z || abs(len3(m) - l) > 0.01) continue;
            const float e = T2.Load(int3(int2(u * A.size.zw), 0)).r;
            seen[i] = e; lo = min(lo, e); hi = max(hi, e);
            if (h >= 0.0) { ns += 1.0; ls += e; } else { nl += 1.0; ll += e; }
        }
        if (hit > 0.0 && hit < N - 0.5) {
            const float r = clamp(A.look.y * 0.06 * high / hit, 0.9 * texel, wide);
            float lit = 0.0;
            for (int i = 0; i < N; i++) {
                const float w = turn + 1.2 + 2.39996 * i;
                if (blockAt(base + r * sqrt((i + 0.5) / N) * (cos(w) * t + sin(w) * b)) < 0.0) lit += 1.0;
            }
            o.a.z = lit / N;
            if (nl > 0.5 && ns > 0.5 && ll / nl > 1.05 * ls / ns) {  // the picture's own edge is not exactly the map's: its two sides by their brightness
                const float mid = 0.5 * (lo + hi), k = near * away;
                float4 m = 0.0;
                for (int i = 0; i < N; i++) if (seen[i] >= 0.0) m += seen[i] < mid ? float4(seen[i], 0.0, 1.0, 0.0) : float4(0.0, seen[i], 0.0, 1.0);
                o.b = float4(k * m.x / max(m.z, 1.0), k * m.y / max(m.w, 1.0), k, 0.0);
            }
        } else if (hit > 0.0) o.a.z = 0.0;
    }
    return o;
}
LookOut fs_lblur(VOut v) {  // T0, T1: fs_look's; T2: normal / distance
    const int2 p = int2(v.pos.xy), hi = int2(A.look3.yz) - 1;
    const float2 up = A.size.zw / A.look3.yz;
    const float d = T2.Load(int3(int2(v.uv * A.size.zw), 0)).w;
    LookOut o;
    o.a = o.b = 0.0;
    float w = 0.0;
    for (int y = -2; y < 2; y++)
        for (int x = -2; x < 2; x++) {
            const int2 c = clamp(p + int2(x, y), 0, hi);
            const float k = max(1.0 - abs(T2.Load(int3(int2((c + 0.5) * up), 0)).w - d) / (0.04 * d + 0.05), 0.0) + 1e-4;
            o.a += T0.Load(int3(c, 0)) * k;
            o.b += T1.Load(int3(c, 0)) * k;
            w += k;
        }
    o.a /= w;
    o.b /= w;
    return o;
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

// T0: normal / distance, T1, T2: fs_lblur's, T3: noise, T4: brightness of the scene
float4 fs_lmix(VOut v) : SV_Target0 {
    const float4 nd = T0.Load(int3(int2(v.pos.xy), 0));
    const float z = nd.w, l = len3(nd);
    if (z > 400.0 || z < 0.05 || l < 0.2 || l > kLongest || isWater(nd)) discard;
    const float2 up = A.size.zw / A.look3.yz, f = v.uv * A.look3.yz, t = frac(f);
    const int2 b = int2(floor(f)), hi = int2(A.look3.yz) - 1;
    float4 s = 0.0, e = 0.0;
    float w = 0.0;
    for (int i = 0; i < 4; i++) {
        const int2 o = int2(i & 1, i >> 1), c = clamp(b + o, 0, hi);
        const float2 g = lerp(1.0 - t, t, float2(o));
        const float k = (g.x * g.y + 1e-3) * (max(1.0 - abs(T0.Load(int3(int2((c + 0.5) * up), 0)).w - z) / (0.04 * z + 0.05), 0.0) + 1e-4);
        s += T1.Load(int3(c, 0)) * k;
        e += T2.Load(int3(c, 0)) * k;
        w += k;
    }
    s /= w; e /= w;
    const float3 r = rayAt(v.uv), P = r * z, dir = normalize(r), n = worldN(nd.xyz);
    const float dist = length(P), foot = dist * A.look3.w, nv = saturate(-dot(dir, n));
    float a = s.x;
    float3 L = 0.0;

    const float2 got = T4.Load(int3(int2(v.pos.xy), 0)).rg;
    const float3 seen = float3(got.x, frac(got.y), floor(got.y));
    const bool grassy = isGrass(seen.z), tree = isTree(seen.z);
    const float lum = seen.x;
    if (e.z > 0.01) {  // this pixel's own light, from shade to sun, replaced by the soft edge's
        const float dark = e.x / e.z, light = e.y / e.z;
        if (light > 1.06 * dark) {
            const float own = saturate((lum - dark) / (light - dark));
            a *= lerp(1.0, clamp(lerp(dark, light, s.z) / max(lerp(dark, light, own), 1e-4), 0.35, 2.5), saturate(e.z * smoothstep(1.06, 1.2, light / max(dark, 1e-4))));
        }
    }
    const float flat = foot / max(nv, 0.12), wide = lerp(foot, flat, 0.6);  // a pixel's length on the ground, seen at a low angle
    if (A.look.w > 0.0 && isGround(l) && wide < 0.034) {  // grain and small bumps, lying still on the ground
        const float3 W = P + A.cam.xyz, sd = A.sunDir.xyz - n * dot(n, A.sunDir.xyz), sun = sd / max(length(sd), 0.2);
        const float k1 = saturate(2.0 - wide / 0.017), k2 = saturate(2.0 - wide / 0.0035), k3 = saturate(2.0 - wide / 0.0012);
        // the ground in patches a metre or two wide that run into one another, each with its grain from another place, some stronger than others
        const float2 low = T3.SampleLevel(S3, mul(kTurn2, W) / 9.7, 0).rg;
        const float at = low.r * 8.0, b = smoothstep(0.1, 0.9, frac(at));
        const float3 k = float3(k1, k2, k3);
        float d = 0.0;
        if (b < 1.0) d += (1.0 - b) * grain(W, sun, frac(floor(at) * kStep), k, s.z);
        if (b > 0.0) d += b * grain(W, sun, frac((floor(at) + 1.0) * kStep), k, s.z);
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
        L += k * lum * s.x * f1 * saturate(2.5 * dry + 0.6 * v2 * f2) * float3(0.55, 0.24, 0.0);
    }
    if (A.veg.x > 0.0 && (grassy || tree) && leaf > 0.0 && A.sunDir.y > 0.0) {  // the sun behind them shines through
        const float back = pow(saturate(dot(dir, A.sunDir.xyz) * 0.6 + 0.4), 4.0), k = A.veg.x * leaf * back * s.w * saturate(A.sunDir.y * 12.0);
        a *= 1.0 + 1.3 * k;
        L += k * lum * float3(0.75, 0.70, 0.05);
    }
    const float wet = s.y * A.look.z;
    if (wet > 0.0) {
        const float3 R = reflect(dir, n);
        a *= 1.0 - 0.62 * wet;
        L += wet * (0.02 + 0.45 * pow(1.0 - nv, 5.0)) * skyAt(float3(R.x, max(R.y, 0.02), R.z)) * s.x;
    }
    if (A.look2.x > 0.0 && isMachine(seen.z) && z > A.look2.y) {  // seen from the seat the cab itself is left out: no sky in there
        const float k = A.look2.x * (A.look2.y > 0.0 ? saturate((z - A.look2.y) / 1.2) : 1.0) * smoothstep(0.02, 0.12, lum);  // rubber stays dull
        const float3 R = reflect(dir, n);
        const float3 env = lerp(A.gnd.rgb, skyAt(float3(R.x, max(R.y, 0.0), R.z)), smoothstep(-0.12, 0.12, R.y));
        const float F = k * (0.18 + 0.62 * pow(1.0 - nv, 3.0));
        const float mu = saturate(dot(R, A.sunDir.xyz));
        a *= 1.0 - F;
        L += F * s.x * env;
        if (mu > 0.8) L += k * A.sunCol.rgb * (1.4 * pow(mu, 180.0) + 0.25 * pow(mu, 20.0)) * s.w;
    }
    const float clear = exp(-dist * A.skyHigh.w);  // behind the haze
    return float4(L * clear, lerp(1.0, a, clear));
}
