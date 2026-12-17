Texture2D t0 : register(t0);
SamplerState s0 : register(s0);
cbuffer cb : register(b0) { float4 dst; float4 uvr; float4 p0; float4 p1; float4 p2; float4 p3; float4 view; };
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

VO vs_main(uint id : SV_VertexID)
{
    float2 t = float2(id & 1, id >> 1);
    VO o;
    o.pos = float4(lerp(dst.xy, dst.zw, t), 0, 1);
    o.uv = lerp(uvr.xy, uvr.zw, t);
    return o;
}

float4 ps_copy(VO i) : SV_Target { return t0.Sample(s0, i.uv); }
float4 ps_solid(VO i) : SV_Target { return p0; }

/*
 * GPU light: pixels the engine's light pass wrote (and nothing else drew
 * over) come as unlit 565 colour + light (level * 256); they are lit here
 * with the per level factors, interpolated, at full precision. Below
 * factor 1 half a 565 step is taken off like the CPU pass, so both agree
 * on brightness. Everything else is the frame as it is.
 */
Texture2D<uint> t1 : register(t1);
cbuffer ck : register(b1) { float4 K[18]; };
float4 ps_light(VO i) : SV_Target
{
    int3 p = int3(i.pos.xy, 0);
    float3 c = t0.Load(p).rgb;
    uint e = t1.Load(p);
    uint lv = e >> 16;
    if (lv != 0xFFFF)
    {
        uint u = e & 0xFFFF;
        float3 v = float3((u >> 11) & 31, (u >> 5) & 63, u & 31);
        float lf = lv / 256.0;
        int l = min((int)lf, 16);
        float3 k = lerp(K[l].rgb, K[l + 1].rgb, saturate(lf - l));
        float3 o = v * k;
        c = saturate(o / float3(31, 63, 31));
    }
    return float4(c, 1);
}

float3 fetch(float2 uv) { return t0.SampleLevel(s0, uv, 0).rgb; }
/* the frame squares GPU drawing draws (16 frame pixels each) */
Texture2D t6 : register(t6);
bool gpu_square(float2 fp) { return t6.Load(int3(int2(floor(fp / 16)), 0)).r > 0.5; }
/* a UI window's picture (p1.xy its size) in the squares not drawn from its records */
float4 ps_layer(VO i) : SV_Target { if (gpu_square(i.uv * p1.xy)) discard; return t0.Sample(s0, i.uv); }

/*
 * Catmull-Rom in 5 bilinear taps (the 9 tap form without its corners,
 * whose weights are tiny); p1 = size, 1/size
 */
float3 cubic(float2 uv)
{
    float2 sp = uv * p1.xy;
    float2 tc = floor(sp - 0.5) + 0.5;
    float2 f = sp - tc;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 a = (tc - 1.0) * p1.zw, b = (tc + w2 / w12) * p1.zw, c = (tc + 2.0) * p1.zw;
    float3 r = fetch(float2(b.x, a.y)) * (w12.x * w0.y) + fetch(float2(a.x, b.y)) * (w0.x * w12.y) +
        fetch(b) * (w12.x * w12.y) + fetch(float2(c.x, b.y)) * (w3.x * w12.y) + fetch(float2(b.x, c.y)) * (w12.x * w3.y);
    return saturate(r / (w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y));
}

float hash(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }

/* Lanczos 2: 4x4 texels, sinc(x) sinc(x / 2) weights */
float2 lz(float2 x)
{
    x = abs(x) * 3.14159265 + 1e-5;
    return x >= 6.2831853 ? 0 : sin(x) * sin(x * 0.5) / (x * x * 0.5);
}
float3 lanczos(float2 uv)
{
    float2 sp = uv * p1.xy - 0.5;
    float2 b = floor(sp), f = sp - b;
    int2 mx = int2(p1.xy) - 1;
    float3 acc = 0; float ws = 0;
    [unroll] for (int j = -1; j <= 2; j++)
    [unroll] for (int i = -1; i <= 2; i++)
    {
        float2 w2 = lz(float2(i, j) - f);
        float w = w2.x * w2.y;
        acc += t0.Load(int3(clamp(int2(b) + int2(i, j), 0, mx), 0)).rgb * w; ws += w;
    }
    return saturate(acc / ws);
}

/*
 * p0.x = filter (0 nearest, 1 bilinear, 2 cubic), p0.y = deband radius
 * in source pixels (0 off), p0.z = frame number (dither seed).
 * Deband: neighbours at two radii that differ from the pixel by at most
 * about one 565 step are averaged in, real edges are left alone.
 */
float4 ps_world(VO i) : SV_Target
{
    /* p0.w: GPU drawing draws its squares over this */
    if (p0.w > 0.5 && gpu_square(i.uv * p1.xy)) return 0;
    float3 c;
    if (p0.x < 0.5) c = t0.Load(int3(min(int2(i.uv * p1.xy), int2(p1.xy) - 1), 0)).rgb;
    else if (p0.x < 1.5) c = fetch(i.uv);
    else if (p0.x < 2.5) c = cubic(i.uv);
    else c = lanczos(i.uv);
    if (p0.y > 0)
    {
        const float3 thr = float3(1.25 / 31.0, 1.25 / 63.0, 1.25 / 31.0);
        float a = hash(i.pos.xy) * 6.2831853;
        float3 sum = c; float n = 1;
        [unroll] for (int k = 0; k < 8; k++)
        {
            float r = (k < 4 ? 0.4 : 1.0) * p0.y;
            float ang = a + k * 1.5707963 + (k < 4 ? 0.0 : 0.7853982);
            float3 s = fetch(i.uv + float2(cos(ang), sin(ang)) * r * p1.zw);
            if (all(abs(s - c) <= thr)) { sum += s; n += 1; }
        }
        c = sum / n + (hash(i.pos.xy + p0.z) - 0.5) / 255.0;
    }
    return float4(c, 1);
}

/*
 * Weather particles, 3 float4 each: tail.xy head.xy | width kind | rgba.
 * dst.xy = scale, dst.zw = offset from logical to backbuffer pixels,
 * p0.xy = backbuffer size. Six vertices per particle, no vertex buffer.
 * Rain: a quad along tail -> head, uv.x across (-1..1), uv.y along (0..1).
 * Snow: a square around head, uv in -1..1.
 */
Buffer<float4> pbuf : register(t2);
struct PO { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; float kind : TEXCOORD1; };
PO vs_particle(uint id : SV_VertexID)
{
    uint i = id / 6, c = id % 6;
    uint k = c < 3 ? c : (c == 3 ? 2 : (c == 4 ? 1 : 3));
    float4 a = pbuf.Load(i * 3), b = pbuf.Load(i * 3 + 1), col = pbuf.Load(i * 3 + 2);
    float2 t = a.xy * dst.xy + dst.zw, h = a.zw * dst.xy + dst.zw;
    float w = b.x * dst.x;
    float side = (k & 1) ? 1.0 : -1.0, along = (k >> 1) ? 1.0 : 0.0;
    float2 p, uv;
    if (b.y > 0.5)
    {
        uv = float2(side, along * 2 - 1);
        p = h + uv * w;
    }
    else
    {
        float2 d = h - t; float len = length(d);
        float2 dir = len > 0.001 ? d / len : float2(0, 1);
        float2 n = float2(-dir.y, dir.x);
        float hw = max(w * 0.5, 0.75);
        p = lerp(t - dir * hw, h + dir * hw, along) + n * side * (hw + 0.75);
        uv = float2(side, along);
    }
    PO o;
    o.pos = float4(p.x / p0.x * 2 - 1, 1 - p.y / p0.y * 2, 0, 1);
    o.uv = uv; o.col = col; o.kind = b.y;
    return o;
}
/*
 * Redrawn picture over the frame. uv = frame pixel position; p0 = the
 * picture's top left in the frame and its size, p1.xy = the original's part
 * of the redrawn picture (u0, width), p1.w = 1: GPU drawing (its squares are
 * left to it). Where the frame still shows the original's pixel the redrawn
 * one is shown, blended over the four nearest pixels.
 */
Texture2D<uint> t3 : register(t3);
Texture2D t4 : register(t4);
float4 ps_hdart(VO i) : SV_Target
{
    float2 fp = i.uv;
    if (p1.w > 0.5 && gpu_square(fp)) discard;
    float2 ip = fp - p0.xy;
    if (any(ip < 0) || any(ip >= p0.zw)) discard;
    float4 hd = t4.SampleLevel(s0, float2(p1.x + ip.x / p0.z * p1.y, ip.y / p0.w), 0);
    float2 b = floor(fp - 0.5), f = fp - 0.5 - b;
    float mm[4];
    bool any = false;
    [unroll] for (int k = 0; k < 4; k++)
    {
        int2 q = int2(b) + int2(k & 1, k >> 1);
        int2 o = q - int2(p0.xy);
        float r = -1;
        if (all(o >= 0) && all(o < int2(p0.zw)) && all(q >= 0))
        {
            uint ov = t3.Load(int3(o, 0));
            float3 c = t0.Load(int3(q, 0)).rgb;
            uint fv = ((uint)round(c.r * 31) << 11) | ((uint)round(c.g * 63) << 5) | (uint)round(c.b * 31);
            r = ov == 0xF81F ? -1 : fv == ov ? 1 : 0;
            any = any || r > 0;
        }
        mm[k] = r;
    }
    /* the original's see-through pixels next to shown ones: the redrawn picture's own outline (its alpha) */
    [unroll] for (int j = 0; j < 4; j++) mm[j] = mm[j] < 0 ? (any ? 1 : 0) : mm[j];
    float m = lerp(lerp(mm[0], mm[1], f.x), lerp(mm[2], mm[3], f.x), f.y);
    float a = m * hd.a;
    return float4(hd.rgb * a, a);
}
/*
 * A drawing record, in the squares where the records reproduce the frame.
 * uv = frame pixel position; p0 = the picture's top left in the frame and
 * its size (a fill: its colour), p1.xy = the original's part of the
 * picture texture (u0, width), p1.z = opacity, p1.w = kind: bits 0-1
 * keyed / opaque / fill, 4 straight alpha, 8 cubic, 16 tinted (test);
 * p2.xy = texture size. Pictures are premultiplied.
 */
float4 cubic4(float2 uv, float2 size)
{
    float2 sp = uv * size, inv = 1.0 / size;
    float2 tc = floor(sp - 0.5) + 0.5;
    float2 f = sp - tc;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 a = (tc - 1.0) * inv, b = (tc + w2 / w12) * inv, c = (tc + 2.0) * inv;
    return (t0.SampleLevel(s0, float2(b.x, a.y), 0) * (w12.x * w0.y) + t0.SampleLevel(s0, float2(a.x, b.y), 0) * (w0.x * w12.y) +
        t0.SampleLevel(s0, b, 0) * (w12.x * w12.y) + t0.SampleLevel(s0, float2(c.x, b.y), 0) * (w3.x * w12.y) +
        t0.SampleLevel(s0, float2(b.x, c.y), 0) * (w12.x * w3.y)) / (w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y);
}
/*
 * Light at a frame position (p2.zw = frame size): the light records of
 * the four nearest frame pixels (t1, unlit colour | level << 16),
 * interpolated, as per channel factors (K, see ps_light).
 */
/*
 * The scene's light grid (t11, level per 4x4 cell) at a frame position, as
 * grid_level (poqhd_light.c) places it, continuous: a redrawn picture gets
 * the light between the frame's pixels too
 */
Texture2D<uint> tg : register(t11);
float grid_lf(float2 q)
{
    uint cols, rows; tg.GetDimensions(cols, rows);
    float rf = clamp((64 * q.y + 96) / 256, 0, rows - 1), cf = clamp((64 * q.x - 96) / 256, 0, cols - 1);
    int r0 = (int)rf, c0 = (int)cf, r1 = min(r0 + 1, (int)rows - 1), c1 = min(c0 + 1, (int)cols - 1);
    float wy = rf - r0, wx = cf - c0;
    float a = lerp((float)tg.Load(int3(c0, r0, 0)), (float)tg.Load(int3(c1, r0, 0)), wx);
    float b = lerp((float)tg.Load(int3(c0, r1, 0)), (float)tg.Load(int3(c1, r1, 0)), wx);
    return lerp(a, b, wy);
}
float3 light_k(float lf) { int l = min((int)lf, 16); return lerp(K[l].rgb, K[l + 1].rgb, saturate(lf - l)); }
/* a record's own light: w = kind * 16384 + value (a row, a level * 256), kind > 0 */
float3 own_light(float2 fp, float w)
{
    float lk = floor(w / 16384), lv = w - lk * 16384;
    return light_k(lk > 3.5 ? lv / 256 : grid_lf(lk > 2.5 ? float2(fp.x - 0.5, lv) : fp - 0.5));
}
/*
 * The frame position of a pixel from its place on the target (view: frame ->
 * target scale, offset), the same for every record drawn there. Interpolated
 * across each record's own quad it differs by a rounding from one record to
 * the next, so where a pixel's centre falls on a frame pixel's edge two
 * pictures that meet there could each take the pixel for the other's (a
 * pinhole).
 */
float2 frame_pos(float2 pos, float4 v) { return (pos - v.zw) / v.xy; }
/*
 * The picture's pixel a frame pixel shows (fi: the frame pixel, b: the
 * picture's top left and size; mirrored within its size): whole numbers, so
 * pictures that meet in the original meet on every pixel here too.
 */
int2 pic_pixel(int2 fi, float4 b, uint k)
{
    int2 q = fi - int2(b.xy);
    if (k & 64) q.x = int(b.z) - 1 - q.x;
    if (k & 128) q.y = int(b.w) - 1 - q.y;
    return q;
}
float4 ps_rec(VO i) : SV_Target
{
    float2 fp = frame_pos(i.pos.xy, view);
    if (!gpu_square(fp)) discard;
    uint k = (uint)p1.w;
    float4 c;
    if ((k & 3) == 2) c = float4(p0.rgb, 1);
    else
    {
        float2 ip = fp - p0.xy;
        if (k & 64) ip.x = p0.z - ip.x;
        /* mirrored (within its size) */
        if (k & 128) ip.y = p0.w - ip.y;
        float2 uv = float2(p1.x + ip.x / p0.z * p1.y, ip.y / p0.w);
        /*
         * Originals (8): colour filtered, see-through exactly on the original's
         * pixels, so pictures that meet (ground tiles) meet without a seam; their
         * texture is straight (the picture's size), the see-through pixels
         * coloured like their neighbours. Redrawn pictures (4): their own alpha,
         * straight.
         */
        if (k & 8)
        {
            c.rgb = cubic4(uv, p2.xy).rgb;
            c.a = t0.Load(int3(clamp(pic_pixel(int2(floor(fp)), p0, k), 0, int2(p2.xy) - 1), 0)).a;
            c.rgb *= c.a;
        }
        else c = t0.SampleLevel(s0, uv, 0);
        if (k & 4) c.rgb *= c.a;
        c = saturate(c);
        c.rgb = min(c.rgb, c.a);
        if ((k & 3) == 1) c = float4(c.a > 0.001 ? c.rgb / c.a : 0, 1);
        c *= p1.z;
    }
    /* lit: its own light, or the frame's light records; the light as meant (v * K, no integer truncation) */
    if (k & 32) c.rgb *= own_light(fp, p3.x);
    if (k & 16) c.rgb = lerp(c.rgb, float3(0, c.a, 0), 0.2);
    return c;
}
/*
 * The records in one draw: 4 float4 each from t8, 6 vertices per record.
 * a = the part drawn (frame pixels), b = the picture's top left in the
 * frame and its size, c = its place in the atlas (t7: texel x, y, texels
 * per frame pixel, page; a fill: its colour), d = opacity, kind (as
 * ps_rec; 64/128 mirrored, 256 a glyph, 512 a redrawn picture with its own
 * outline: its alpha filtered). dst.xy = frame -> backbuffer scale, dst.zw = offset, p0.xy =
 * backbuffer size, p2.zw = frame size.
 */
Texture2DArray ta : register(t7);
Buffer<float4> rbuf : register(t8);
struct RO { float4 pos : SV_Position; nointerpolation float4 b : TEXCOORD1;
    nointerpolation float4 c : TEXCOORD2; nointerpolation float4 d : TEXCOORD3; };
RO vs_rec(uint id : SV_VertexID)
{
    uint i = id / 6, v = id % 6;
    uint k = v < 3 ? v : (v == 3 ? 2 : (v == 4 ? 1 : 3));
    float4 a = rbuf.Load(i * 4);
    float2 fp = lerp(a.xy, a.zw, float2(k & 1, k >> 1));
    float2 p = fp * dst.xy + dst.zw;
    RO o;
    o.pos = float4(p.x / p0.x * 2 - 1, 1 - p.y / p0.y * 2, 0, 1);
    o.b = rbuf.Load(i * 4 + 1); o.c = rbuf.Load(i * 4 + 2); o.d = rbuf.Load(i * 4 + 3);
    o.pos.z = (o.d.z + 0.5) / 65535.0;    /* half a step above its own cover depth: never below it by rounding */
    return o;
}
float4 cubic_atlas(float2 tp, float page)
{
    float2 size; float n; ta.GetDimensions(size.x, size.y, n);
    float2 inv = 1.0 / size;
    float2 tc = floor(tp - 0.5) + 0.5;
    float2 f = tp - tc;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 a = (tc - 1.0) * inv, b = (tc + w2 / w12) * inv, c = (tc + 2.0) * inv;
    return (ta.SampleLevel(s0, float3(b.x, a.y, page), 0) * (w12.x * w0.y) + ta.SampleLevel(s0, float3(a.x, b.y, page), 0) * (w0.x * w12.y) +
        ta.SampleLevel(s0, float3(b, page), 0) * (w12.x * w12.y) + ta.SampleLevel(s0, float3(c.x, b.y, page), 0) * (w3.x * w12.y) +
        ta.SampleLevel(s0, float3(b.x, c.y, page), 0) * (w12.x * w3.y)) / (w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y);
}
/* only the squares GPU drawing draws come here */
Texture2D<float> tgl : register(t12);
float4 ps_batch(RO i) : SV_Target
{
    float2 fp = frame_pos(i.pos.xy, dst);
    uint k = (uint)i.d.y;
    /* a glyph (256): its vector coverage (c: texels, c.zw its size; b its box in frame pixels), its colour d.w (565) */
    if (k & 256)
    {
        float2 gs; tgl.GetDimensions(gs.x, gs.y);
        float a = tgl.SampleLevel(s0, (i.c.xy + (fp - i.b.xy) / i.b.zw * i.c.zw) / gs, 0);
        uint cc = (uint)i.d.w;
        float3 rgb = float3((cc >> 11) & 31, (cc >> 5) & 63, cc & 31) / float3(31, 63, 31);
        float4 g = float4(rgb * a, a) * i.d.x;
        if (k & 16) g.rgb = lerp(g.rgb, float3(0, g.a, 0), 0.2);
        return g;
    }
    float4 c;
    if ((k & 3) == 2) c = float4(i.c.rgb, 1);
    else
    {
        float2 ip = fp - i.b.xy;
        if (k & 64) ip.x = i.b.z - ip.x;
        /* mirrored (within its size) */
        if (k & 128) ip.y = i.b.w - ip.y;
        float2 tp = i.c.xy + ip * i.c.z;
        int2 lo = int2(i.c.xy), hi = int2(i.c.xy + i.b.zw * i.c.z) - 1;
        /*
         * an original (8): cubic; a redrawn one (more texels a pixel): bilinear. The outline is the original's
         * (texel by texel), or the redrawn picture's own (512): bilinear too
         */
        float2 asz; float an; ta.GetDimensions(asz.x, asz.y, an);
        float4 t = ta.SampleLevel(s0, float3(tp / asz, i.c.w), 0);
        c.rgb = (k & 8) ? cubic_atlas(tp, i.c.w).rgb : t.rgb;
        c.a = (k & 512) ? t.a : ta.Load(int4(clamp(lo + int2(float2(pic_pixel(int2(floor(fp)), i.b, k)) * i.c.z), lo, hi), (int)i.c.w, 0)).a;
        c.rgb *= c.a;
        c = saturate(c);
        c.rgb = min(c.rgb, c.a);
        if ((k & 3) == 1) c = float4(c.a > 0.001 ? c.rgb / c.a : 0, 1);
        c *= i.d.x;
    }
    /* lit: its own light (d.w: kind * 16384 + value, a row, a level * 256) */
    if (k & 32) c.rgb *= own_light(fp, i.d.w);
    if (k & 16) c.rgb = lerp(c.rgb, float3(0, c.a, 0), 0.2);
    return c;
}
/* the cover depth: a record's pixels that nothing shows through (its depth from vs_rec) */
void ps_cover(RO i)
{
    uint k = (uint)i.d.y;
    if ((k & 3) == 0)
    {
        int2 lo = int2(i.c.xy), hi = int2(i.c.xy + i.b.zw * i.c.z) - 1;
        int2 q = pic_pixel(int2(floor(frame_pos(i.pos.xy, dst))), i.b, k);
        if (ta.Load(int4(clamp(lo + int2(float2(q) * i.c.z), lo, hi), (int)i.c.w, 0)).a < 0.5) discard;
    }
}
float4 ps_particle(PO i) : SV_Target
{
    float a;
    if (i.kind > 0.5) { a = saturate(1 - length(i.uv)); a = a * a * (3 - 2 * a); }
    else { float x = saturate(1 - abs(i.uv.x)); a = x * x * (3 - 2 * x) * i.uv.y * i.uv.y; }
    a *= i.col.a;
    return float4(i.col.rgb * a, a);
}
