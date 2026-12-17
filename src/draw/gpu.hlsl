/*
 * PoqHD's shaders (src/draw/gpu.cpp): the game's drawing executed on its GPU
 * buffers, the frame composed from them.
 *
 * A GPU buffer holds a game buffer at S texels a pixel, premultiplied, alpha
 * where it is not see-through (the key colour). Everything drawn into a
 * target goes through one placement: the target's pixel = p * place.xy +
 * place.zw, p in the destination's game pixels (a buffer: S, 0; the frame: a
 * route's scale and offset, then the frame's).
 */

cbuffer draw : register(b0)
{
    float4 rect;        /* what is drawn, in the destination's game pixels: x0, y0, x1, y1 */
    float4 place;       /* target pixels = p * place.xy + place.zw */
    float4 target;      /* the target's size in pixels, 1 / it */
    float4 map;         /* the source's game pixels = p * map.xy + map.zw */
    float4 src;         /* the source's size in game pixels, 1 / it */
    uint4 mode;         /* cover, colour, blend, light; ps_dim: x the kind */
    float4 c0;          /* colours, straight */
    float4 c1;
    float4 lv;          /* x: the level / 16 (Blend::level's, Colour::scale's; ps_dim: the factor), z: the light's row y or fixed level */
    float4 m0, m1, m2;  /* a colour table's matrix, rows r, g, b, w the offset */
    float4 n0, n1, n2;  /* Blend::shade: the one for what is there */
    float4 grid;        /* the light grid: cols, rows, cell; ps_dim's map: its top left in zw */
    uint4 mask;         /* x: Colour::mask's 565 mask; y: 1 covered by the original picture (toutline) */
};

cbuffer light : register(b1) { float4 K[18]; };

Texture2D tsrc : register(t0);
Texture2D tdst : register(t1);          /* what is there, for what reads it: a copy, target pixels */
Texture2D<uint> tgrid : register(t2);
Texture2D<uint> tmap : register(t3);
Texture2D<float> tglyph : register(t4);
Buffer<float4> rects : register(t5);
Buffer<float4> pbuf : register(t6);
Texture2D toutline : register(t7);     /* a redrawn picture's original (or the original itself) */
SamplerState s_lin : register(s0);
SamplerState s_pt : register(s1);

struct DV
{
    float4 pos : SV_Position;
    float2 p : TEXCOORD0;               /* game pixels of the destination */
    float2 uv : TEXCOORD1;
};

/* a rectangle's: with its colour */
struct RV
{
    float4 pos : SV_Position;
    float2 p : TEXCOORD0;
    float2 uv : TEXCOORD1;
    nointerpolation float4 col : COLOR0;
};

float4 ndc(float2 px) { return float4(px * target.zw * float2(2, -2) + float2(-1, 1), 0, 1); }

/* the corner (0..3: x + 2 y) of a quad's vertex, two triangles of six */
uint quad_corner(uint v) { return v < 3 ? v : (v == 3 ? 2 : (v == 4 ? 1 : 3)); }

DV vs_draw(uint id : SV_VertexID)
{
    float2 t = float2(id & 1, id >> 1);
    DV o;
    o.p = lerp(rect.xy, rect.zw, t);
    o.pos = ndc(o.p * place.xy + place.zw);
    o.uv = (o.p * map.xy + map.zw) * src.zw;
    return o;
}

/* rectangles (a run of pixels, a glyph, a fill), 3 float4 each: the rectangle in game pixels, its uv (texels), its colour (premultiplied) */
RV vs_rects(uint id : SV_VertexID)
{
    uint i = id / 6, k = quad_corner(id % 6);
    float2 t = float2(k & 1, k >> 1);
    float4 r = rects.Load(i * 3), u = rects.Load(i * 3 + 1);
    RV o;
    o.p = lerp(r.xy, r.zw, t);
    o.pos = ndc(o.p * place.xy + place.zw);
    o.uv = lerp(u.xy, u.zw, t);
    o.col = rects.Load(i * 3 + 2);
    return o;
}

float4 ps_solid(RV i) : SV_Target { return i.col; }

/* ---- colour ---- */

float3 straight(float4 c) { return c.a > 0 ? c.rgb / c.a : 0; }
float3 tint(float3 c, float4 r, float4 g, float4 b) { return saturate(float3(dot(r.xyz, c) + r.w, dot(g.xyz, c) + g.w, dot(b.xyz, c) + b.w)); }
uint to565(float3 c) { uint3 v = (uint3)round(saturate(c) * float3(31, 63, 31)); return v.r << 11 | v.g << 5 | v.b; }
float3 from565(uint v) { return float3(v >> 11 & 31, v >> 5 & 63, v & 31) / float3(31, 63, 31); }

/* ---- the light: a level a cell, each level's factors, between the cells' centres ---- */

float3 light_k(float l)
{
    l = clamp(l, 0, 17);
    int i = min((int)l, 16);
    return lerp(K[i].rgb, K[i + 1].rgb, l - i);
}

float level_of(int2 c) { return (float)tgrid.Load(int3(clamp(c, 0, int2(grid.xy) - 1), 0)); }

/* at p: a row R is centred on y = cell R - (cell / 2 - 0.5), a column C on x = cell C + cell / 2 - 0.5 (the scene pass's) */
float level_at(float2 p)
{
    float c = grid.z;
    float2 g = float2(p.x - c / 2, p.y + c / 2 - 1) / c;
    int2 b = (int2)floor(g);
    float2 f = g - b;
    return lerp(lerp(level_of(b), level_of(b + int2(1, 0)), f.x), lerp(level_of(b + int2(0, 1)), level_of(b + int2(1, 1)), f.x), f.y);
}

/* on the grid row under y */
float level_row(float x, float y)
{
    float c = grid.z;
    float g = (x - c / 2) / c;
    int b = (int)floor(g), r = (int)floor(y / c);
    return lerp(level_of(int2(b, r)), level_of(int2(b + 1, r)), g - b);
}

float3 lit(float3 c, float2 p)
{
    uint l = mode.w;

    if (l == 0)
        return c;

    float lf = l == 4 ? lv.z : l == 3 ? level_row(p.x, lv.z) : level_at(p);
    return saturate(c * light_k(lf));
}

/*
 * The original picture's alpha at uv: none outside its outline (its pixel
 * under uv, nearest), within it filtered among the pixels in it (src.xy: its
 * size).
 */
float outline_alpha(float2 uv)
{
    int2 last = int2(src.xy) - 1;
    float2 t = uv * src.xy - 0.5;
    int2 b = (int2)floor(t);
    float2 f = t - b;

    if (toutline.Load(int3(clamp((int2)floor(uv * src.xy), 0, last), 0)).a == 0)
        return 0;

    float4 a = float4(toutline.Load(int3(clamp(b, 0, last), 0)).a, toutline.Load(int3(clamp(b + int2(1, 0), 0, last), 0)).a,
        toutline.Load(int3(clamp(b + int2(0, 1), 0, last), 0)).a, toutline.Load(int3(clamp(b + 1, 0, last), 0)).a);
    float4 w = float4((1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y) * (a > 0);
    return dot(a, w) / dot(w, 1);
}

/*
 * The source over a target pixel: at uv (bilinear), or where the source is
 * shrunk (more than a texel and a half a pixel) the mean over the pixel's
 * footprint duv, up to 8 x 8 samples (StretchPaint drawn small: the map,
 * a window opening). outline: the original's alpha the same way (mask.y).
 */
float4 src_over(float2 uv, float2 duv, out float outline, out bool shrunk)
{
    float2 dim;
    tsrc.GetDimensions(dim.x, dim.y);

    float2 ft = duv * dim;
    shrunk = max(ft.x, ft.y) > 1.5;

    uint2 n = shrunk ? (uint2)clamp(ceil(ft), 1, 8) : 1;
    float4 sum = 0;
    float o = 0;

    [loop] for (uint y = 0; y < n.y; y++)
    {
        [loop] for (uint x = 0; x < n.x; x++)
        {
            float2 t = uv + ((float2(x, y) + 0.5) / n - 0.5) * duv;

            sum += tsrc.SampleLevel(s_lin, t, 0);

            if (mask.y)
                o += outline_alpha(t);
        }
    }

    outline = o / (n.x * n.y);
    return sum / (n.x * n.y);
}

/*
 * A source drawn: which of its pixels cover (alpha: the source's, or within
 * the original's outline, as outline_alpha has it, so that a redrawn picture
 * meets the others as the original did), in which
 * colour (mode.y: source, solid, two, grey, mask, scale, table), lit, mixed
 * how with what is there (mode.z: replace, half, level, shade, glow).
 *
 * all: the whole of it (ps_draw); else (ps_draw_one) a draw whose source is
 * not shrunk, of no outline, not reading what is there: one sample, the same
 * result (the render thread chooses which: gpu.cpp, draw_with).
 */
float4 draw(DV i, uniform bool all)
{
    float outline = 0;
    bool shrunk = false;
    float4 s;

    if (all)
        s = src_over(i.uv, fwidth(i.uv), outline, shrunk);
    else
        s = tsrc.SampleLevel(s_lin, i.uv, 0);

    float a = s.a;
    float3 c = straight(s);
    uint colour = mode.y, blend = mode.z;

    if (all && mask.y)
    {
        a = outline;

        /* drawn by the key or whole: every pixel in it (shrunk: its share of the pixel) */
        if (mode.x != 1 && !shrunk)
            a = a > 0;
    }

    if (colour == 1)
        c = c1.rgb;
    else if (colour == 2)
    {
        c = lerp(c0.rgb, c1.rgb, a);
        a = 1;
    }
    else if (colour == 3)
        c = dot(c, float3(0.299, 0.587, 0.114));
    else if (colour == 4)
        c = from565(to565(c) & mask.x);
    else if (colour == 5)
        c = saturate(c * lv.x);
    else if (colour == 6)
        c = tint(c, m0, m1, m2);

    c = lit(c, i.p);

    float4 o;

    if (all && blend >= 3)
    {
        float4 d = tdst.Load(int3(i.pos.xy, 0));
        float3 dc = straight(d), r;

        /* 3: T[i](src) + T[n - i](what is there); 4 (glow): half, towards screen as the source is bright */
        if (blend == 3)
            r = saturate(tint(c, m0, m1, m2) + tint(dc, n0, n1, n2));
        else
            r = lerp((c + dc) * 0.5, 1 - (1 - c) * (1 - dc), smoothstep(0.2, 0.7, dot(c, float3(0.299, 0.587, 0.114))));

        float da = lerp(d.a, 1, a);

        o = float4(lerp(dc, r, a) * da, da);
    }
    else
    {
        float k = blend == 1 ? 0.5 : blend == 2 ? lv.x : 1;

        o = float4(c * a * k, a * k);
    }

    return o;
}

float4 ps_draw(DV i) : SV_Target { return draw(i, true); }
float4 ps_draw_one(DV i) : SV_Target { return draw(i, false); }

/* what is there darkened (DimKind): mode.x 0 by lv.x, 1 through the table, 2 by a map (eighths a pixel, its top left at grid.zw) */
float4 ps_dim(DV i) : SV_Target
{
    float4 d = tdst.Load(int3(i.pos.xy, 0));
    float3 c = straight(d);
    uint k = mode.x;

    if (k == 0)
        c *= lv.x;
    else if (k == 1)
        c = tint(c, m0, m1, m2);
    else
        c *= tmap.Load(int3((int2)floor(i.p - grid.zw), 0)) / 8.0;

    return float4(c * d.a, d.a);
}

/* a glyph's coverage (its texels, one a target pixel) in its colour, lv.x of it */
float4 ps_glyph(RV i) : SV_Target
{
    float a = tglyph.Load(int3(i.uv, 0)) * lv.x;
    return float4(i.col.rgb * a, a);
}

/* ---- the frame ---- */

float hash(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }

/*
 * A buffer shown: 4 taps a pixel (a buffer larger than the frame is reduced,
 * not aliased). Debanded when lv.xy (the radius, in uv) is given: neighbours
 * at two radii within about one 565 step of the pixel are averaged in, real
 * edges are left alone, then dithered (lv.z: the frame's number).
 */
float4 ps_present(DV i) : SV_Target
{
    float2 dx = ddx(i.uv) * 0.25, dy = ddy(i.uv) * 0.25;
    float3 c = (tsrc.Sample(s_lin, i.uv + dx + dy) + tsrc.Sample(s_lin, i.uv - dx + dy) + tsrc.Sample(s_lin, i.uv + dx - dy) +
        tsrc.Sample(s_lin, i.uv - dx - dy)).rgb / 4;

    if (lv.x > 0)
    {
        const float3 thr = float3(1.25 / 31.0, 1.25 / 63.0, 1.25 / 31.0);
        float a = hash(i.pos.xy) * 6.2831853;
        float3 sum = c;
        float n = 1;

        [unroll] for (int k = 0; k < 8; k++)
        {
            float r = k < 4 ? 0.4 : 1.0;
            float ang = a + k * 1.5707963 + (k < 4 ? 0.0 : 0.7853982);
            float3 s = tsrc.SampleLevel(s_lin, i.uv + float2(cos(ang), sin(ang)) * r * lv.xy, 0).rgb;

            if (all(abs(s - c) <= thr))
            {
                sum += s;
                n += 1;
            }
        }

        c = sum / n + (hash(i.pos.xy + lv.z) - 0.5) / 255.0;
    }

    return float4(c, 1);
}

/* an image over the frame (premultiplied) */
float4 ps_image(DV i) : SV_Target { return tsrc.Sample(s_pt, i.uv); }

/*
 * Catmull-Rom in 5 bilinear taps (the 9 tap form without its corners, whose
 * weights are tiny): the taps' places (in texels) and weights at sp.
 */
struct TAPS { float2 p[5]; float w[5]; };

TAPS catmull_rom(float2 sp)
{
    float2 tc = floor(sp - 0.5) + 0.5;
    float2 f = sp - tc;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 a = tc - 1.0, b = tc + w2 / w12, c = tc + 2.0;
    TAPS t;
    t.p[0] = float2(b.x, a.y); t.w[0] = w12.x * w0.y;
    t.p[1] = float2(a.x, b.y); t.w[1] = w0.x * w12.y;
    t.p[2] = b;                t.w[2] = w12.x * w12.y;
    t.p[3] = float2(c.x, b.y); t.w[3] = w3.x * w12.y;
    t.p[4] = float2(b.x, c.y); t.w[4] = w12.x * w3.y;
    float s = t.w[0] + t.w[1] + t.w[2] + t.w[3] + t.w[4];
    [unroll] for (int k = 0; k < 5; k++) t.w[k] /= s;
    return t;
}

/* Lanczos 2: 4x4 texels, sinc(x) sinc(x / 2) weights */
float2 lz(float2 x)
{
    x = abs(x) * 3.14159265 + 1e-5;
    return x >= 6.2831853 ? 0 : sin(x) * sin(x * 0.5) / (x * x * 0.5);
}

/* a video frame scaled to the screen: mode.x the filter (0 nearest, 1 bilinear, 2 cubic, 3 Lanczos); src: its size */
float4 ps_video(DV i) : SV_Target
{
    float2 size = src.xy;
    uint f = mode.x;
    float3 c;

    if (f == 0)
        c = tsrc.Load(int3(min(int2(i.uv * size), int2(size) - 1), 0)).rgb;
    else if (f == 1)
        c = tsrc.SampleLevel(s_lin, i.uv, 0).rgb;
    else if (f == 2)
    {
        TAPS t = catmull_rom(i.uv * size);
        float4 r = 0;
        [unroll] for (int k = 0; k < 5; k++) r += tsrc.SampleLevel(s_lin, t.p[k] / size, 0) * t.w[k];
        c = saturate(r.rgb);
    }
    else
    {
        float2 sp = i.uv * size - 0.5;
        float2 b = floor(sp), fr = sp - b;
        int2 mx = int2(size) - 1;
        float3 acc = 0;
        float ws = 0;
        [unroll] for (int y = -1; y <= 2; y++)
        [unroll] for (int x = -1; x <= 2; x++)
        {
            float2 w2 = lz(float2(x, y) - fr);
            float w = w2.x * w2.y;
            acc += tsrc.Load(int3(clamp(int2(b) + int2(x, y), 0, mx), 0)).rgb * w;
            ws += w;
        }
        c = saturate(acc / ws);
    }

    return float4(c, 1);
}

/*
 * Weather particles, 3 float4 each: tail.xy head.xy | width kind | rgba, in
 * game pixels placed as the frame is. Six vertices a particle. Rain: a quad
 * along tail -> head, uv.x across (-1..1), uv.y along (0..1). Snow: a square
 * around head, uv in -1..1.
 */
struct PO { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; float kind : TEXCOORD1; };

PO vs_particle(uint id : SV_VertexID)
{
    uint i = id / 6, k = quad_corner(id % 6);
    float4 a = pbuf.Load(i * 3), b = pbuf.Load(i * 3 + 1), col = pbuf.Load(i * 3 + 2);
    float2 t = a.xy * place.xy + place.zw, h = a.zw * place.xy + place.zw;
    float w = b.x * place.x;
    float side = (k & 1) ? 1.0 : -1.0, along = (k >> 1) ? 1.0 : 0.0;
    float2 p, uv;

    if (b.y > 0.5)
    {
        uv = float2(side, along * 2 - 1);
        p = h + uv * w;
    }
    else
    {
        float2 d = h - t;
        float len = length(d);
        float2 dir = len > 0.001 ? d / len : float2(0, 1);
        float2 n = float2(-dir.y, dir.x);
        float hw = max(w * 0.5, 0.75);
        p = lerp(t - dir * hw, h + dir * hw, along) + n * side * (hw + 0.75);
        uv = float2(side, along);
    }

    PO o;
    o.pos = ndc(p);
    o.uv = uv;
    o.col = col;
    o.kind = b.y;
    return o;
}

float4 ps_particle(PO i) : SV_Target
{
    float a;

    if (i.kind > 0.5)
    {
        a = saturate(1 - length(i.uv));
        a = a * a * (3 - 2 * a);
    }
    else
    {
        float x = saturate(1 - abs(i.uv.x));
        a = x * x * (3 - 2 * x) * i.uv.y * i.uv.y;
    }

    a *= i.col.a;
    return float4(i.col.rgb * a, a);
}
