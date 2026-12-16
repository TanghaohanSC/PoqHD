/*
 * PoqHD Direct3D 11 renderer.
 *
 * Presents through a DXGI flip-model swap chain, which lets a borderless
 * full screen window bypass the compositor (independent flip) the way an
 * exclusive mode used to, without its mode switches and alt-tab problems.
 *
 * Every frame is composed from:
 *   - the blurred ambient fill behind letterbox bars (800x600 menus),
 *   - the game frame (16 bit primary), upscaled with a cubic filter and
 *     optionally debanded (smooths the 565 steps of the engine's lighting),
 *   - redrawn menu pictures where the frame shows the originals (poqhd_hdart.c),
 *   - the vector text overlay of the screen text,
 *   - the UI windows, their vector text and the cursor (poqhd_ui.c).
 */
#define COBJMACROS
#include <math.h>
#include <windows.h>
#include <initguid.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <time.h>
#include "render_d3d11.h"
#include "lodepng.h"
#include "core.h"
#include "poqhd.h"
#include "poqhd_dwrite.h"

static void d3d11_layouts_free();

#define MAX_LAYERS POQHD_MAX_UI_LAYERS

/* IDXGISwapChain2 (dxgi1_3.h, not in this SDK): the two methods used, by vtable slot */
#define DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT 64
DEFINE_GUID(IID_IDXGISwapChain2_, 0xa8be2ac4, 0x199f, 0x4946, 0xb3, 0x31, 0x79, 0x59, 0x9f, 0xb9, 0x8d, 0xe7);
typedef HRESULT(STDMETHODCALLTYPE* SETMAXFRAMELATENCYPROC)(void* This, UINT latency);
typedef HANDLE(STDMETHODCALLTYPE* GETFRAMELATENCYOBJECTPROC)(void* This);
#define SWAPCHAIN2_SET_MAX_FRAME_LATENCY 31
#define SWAPCHAIN2_GET_FRAME_LATENCY_OBJECT 33

/* tearing support for variable refresh displays (dxgi1_5.h): IDXGIFactory5::CheckFeatureSupport */
DEFINE_GUID(IID_IDXGIFactory5_, 0x7632e1f5, 0xee65, 0x4dca, 0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d);
typedef HRESULT(STDMETHODCALLTYPE* CHECKFEATURESUPPORTPROC)(void* This, int feature, void* data, UINT size);
#define FACTORY5_CHECK_FEATURE_SUPPORT 28
#define DXGI_FEATURE_PRESENT_ALLOW_TEARING_ 0
#define DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING_ 2048
#define DXGI_PRESENT_ALLOW_TEARING_ 0x200

typedef struct
{
    float dst[4];       /* x0, y0, x1, y1 in NDC */
    float uv[4];        /* u0, v0, u1, v1 */
    float p0[4];
    float p1[4];
    float p2[4];
    float p3[4];        /* ps_rec: x = its own light (kind * 16384 + value, as ps_batch's d.w) */
} D3D11CONSTANTS;

typedef struct
{
    ID3D11Texture2D* tex;
    ID3D11ShaderResourceView* srv;
    int w, h;
} D3D11TEX;

typedef struct
{
    HMODULE d3d11_dll;
    HWND hwnd;
    ID3D11Device* device;
    ID3D11DeviceContext* ctx;
    IDXGISwapChain1* swapchain;
    HANDLE frame_wait;              /* signalled when the swap chain can take a frame without blocking */
    UINT sc_flags;                  /* swap chain flags, ResizeBuffers needs the same */
    BOOL tearing;                   /* frames can be presented immediately (variable refresh) */
    ID3D11RenderTargetView* rtv;
    int bb_w, bb_h;

    ID3D11VertexShader* vs;
    ID3D11PixelShader* ps_copy;
    ID3D11PixelShader* ps_world;
    ID3D11PixelShader* ps_ambient;
    ID3D11PixelShader* ps_light;
    ID3D11PixelShader* ps_solid;
    ID3D11PixelShader* ps_hdart;
    ID3D11PixelShader* ps_rec;
    ID3D11BlendState* blend_mul;        /* dst * src colour: window background darkening */
    ID3D11Buffer* cb;
    ID3D11SamplerState* point;
    ID3D11SamplerState* linear;
    ID3D11BlendState* blend;
    ID3D11RasterizerState* raster;

    D3D11TEX frame;                 /* the game's primary surface, dynamic */

    /* GPU light: unlit colour | light << 16 per pixel, and the lit frame at full precision */
    D3D11TEX gl;
    BOOL gl_on;
    ID3D11Texture2D* lit_tex;
    ID3D11ShaderResourceView* lit_srv;
    ID3D11RenderTargetView* lit_rtv;
    ID3D11Buffer* cb_k;

    /* the blurred frame behind the bars, small (stretched to the bars) */
    ID3D11Texture2D* amb_tex;
    ID3D11ShaderResourceView* amb_srv;
    ID3D11RenderTargetView* amb_rtv;
    int amb_w, amb_h;

    DXGI_FORMAT frame_fmt;
    BOOL frame_565;                 /* the GPU samples B5G6R5 directly */
    WORD* frame_cpu;                /* 16 bit copy when it can not */
    int frame_bpp;

    D3D11TEX text;                  /* screen text overlay, backbuffer size */

    D3D11TEX ui[MAX_LAYERS];
    void* ui_key[MAX_LAYERS];
    DWORD ui_serial[MAX_LAYERS];
    D3D11TEX ui_text[MAX_LAYERS];
    DWORD ui_text_serial[MAX_LAYERS];

    D3D11TEX cursor;
    DWORD cursor_serial;

    D3D11TEX fps;                   /* frame rate counter */
    DWORD fps_serial;
    D3D11TEX menu;                  /* settings overlay */
    DWORD menu_serial;
    D3D11TEX video;                 /* Media Foundation video frame, dynamic */
    DWORD video_serial;

    /* redrawn pictures: the original's pixels (R16_UINT) and the redrawn one, per art */
    D3D11TEX art_orig[POQHD_MAX_ART];
    D3D11TEX art_hd[POQHD_MAX_ART];
    D3D11TEX art_rgba[POQHD_MAX_ART]; /* the original as a picture (premultiplied), GPU drawing */
    D3D11TEX art_rgba_a[POQHD_MAX_ART]; /* the same with its own alpha channel */
    POQHD_ART_LIST hd_list;         /* on the frame shown */
    BYTE hd_draw[POQHD_MAX_ART_REC];  /* 0 not shown, 1 shown, 2 shown with its sides */

    /* GPU drawing: the frame's squares that the records reproduce (R8, 255 = yes) */
    D3D11TEX gpu_mask;
    BOOL gpu_on;
    BYTE* gpu_tile;                 /* per square: 255 drawn from the records, 0 the game's frame */
    short* gpu_min;                 /* per square: the last record covering all of it (those before are not drawn there) */
#ifdef POQHD_DEV
    WORD* gpu_px;                   /* the check: the frame redone from the records */
    BYTE* gpu_st;                   /* per pixel: 0 not drawn, 1 drawn, 2 drawn in a way not redone */
    short* gpu_owner;               /* the record that drew it last */
    BYTE* gpu_check;                /* per square, 255 where the redone frame is the game's */
#endif
    int gpu_w, gpu_h;
    float qp2[4];                   /* the next quad's p2 */
    float qp3[4];                   /* and p3 */

    /* GPU drawing in one draw: the pictures in an atlas, the records as a buffer */
    ID3D11VertexShader* vs_rec;
    ID3D11PixelShader* ps_batch;
    ID3D11Texture2D* atlas;
    ID3D11ShaderResourceView* atlas_srv;
    ID3D11Buffer* recs;
    ID3D11ShaderResourceView* recs_srv;
    float* rec_data;                /* 4 float4 per record */
    BYTE* occ[POQHD_MAX_ART];       /* per picture: which 8x8 blocks have anything to show */

    /* the frame's light as factors (premultiplied by whether there is light), game resolution */

    /*
     * Covered pixels never shaded: per frame pixel the record that last drew
     * it over everything below (R16_UINT, game resolution) goes into the
     * depth buffer, each record is drawn at its own number and only where
     * that is not below it (early depth test).
     */

    ID3D11Texture2D* depth_tex;
    ID3D11DepthStencilView* dsv;
    int depth_w, depth_h;

    ID3D11DepthStencilState* ds_write;
    ID3D11DepthStencilState* ds_test;
    ID3D11DepthStencilState* ds_off;
    ID3D11BlendState* blend_none;   /* no colour written */
    ID3D11PixelShader* ps_cover;    /* the cover depth's records */
    D3D11TEX glyph_tex;             /* vector glyphs of the game's font (coverage), at the screen's resolution */
    D3D11TEX ui_mask[MAX_LAYERS + 1];   /* a UI window's squares drawn from its records (the last: the cursor's) */
    BYTE* ui_tile;                  /* a UI window's squares, as gpu_tile, gpu_min (one window at a time) */
    short* ui_min;
    int ui_squares;
    ID3D11PixelShader* ps_layer;    /* a UI window's picture where it is not drawn from its records */
    BOOL depth_on;                  /* this frame's records are depth tested */

    /* weather particles */
    ID3D11VertexShader* vs_particle;
    ID3D11PixelShader* ps_particle;
    ID3D11Buffer* particles;
    ID3D11ShaderResourceView* particles_srv;
    POQHD_PARTICLE* particle_copy;

    DWORD* scratch;
    size_t scratch_size;

    float frame_no;
    LONG screenshot;
    BOOL gpu_all;                       /* every square drawn from the records */
    D3D11TEX grid_tex;                  /* the frame's light grid (R8_UINT, a level per 4x4 pixels) */
    DWORD grid_id;
    BOOL grid_on;
} D3D11RENDERER;

static D3D11RENDERER g_d3d11;

#ifdef POQHD_DEV
/*
 * GPU time of the frame's steps (dev build): timestamps around them, read
 * back four frames later, averaged over 300 frames into the log.
 */
#define PROF_MARKS 12
#define PROF_RING 4

static ID3D11Query* g_prof_dj[PROF_RING];
static ID3D11Query* g_prof_ts[PROF_RING][PROF_MARKS];
static const char* g_prof_name[PROF_MARKS];
static BOOL g_prof_used[PROF_RING][PROF_MARKS];
static BOOL g_prof_pending[PROF_RING];
static int g_prof_slot;
static double g_prof_sum[PROF_MARKS];
static int g_prof_frames;
static LONG g_prof_hd, g_prof_pak;    /* records drawn redrawn from the pack / with a pack picture */

static void prof_collect(int s)
{
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    UINT64 ts[PROF_MARKS];

    if (!g_prof_pending[s] || ID3D11DeviceContext_GetData(g_d3d11.ctx, (ID3D11Asynchronous*)g_prof_dj[s], &dj, sizeof(dj), 0) != S_OK)
        return;

    g_prof_pending[s] = FALSE;

    for (int i = 0; i < PROF_MARKS; i++)
    {
        if (g_prof_used[s][i] && ID3D11DeviceContext_GetData(g_d3d11.ctx, (ID3D11Asynchronous*)g_prof_ts[s][i], &ts[i], sizeof(UINT64), 0) != S_OK)
            return;
    }

    if (dj.Disjoint || !dj.Frequency)
        return;

    int prev = -1;

    for (int i = 0; i < PROF_MARKS; i++)
    {
        if (!g_prof_used[s][i])
            continue;

        if (prev >= 0)
            g_prof_sum[i] += (double)(ts[i] - ts[prev]) * 1000.0 / dj.Frequency;

        prev = i;
    }

    if (++g_prof_frames == 300)
    {
        char line[512];
        int len = 0;
        double total = 0;

        for (int i = 1; i < PROF_MARKS; i++)
        {
            if (g_prof_name[i] && g_prof_sum[i] > 0)
            {
                len += _snprintf(line + len, sizeof(line) - len, " %s %.2f", g_prof_name[i], g_prof_sum[i] / g_prof_frames);
                total += g_prof_sum[i] / g_prof_frames;
            }
        }

        poqhd_log("gpu time (ms, %dx%d):%s; total %.2f; redrawn %d of %d pack records\n", g_d3d11.bb_w, g_d3d11.bb_h, line, total,
            (int)(g_prof_hd / max(g_prof_frames, 1)), (int)(g_prof_pak / max(g_prof_frames, 1)));
        g_prof_hd = g_prof_pak = 0;
        memset(g_prof_sum, 0, sizeof(g_prof_sum));
        g_prof_frames = 0;
    }
}

static void prof_begin()
{
    int s = g_prof_slot;

    if (!g_prof_dj[s])
    {
        D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };

        if (FAILED(ID3D11Device_CreateQuery(g_d3d11.device, &qd, &g_prof_dj[s])))
            return;

        qd.Query = D3D11_QUERY_TIMESTAMP;

        for (int i = 0; i < PROF_MARKS; i++)
            ID3D11Device_CreateQuery(g_d3d11.device, &qd, &g_prof_ts[s][i]);
    }

    prof_collect(s);

    if (g_prof_pending[s])
        g_prof_pending[s] = FALSE;    /* not ready after four frames: dropped */

    memset(g_prof_used[s], 0, sizeof(g_prof_used[s]));
    ID3D11DeviceContext_Begin(g_d3d11.ctx, (ID3D11Asynchronous*)g_prof_dj[s]);
}

static void prof_mark(int i, const char* name)
{
    int s = g_prof_slot;

    if (!g_prof_dj[s] || !g_prof_ts[s][i])
        return;

    g_prof_name[i] = name;
    g_prof_used[s][i] = TRUE;
    ID3D11DeviceContext_End(g_d3d11.ctx, (ID3D11Asynchronous*)g_prof_ts[s][i]);
}

static void prof_end()
{
    int s = g_prof_slot;

    if (!g_prof_dj[s])
        return;

    ID3D11DeviceContext_End(g_d3d11.ctx, (ID3D11Asynchronous*)g_prof_dj[s]);
    g_prof_pending[s] = TRUE;
    g_prof_slot = (s + 1) % PROF_RING;
}
#else
#define prof_begin()
#define prof_mark(i, name)
#define prof_end()
#endif

/*
 * The atlas of the pictures GPU drawing uses: pages of ATLAS_SIZE squared,
 * filled shelf by shelf; when it is full it starts over (the pictures of the
 * frames after are put in again as they are drawn).
 */
#define ATLAS_SIZE 4096
#define BATCH_MAX 16384             /* records (parts of them) in one draw */
#define ATLAS_PAGES 4
#define ATLAS_PAD 2
#define ATLAS_SHELVES 256

typedef struct
{
    int y, h, x;
} ATLAS_SHELF;

typedef struct
{
    DWORD gen;                      /* valid when it is the atlas's */
    LONG version;                   /* and the picture's */
    short page, x, y;               /* the picture's top left (inside its padding) */
} ATLAS_LOC;

static struct
{
    DWORD gen;
    ATLAS_SHELF shelf[ATLAS_PAGES][ATLAS_SHELVES];
    int shelves[ATLAS_PAGES];
    int bottom[ATLAS_PAGES];
    ATLAS_LOC loc[POQHD_MAX_ART];
    ATLAS_LOC loc_hd[POQHD_MAX_ART];    /* the redrawn version (pack pictures) */
} g_atlas;

static void d3d11_atlas_reset()
{
    g_atlas.gen++;
    memset(g_atlas.shelves, 0, sizeof(g_atlas.shelves));
    memset(g_atlas.bottom, 0, sizeof(g_atlas.bottom));
}

/* ID3DBlob, declared here to avoid depending on d3dcompiler headers */
typedef struct D3DBLOB D3DBLOB;
typedef struct D3DBLOBVTBL
{
    HRESULT(WINAPI* QueryInterface)(D3DBLOB*, REFIID, void**);
    ULONG(WINAPI* AddRef)(D3DBLOB*);
    ULONG(WINAPI* Release)(D3DBLOB*);
    LPVOID(WINAPI* GetBufferPointer)(D3DBLOB*);
    SIZE_T(WINAPI* GetBufferSize)(D3DBLOB*);
} D3DBLOBVTBL;
struct D3DBLOB { D3DBLOBVTBL* lpVtbl; };

typedef HRESULT(WINAPI* D3DCOMPILEPROC)(
    LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, D3DBLOB**, D3DBLOB**);

typedef HRESULT(WINAPI* D3D11CREATEDEVICEPROC)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

static const char SHADERS_HLSL[] =
    "Texture2D t0 : register(t0);\n"
    "SamplerState s0 : register(s0);\n"
    "cbuffer cb : register(b0) { float4 dst; float4 uvr; float4 p0; float4 p1; float4 p2; float4 p3; };\n"
    "struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "\n"
    "VO vs_main(uint id : SV_VertexID)\n"
    "{\n"
    "    float2 t = float2(id & 1, id >> 1);\n"
    "    VO o;\n"
    "    o.pos = float4(lerp(dst.xy, dst.zw, t), 0, 1);\n"
    "    o.uv = lerp(uvr.xy, uvr.zw, t);\n"
    "    return o;\n"
    "}\n"
    "\n"
    "float4 ps_copy(VO i) : SV_Target { return t0.Sample(s0, i.uv); }\n"
    "float4 ps_solid(VO i) : SV_Target { return p0; }\n"
    "\n"
    /*
     * GPU light: pixels the engine's light pass wrote (and nothing else drew
     * over) come as unlit 565 colour + light (level * 256); they are lit here
     * with the per level factors, interpolated, at full precision. Below
     * factor 1 half a 565 step is taken off like the CPU pass, so both agree
     * on brightness. Everything else is the frame as it is.
     */
    "Texture2D<uint> t1 : register(t1);\n"
    "cbuffer ck : register(b1) { float4 K[18]; };\n"
    "float4 ps_light(VO i) : SV_Target\n"
    "{\n"
    "    int3 p = int3(i.pos.xy, 0);\n"
    "    float3 c = t0.Load(p).rgb;\n"
    "    uint e = t1.Load(p);\n"
    "    uint lv = e >> 16;\n"
    "    if (lv != 0xFFFF)\n"
    "    {\n"
    "        uint u = e & 0xFFFF;\n"
    "        float3 v = float3((u >> 11) & 31, (u >> 5) & 63, u & 31);\n"
    "        float lf = lv / 256.0;\n"
    "        int l = min((int)lf, 16);\n"
    "        float3 k = lerp(K[l].rgb, K[l + 1].rgb, saturate(lf - l));\n"
    "        float3 o = v * k;\n"
    "        c = saturate(o / float3(31, 63, 31));\n"
    "    }\n"
    "    return float4(c, 1);\n"
    "}\n"
    "\n"
    "float3 fetch(float2 uv) { return t0.SampleLevel(s0, uv, 0).rgb; }\n"
    /* the frame squares GPU drawing draws (16 frame pixels each) */
    "Texture2D t6 : register(t6);\n"
    "bool gpu_square(float2 fp) { return t6.Load(int3(int2(floor(fp / 16)), 0)).r > 0.5; }\n"
    /* a UI window's picture (p1.xy its size) in the squares not drawn from its records */
    "float4 ps_layer(VO i) : SV_Target { if (gpu_square(i.uv * p1.xy)) discard; return t0.Sample(s0, i.uv); }\n"
    "\n"
    /*
     * Catmull-Rom in 5 bilinear taps (the 9 tap form without its corners,
     * whose weights are tiny); p1 = size, 1/size
     */
    "float3 cubic(float2 uv)\n"
    "{\n"
    "    float2 sp = uv * p1.xy;\n"
    "    float2 tc = floor(sp - 0.5) + 0.5;\n"
    "    float2 f = sp - tc;\n"
    "    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
    "    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
    "    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
    "    float2 w3 = f * f * (-0.5 + 0.5 * f);\n"
    "    float2 w12 = w1 + w2;\n"
    "    float2 a = (tc - 1.0) * p1.zw, b = (tc + w2 / w12) * p1.zw, c = (tc + 2.0) * p1.zw;\n"
    "    float3 r = fetch(float2(b.x, a.y)) * (w12.x * w0.y) + fetch(float2(a.x, b.y)) * (w0.x * w12.y) +\n"
    "        fetch(b) * (w12.x * w12.y) + fetch(float2(c.x, b.y)) * (w3.x * w12.y) + fetch(float2(b.x, c.y)) * (w12.x * w3.y);\n"
    "    return saturate(r / (w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y));\n"
    "}\n"
    "\n"
    "float hash(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }\n"
    "\n"
    /* Lanczos 2: 4x4 texels, sinc(x) sinc(x / 2) weights */
    "float2 lz(float2 x)\n"
    "{\n"
    "    x = abs(x) * 3.14159265 + 1e-5;\n"
    "    return x >= 6.2831853 ? 0 : sin(x) * sin(x * 0.5) / (x * x * 0.5);\n"
    "}\n"
    "float3 lanczos(float2 uv)\n"
    "{\n"
    "    float2 sp = uv * p1.xy - 0.5;\n"
    "    float2 b = floor(sp), f = sp - b;\n"
    "    int2 mx = int2(p1.xy) - 1;\n"
    "    float3 acc = 0; float ws = 0;\n"
    "    [unroll] for (int j = -1; j <= 2; j++)\n"
    "    [unroll] for (int i = -1; i <= 2; i++)\n"
    "    {\n"
    "        float2 w2 = lz(float2(i, j) - f);\n"
    "        float w = w2.x * w2.y;\n"
    "        acc += t0.Load(int3(clamp(int2(b) + int2(i, j), 0, mx), 0)).rgb * w; ws += w;\n"
    "    }\n"
    "    return saturate(acc / ws);\n"
    "}\n"    "\n"
    /*
     * p0.x = filter (0 nearest, 1 bilinear, 2 cubic), p0.y = deband radius
     * in source pixels (0 off), p0.z = frame number (dither seed).
     * Deband: neighbours at two radii that differ from the pixel by at most
     * about one 565 step are averaged in, real edges are left alone.
     */
    "float4 ps_world(VO i) : SV_Target\n"
    "{\n"
    /* p0.w: GPU drawing draws its squares over this */
    "    if (p0.w > 0.5 && gpu_square(i.uv * p1.xy)) return 0;\n"
    "    float3 c;\n"
    "    if (p0.x < 0.5) c = t0.Load(int3(min(int2(i.uv * p1.xy), int2(p1.xy) - 1), 0)).rgb;\n"
    "    else if (p0.x < 1.5) c = fetch(i.uv);\n"
    "    else if (p0.x < 2.5) c = cubic(i.uv);\n"
    "    else c = lanczos(i.uv);\n"
    "    if (p0.y > 0)\n"
    "    {\n"
    "        const float3 thr = float3(1.25 / 31.0, 1.25 / 63.0, 1.25 / 31.0);\n"
    "        float a = hash(i.pos.xy) * 6.2831853;\n"
    "        float3 sum = c; float n = 1;\n"
    "        [unroll] for (int k = 0; k < 8; k++)\n"
    "        {\n"
    "            float r = (k < 4 ? 0.4 : 1.0) * p0.y;\n"
    "            float ang = a + k * 1.5707963 + (k < 4 ? 0.0 : 0.7853982);\n"
    "            float3 s = fetch(i.uv + float2(cos(ang), sin(ang)) * r * p1.zw);\n"
    "            if (all(abs(s - c) <= thr)) { sum += s; n += 1; }\n"
    "        }\n"
    "        c = sum / n + (hash(i.pos.xy + p0.z) - 0.5) / 255.0;\n"
    "    }\n"
    "    return float4(c, 1);\n"
    "}\n"
    "\n"
    /* blurred, darkened frame behind letterbox bars; p0.xy = tap spacing in uv */
    "float4 ps_ambient(VO i) : SV_Target\n"
    "{\n"
    "    float3 acc = 0; float wsum = 0;\n"
    "    [unroll] for (int y = -3; y <= 3; y++)\n"
    "    [unroll] for (int x = -3; x <= 3; x++)\n"
    "    {\n"
    "        float w = exp(-(x * x + y * y) / 12.0);\n"
    "        acc += fetch(i.uv + float2(x, y) * p0.xy) * w; wsum += w;\n"
    "    }\n"
    "    return float4(acc / wsum * 0.65, 1);\n"
    "}\n"
    "\n"
    /*
     * Weather particles, 3 float4 each: tail.xy head.xy | width kind | rgba.
     * dst.xy = scale, dst.zw = offset from logical to backbuffer pixels,
     * p0.xy = backbuffer size. Six vertices per particle, no vertex buffer.
     * Rain: a quad along tail -> head, uv.x across (-1..1), uv.y along (0..1).
     * Snow: a square around head, uv in -1..1.
     */
    "Buffer<float4> pbuf : register(t2);\n"
    "struct PO { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; float kind : TEXCOORD1; };\n"
    "PO vs_particle(uint id : SV_VertexID)\n"
    "{\n"
    "    uint i = id / 6, c = id % 6;\n"
    "    uint k = c < 3 ? c : (c == 3 ? 2 : (c == 4 ? 1 : 3));\n"
    "    float4 a = pbuf.Load(i * 3), b = pbuf.Load(i * 3 + 1), col = pbuf.Load(i * 3 + 2);\n"
    "    float2 t = a.xy * dst.xy + dst.zw, h = a.zw * dst.xy + dst.zw;\n"
    "    float w = b.x * dst.x;\n"
    "    float side = (k & 1) ? 1.0 : -1.0, along = (k >> 1) ? 1.0 : 0.0;\n"
    "    float2 p, uv;\n"
    "    if (b.y > 0.5)\n"
    "    {\n"
    "        uv = float2(side, along * 2 - 1);\n"
    "        p = h + uv * w;\n"
    "    }\n"
    "    else\n"
    "    {\n"
    "        float2 d = h - t; float len = length(d);\n"
    "        float2 dir = len > 0.001 ? d / len : float2(0, 1);\n"
    "        float2 n = float2(-dir.y, dir.x);\n"
    "        float hw = max(w * 0.5, 0.75);\n"
    "        p = lerp(t - dir * hw, h + dir * hw, along) + n * side * (hw + 0.75);\n"
    "        uv = float2(side, along);\n"
    "    }\n"
    "    PO o;\n"
    "    o.pos = float4(p.x / p0.x * 2 - 1, 1 - p.y / p0.y * 2, 0, 1);\n"
    "    o.uv = uv; o.col = col; o.kind = b.y;\n"
    "    return o;\n"
    "}\n"
    /*
     * Redrawn picture over the frame. uv = frame pixel position; p0 = the
     * picture's top left in the frame and its size, p1.xy = the original's part
     * of the redrawn picture (u0, width), p1.z = 1: draw its sides outside the
     * picture (wide backgrounds). Where the frame still shows the original's
     * pixel the redrawn one is shown, blended over the four nearest pixels.
     */
    "Texture2D<uint> t3 : register(t3);\n"
    "Texture2D t4 : register(t4);\n"

    "float4 ps_hdart(VO i) : SV_Target\n"
    "{\n"
    "    float2 fp = i.uv;\n"
    "    if (p1.w > 0.5 && gpu_square(fp)) discard;\n"
    "    float2 ip = fp - p0.xy;\n"
    "    float2 huv = float2(p1.x + ip.x / p0.z * p1.y, ip.y / p0.w);\n"
    "    if (huv.x < 0 || huv.x > 1 || huv.y < 0 || huv.y > 1) discard;\n"
    "    float4 hd = t4.SampleLevel(s0, huv, 0);\n"
    "    float m;\n"
    "    if (ip.x < 0 || ip.x >= p0.z) m = p1.z;\n"
    "    else\n"
    "    {\n"
    "        float2 b = floor(fp - 0.5), f = fp - 0.5 - b;\n"
    "        float mm[4];\n"
    "        bool any = false;\n"
    "        [unroll] for (int k = 0; k < 4; k++)\n"
    "        {\n"
    "            int2 q = int2(b) + int2(k & 1, k >> 1);\n"
    "            int2 o = q - int2(p0.xy);\n"
    "            float r = -1;\n"
    "            if (all(o >= 0) && all(o < int2(p0.zw)) && all(q >= 0))\n"
    "            {\n"
    "                uint ov = t3.Load(int3(o, 0));\n"
    "                float3 c = t0.Load(int3(q, 0)).rgb;\n"
    "                uint fv = ((uint)round(c.r * 31) << 11) | ((uint)round(c.g * 63) << 5) | (uint)round(c.b * 31);\n"
    "                r = ov == 0xF81F ? -1 : fv == ov ? 1 : 0;\n"
    "                any = any || r > 0;\n"
    "            }\n"
    "            mm[k] = r;\n"
    "        }\n"
    /* the original's see-through pixels next to shown ones: the redrawn picture's own outline (its alpha) */
    "        [unroll] for (int j = 0; j < 4; j++) mm[j] = mm[j] < 0 ? (any ? 1 : 0) : mm[j];\n"
    "        m = lerp(lerp(mm[0], mm[1], f.x), lerp(mm[2], mm[3], f.x), f.y);\n"
    "    }\n"
    "    float a = m * hd.a;\n"
    "    return float4(hd.rgb * a, a);\n"
    "}\n"
    /*
     * A drawing record, in the squares where the records reproduce the frame.
     * uv = frame pixel position; p0 = the picture's top left in the frame and
     * its size (a fill: its colour), p1.xy = the original's part of the
     * picture texture (u0, width), p1.z = opacity, p1.w = kind: bits 0-1
     * keyed / opaque / fill, 4 straight alpha, 8 cubic, 16 tinted (test);
     * p2.xy = texture size. Pictures are premultiplied.
     */
    "float4 cubic4(float2 uv, float2 size)\n"
    "{\n"
    "    float2 sp = uv * size, inv = 1.0 / size;\n"
    "    float2 tc = floor(sp - 0.5) + 0.5;\n"
    "    float2 f = sp - tc;\n"
    "    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
    "    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
    "    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
    "    float2 w3 = f * f * (-0.5 + 0.5 * f);\n"
    "    float2 w12 = w1 + w2;\n"
    "    float2 a = (tc - 1.0) * inv, b = (tc + w2 / w12) * inv, c = (tc + 2.0) * inv;\n"
    "    return (t0.SampleLevel(s0, float2(b.x, a.y), 0) * (w12.x * w0.y) + t0.SampleLevel(s0, float2(a.x, b.y), 0) * (w0.x * w12.y) +\n"
    "        t0.SampleLevel(s0, b, 0) * (w12.x * w12.y) + t0.SampleLevel(s0, float2(c.x, b.y), 0) * (w3.x * w12.y) +\n"
    "        t0.SampleLevel(s0, float2(b.x, c.y), 0) * (w12.x * w3.y)) / (w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y);\n"
    "}\n"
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
    "Texture2D<uint> tg : register(t11);\n"
    "float grid_lf(float2 q)\n"
    "{\n"
    "    uint cols, rows; tg.GetDimensions(cols, rows);\n"
    "    float rf = clamp((64 * q.y + 96) / 256, 0, rows - 1), cf = clamp((64 * q.x - 96) / 256, 0, cols - 1);\n"
    "    int r0 = (int)rf, c0 = (int)cf, r1 = min(r0 + 1, (int)rows - 1), c1 = min(c0 + 1, (int)cols - 1);\n"
    "    float wy = rf - r0, wx = cf - c0;\n"
    "    float a = lerp((float)tg.Load(int3(c0, r0, 0)), (float)tg.Load(int3(c1, r0, 0)), wx);\n"
    "    float b = lerp((float)tg.Load(int3(c0, r1, 0)), (float)tg.Load(int3(c1, r1, 0)), wx);\n"
    "    return lerp(a, b, wy);\n"
    "}\n"
    "float3 light_k(float lf) { int l = min((int)lf, 16); return lerp(K[l].rgb, K[l + 1].rgb, saturate(lf - l)); }\n"
    /* a record's own light: w = kind * 16384 + value (a row, a level * 256), kind > 0 */
    "float3 own_light(float2 fp, float w)\n"
    "{\n"
    "    float lk = floor(w / 16384), lv = w - lk * 16384;\n"
    "    return light_k(lk > 3.5 ? lv / 256 : grid_lf(lk > 2.5 ? float2(fp.x - 0.5, lv) : fp - 0.5));\n"
    "}\n"
    "float4 ps_rec(VO i) : SV_Target\n"
    "{\n"
    "    float2 fp = i.uv;\n"
    "    if (!gpu_square(fp)) discard;\n"
    "    uint k = (uint)p1.w;\n"
    "    float4 c;\n"
    "    if ((k & 3) == 2) c = float4(p0.rgb, 1);\n"
    "    else\n"
    "    {\n"
    "        float2 ip = fp - p0.xy;\n"
    "        if (k & 64) ip.x = p0.z - ip.x;\n"    /* mirrored (within its size) */
    "        if (k & 128) ip.y = p0.w - ip.y;\n"
    "        float2 uv = float2(p1.x + ip.x / p0.z * p1.y, ip.y / p0.w);\n"
    /*
     * Originals (8): colour filtered, see-through exactly on the original's
     * pixels, so pictures that meet (ground tiles) meet without a seam; their
     * texture is straight, the see-through pixels coloured like their
     * neighbours. Redrawn pictures (4): their own alpha, straight.
     */
    "        if (k & 8)\n"
    "        {\n"
    "            c.rgb = cubic4(uv, p2.xy).rgb;\n"
    "            c.a = t0.Load(int3(clamp(int2(floor(uv * p2.xy)), 0, int2(p2.xy) - 1), 0)).a;\n"
    "            c.rgb *= c.a;\n"
    "        }\n"
    "        else c = t0.SampleLevel(s0, uv, 0);\n"
    "        if (k & 4) c.rgb *= c.a;\n"
    "        c = saturate(c);\n"
    "        c.rgb = min(c.rgb, c.a);\n"
    "        if ((k & 3) == 1) c = float4(c.a > 0.001 ? c.rgb / c.a : 0, 1);\n"
    "        c *= p1.z;\n"
    "    }\n"
    /* lit: its own light, or the frame's light records; the light as meant (v * K, no integer truncation) */
    "    if (k & 32) c.rgb *= own_light(fp, p3.x);\n"
    "    if (k & 16) c.rgb = lerp(c.rgb, float3(0, c.a, 0), 0.2);\n"
    "    return c;\n"
    "}\n"
    /*
     * The records in one draw: 4 float4 each from t8, 6 vertices per record.
     * a = the part drawn (frame pixels), b = the picture's top left in the
     * frame and its size, c = its place in the atlas (t7: texel x, y, texels
     * per frame pixel, page; a fill: its colour), d = opacity, kind (as
     * ps_rec). dst.xy = frame -> backbuffer scale, dst.zw = offset, p0.xy =
     * backbuffer size, p2.zw = frame size.
     */
    "Texture2DArray ta : register(t7);\n"
    "Buffer<float4> rbuf : register(t8);\n"
    "struct RO { float4 pos : SV_Position; float2 fp : TEXCOORD0; nointerpolation float4 b : TEXCOORD1;\n"
    "    nointerpolation float4 c : TEXCOORD2; nointerpolation float4 d : TEXCOORD3; };\n"
    "RO vs_rec(uint id : SV_VertexID)\n"
    "{\n"
    "    uint i = id / 6, v = id % 6;\n"
    "    uint k = v < 3 ? v : (v == 3 ? 2 : (v == 4 ? 1 : 3));\n"
    "    float4 a = rbuf.Load(i * 4);\n"
    "    float2 fp = lerp(a.xy, a.zw, float2(k & 1, k >> 1));\n"
    "    float2 p = fp * dst.xy + dst.zw;\n"
    "    RO o;\n"
    "    o.pos = float4(p.x / p0.x * 2 - 1, 1 - p.y / p0.y * 2, 0, 1);\n"
    "    o.fp = fp; o.b = rbuf.Load(i * 4 + 1); o.c = rbuf.Load(i * 4 + 2); o.d = rbuf.Load(i * 4 + 3);\n"
    "    o.pos.z = (o.d.z + 0.5) / 65535.0;    /* half a step above its own cover depth: never below it by rounding */\n"
    "    return o;\n"
    "}\n"

    "float4 cubic_atlas(float2 tp, float page)\n"
    "{\n"
    "    float2 size; float n; ta.GetDimensions(size.x, size.y, n);\n"
    "    float2 inv = 1.0 / size;\n"
    "    float2 tc = floor(tp - 0.5) + 0.5;\n"
    "    float2 f = tp - tc;\n"
    "    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
    "    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
    "    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
    "    float2 w3 = f * f * (-0.5 + 0.5 * f);\n"
    "    float2 w12 = w1 + w2;\n"
    "    float2 a = (tc - 1.0) * inv, b = (tc + w2 / w12) * inv, c = (tc + 2.0) * inv;\n"
    "    return (ta.SampleLevel(s0, float3(b.x, a.y, page), 0) * (w12.x * w0.y) + ta.SampleLevel(s0, float3(a.x, b.y, page), 0) * (w0.x * w12.y) +\n"
    "        ta.SampleLevel(s0, float3(b, page), 0) * (w12.x * w12.y) + ta.SampleLevel(s0, float3(c.x, b.y, page), 0) * (w3.x * w12.y) +\n"
    "        ta.SampleLevel(s0, float3(b.x, c.y, page), 0) * (w12.x * w3.y)) / (w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y);\n"
    "}\n"
    /* only the squares GPU drawing draws come here */
    "Texture2D<float> tgl : register(t12);\n"
    "float4 ps_batch(RO i) : SV_Target\n"
    "{\n"
    "    float2 fp = i.fp;\n"
    "    uint k = (uint)i.d.y;\n"
    /* a glyph (256): its vector coverage (c: texels, c.zw its size; b its box in frame pixels), its colour d.w (565) */
    "    if (k & 256)\n"
    "    {\n"
    "        float2 gs; tgl.GetDimensions(gs.x, gs.y);\n"
    "        float a = tgl.SampleLevel(s0, (i.c.xy + (fp - i.b.xy) / i.b.zw * i.c.zw) / gs, 0);\n"
    "        uint cc = (uint)i.d.w;\n"
    "        float3 rgb = float3((cc >> 11) & 31, (cc >> 5) & 63, cc & 31) / float3(31, 63, 31);\n"
    "        float4 g = float4(rgb * a, a) * i.d.x;\n"
    "        if (k & 16) g.rgb = lerp(g.rgb, float3(0, g.a, 0), 0.2);\n"
    "        return g;\n"
    "    }\n"
    "    float4 c;\n"
    "    if ((k & 3) == 2) c = float4(i.c.rgb, 1);\n"
    "    else\n"
    "    {\n"
    "        float2 ip = fp - i.b.xy;\n"
    "        if (k & 64) ip.x = i.b.z - ip.x;\n"    /* mirrored (within its size) */
    "        if (k & 128) ip.y = i.b.w - ip.y;\n"
    "        float2 tp = i.c.xy + ip * i.c.z;\n"
    "        int2 lo = int2(i.c.xy), hi = int2(i.c.xy + i.b.zw * i.c.z) - 1;\n"
    /* an original (8): cubic; a redrawn one (more texels a pixel): bilinear. The outline is the original's either way */
    "        float2 asz; float an; ta.GetDimensions(asz.x, asz.y, an);\n"
    "        c.rgb = (k & 8) ? cubic_atlas(tp, i.c.w).rgb : ta.SampleLevel(s0, float3(tp / asz, i.c.w), 0).rgb;\n"
    "        c.a = ta.Load(int4(clamp(int2(floor(tp)), lo, hi), (int)i.c.w, 0)).a;\n"
    "        c.rgb *= c.a;\n"
    "        c = saturate(c);\n"
    "        c.rgb = min(c.rgb, c.a);\n"
    "        if ((k & 3) == 1) c = float4(c.a > 0.001 ? c.rgb / c.a : 0, 1);\n"
    "        c *= i.d.x;\n"
    "    }\n"
    /* lit: its own light (d.w: kind * 16384 + value, a row, a level * 256) */
    "    if (k & 32) c.rgb *= own_light(fp, i.d.w);\n"
    "    if (k & 16) c.rgb = lerp(c.rgb, float3(0, c.a, 0), 0.2);\n"
    "    return c;\n"
    "}\n"
    /* the cover depth: a record's pixels that nothing shows through (its depth from vs_rec) */
    "void ps_cover(RO i)\n"
    "{\n"
    "    uint k = (uint)i.d.y;\n"
    "    if ((k & 3) == 0)\n"
    "    {\n"
    "        float2 ip = i.fp - i.b.xy;\n"
    "        if (k & 64) ip.x = i.b.z - ip.x;\n"
    "        if (k & 128) ip.y = i.b.w - ip.y;\n"
    "        float2 tp = i.c.xy + ip * i.c.z;\n"
    "        int2 lo = int2(i.c.xy), hi = int2(i.c.xy + i.b.zw * i.c.z) - 1;\n"
    "        if (ta.Load(int4(clamp(int2(floor(tp)), lo, hi), (int)i.c.w, 0)).a < 0.5) discard;\n"
    "    }\n"
    "}\n"
    "float4 ps_particle(PO i) : SV_Target\n"
    "{\n"
    "    float a;\n"
    "    if (i.kind > 0.5) { a = saturate(1 - length(i.uv)); a = a * a * (3 - 2 * a); }\n"
    "    else { float x = saturate(1 - abs(i.uv.x)); a = x * x * (3 - 2 * x) * i.uv.y * i.uv.y; }\n"
    "    a *= i.col.a;\n"
    "    return float4(i.col.rgb * a, a);\n"
    "}\n";

#define SAFE_RELEASE(type, p) do { if (p) { type##_Release(p); (p) = NULL; } } while (0)

static void d3d11_tex_free(D3D11TEX* t)
{
    SAFE_RELEASE(ID3D11ShaderResourceView, t->srv);
    SAFE_RELEASE(ID3D11Texture2D, t->tex);
    t->w = t->h = 0;
}

static BOOL d3d11_tex_alloc(D3D11TEX* t, int w, int h, DXGI_FORMAT fmt, BOOL dynamic)
{
    if (t->tex && t->w == w && t->h == h)
        return TRUE;

    d3d11_tex_free(t);

    if (w <= 0 || h <= 0)
        return FALSE;

    D3D11_TEXTURE2D_DESC desc;
    memset(&desc, 0, sizeof(desc));
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0;

    if (FAILED(ID3D11Device_CreateTexture2D(g_d3d11.device, &desc, NULL, &t->tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_d3d11.device, (ID3D11Resource*)t->tex, NULL, &t->srv)))
    {
        d3d11_tex_free(t);
        return FALSE;
    }

    t->w = w;
    t->h = h;
    return TRUE;
}

static DWORD* d3d11_scratch(size_t pixels)
{
    if (g_d3d11.scratch_size < pixels)
    {
        free(g_d3d11.scratch);
        g_d3d11.scratch = malloc(pixels * 4);
        g_d3d11.scratch_size = g_d3d11.scratch ? pixels : 0;
    }

    return g_d3d11.scratch;
}

BOOL d3d11_is_available()
{
    HMODULE dll = real_LoadLibraryA("d3d11.dll");
    HMODULE dxgi = real_LoadLibraryA("dxgi.dll");

    /* CreateDXGIFactory2 (Windows 8.1+) as a proxy for flip-model support */
    return dll && dxgi &&
        real_GetProcAddress(dll, "D3D11CreateDevice") &&
        real_GetProcAddress(dxgi, "CreateDXGIFactory2");
}

static BOOL d3d11_compile(D3DCOMPILEPROC compile, const char* entry, const char* target, D3DBLOB** code)
{
    D3DBLOB* errors = NULL;

    HRESULT hr = compile(
        SHADERS_HLSL, sizeof(SHADERS_HLSL) - 1, "poqhd", NULL, NULL, entry, target, 1 << 15 /* optimization level 3 */,
        0, code, &errors);

    if (FAILED(hr) || !*code)
    {
        poqhd_log("d3d11: compiling %s failed %08X %s\n", entry, (unsigned)hr,
            errors ? (char*)errors->lpVtbl->GetBufferPointer(errors) : "");
    }

    if (errors)
        errors->lpVtbl->Release(errors);

    return SUCCEEDED(hr) && *code;
}

static BOOL d3d11_create_shaders()
{
    HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
    D3DCOMPILEPROC compile = compiler ? (D3DCOMPILEPROC)GetProcAddress(compiler, "D3DCompile") : NULL;

    if (!compile)
    {
        poqhd_log("d3d11: d3dcompiler_47.dll not available\n");
        return FALSE;
    }

    static const char* ps_entries[] = { "ps_copy", "ps_world", "ps_ambient", "ps_light", "ps_solid", "ps_hdart", "ps_rec", "ps_layer" };
    ID3D11PixelShader** ps[] = { &g_d3d11.ps_copy, &g_d3d11.ps_world, &g_d3d11.ps_ambient, &g_d3d11.ps_light, &g_d3d11.ps_solid, &g_d3d11.ps_hdart, &g_d3d11.ps_rec, &g_d3d11.ps_layer };
    D3DBLOB* code = NULL;
    BOOL ok = TRUE;

    if (d3d11_compile(compile, "vs_main", "vs_4_0", &code))
    {
        ok = SUCCEEDED(ID3D11Device_CreateVertexShader(g_d3d11.device,
            code->lpVtbl->GetBufferPointer(code), code->lpVtbl->GetBufferSize(code), NULL, &g_d3d11.vs));

        code->lpVtbl->Release(code);
    }
    else
    {
        ok = FALSE;
    }

    /* weather particles; the renderer works without them */
    if (ok && d3d11_compile(compile, "vs_particle", "vs_4_0", &code))
    {
        ID3D11Device_CreateVertexShader(g_d3d11.device,
            code->lpVtbl->GetBufferPointer(code), code->lpVtbl->GetBufferSize(code), NULL, &g_d3d11.vs_particle);
        code->lpVtbl->Release(code);
    }

    /* GPU drawing in one draw; without it record by record */
    if (ok && d3d11_compile(compile, "vs_rec", "vs_4_0", &code))
    {
        ID3D11Device_CreateVertexShader(g_d3d11.device,
            code->lpVtbl->GetBufferPointer(code), code->lpVtbl->GetBufferSize(code), NULL, &g_d3d11.vs_rec);
        code->lpVtbl->Release(code);
    }


    if (ok && d3d11_compile(compile, "ps_batch", "ps_4_1", &code))
    {
        ID3D11Device_CreatePixelShader(g_d3d11.device,
            code->lpVtbl->GetBufferPointer(code), code->lpVtbl->GetBufferSize(code), NULL, &g_d3d11.ps_batch);
        code->lpVtbl->Release(code);
    }

    if (ok && d3d11_compile(compile, "ps_cover", "ps_4_1", &code))
    {
        ID3D11Device_CreatePixelShader(g_d3d11.device,
            code->lpVtbl->GetBufferPointer(code), code->lpVtbl->GetBufferSize(code), NULL, &g_d3d11.ps_cover);
        code->lpVtbl->Release(code);
    }

    if (ok && d3d11_compile(compile, "ps_particle", "ps_4_0", &code))
    {
        ID3D11Device_CreatePixelShader(g_d3d11.device,
            code->lpVtbl->GetBufferPointer(code), code->lpVtbl->GetBufferSize(code), NULL, &g_d3d11.ps_particle);
        code->lpVtbl->Release(code);
    }

    for (int i = 0; ok && i < (int)(sizeof(ps_entries) / sizeof(ps_entries[0])); i++)
    {
        code = NULL;

        if (!d3d11_compile(compile, ps_entries[i], i >= 5 ? "ps_4_1" : "ps_4_0", &code))
            return FALSE;

        ok = SUCCEEDED(ID3D11Device_CreatePixelShader(g_d3d11.device,
            code->lpVtbl->GetBufferPointer(code), code->lpVtbl->GetBufferSize(code), NULL, ps[i]));

        code->lpVtbl->Release(code);
    }

    return ok;
}

static BOOL d3d11_create_states()
{
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = sizeof(D3D11CONSTANTS);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    D3D11_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;

    D3D11_BLEND_DESC bld;
    memset(&bld, 0, sizeof(bld));
    bld.RenderTarget[0].BlendEnable = TRUE;
    bld.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;            /* layers are premultiplied */
    bld.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bld.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;

    BOOL ok = SUCCEEDED(ID3D11Device_CreateBuffer(g_d3d11.device, &bd, NULL, &g_d3d11.cb));

    bd.ByteWidth = 18 * 16;
    ok = ok && SUCCEEDED(ID3D11Device_CreateBuffer(g_d3d11.device, &bd, NULL, &g_d3d11.cb_k));

    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    ok = ok && SUCCEEDED(ID3D11Device_CreateSamplerState(g_d3d11.device, &sd, &g_d3d11.point));

    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    ok = ok && SUCCEEDED(ID3D11Device_CreateSamplerState(g_d3d11.device, &sd, &g_d3d11.linear));

    ok = ok && SUCCEEDED(ID3D11Device_CreateBlendState(g_d3d11.device, &bld, &g_d3d11.blend));

    bld.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
    bld.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_COLOR;
    bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    ok = ok && SUCCEEDED(ID3D11Device_CreateBlendState(g_d3d11.device, &bld, &g_d3d11.blend_mul));
    ok = ok && SUCCEEDED(ID3D11Device_CreateRasterizerState(g_d3d11.device, &rd, &g_d3d11.raster));

    /* GPU drawing's depth: written by the cover pass, tested (not written) by the records */
    D3D11_DEPTH_STENCIL_DESC dd;
    memset(&dd, 0, sizeof(dd));
    dd.DepthEnable = TRUE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;

    if (ok && FAILED(ID3D11Device_CreateDepthStencilState(g_d3d11.device, &dd, &g_d3d11.ds_write)))
        g_d3d11.ds_write = NULL;

    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;

    if (ok && FAILED(ID3D11Device_CreateDepthStencilState(g_d3d11.device, &dd, &g_d3d11.ds_test)))
        g_d3d11.ds_test = NULL;

    dd.DepthEnable = FALSE;

    if (ok && FAILED(ID3D11Device_CreateDepthStencilState(g_d3d11.device, &dd, &g_d3d11.ds_off)))
        g_d3d11.ds_off = NULL;

    bld.RenderTarget[0].BlendEnable = FALSE;
    bld.RenderTarget[0].RenderTargetWriteMask = 0;

    if (ok && FAILED(ID3D11Device_CreateBlendState(g_d3d11.device, &bld, &g_d3d11.blend_none)))
        g_d3d11.blend_none = NULL;


    return ok;
}

static BOOL d3d11_create_swapchain()
{
    IDXGIDevice1* dxgi_device = NULL;
    IDXGIAdapter* adapter = NULL;
    IDXGIFactory2* factory = NULL;
    BOOL ok = FALSE;

    if (SUCCEEDED(ID3D11Device_QueryInterface(g_d3d11.device, &IID_IDXGIDevice1, (void**)&dxgi_device)) &&
        SUCCEEDED(IDXGIDevice1_GetAdapter(dxgi_device, &adapter)) &&
        SUCCEEDED(IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2, (void**)&factory)))
    {
        DXGI_ADAPTER_DESC ad;

        if (SUCCEEDED(IDXGIAdapter_GetDesc(adapter, &ad)))
            poqhd_log("d3d11: adapter %ls\n", ad.Description);

        IDXGIDevice1_SetMaximumFrameLatency(dxgi_device, 1);

        DXGI_SWAP_CHAIN_DESC1 desc;
        memset(&desc, 0, sizeof(desc));
        desc.Width = g_ddraw.render.width;
        desc.Height = g_ddraw.render.height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

        /* allowed to tear, so variable refresh can follow the game (only used with frame_pacing=1) */
        IUnknown* factory5 = NULL;
        BOOL tearing = FALSE;

        if (SUCCEEDED(IDXGIFactory2_QueryInterface(factory, &IID_IDXGIFactory5_, (void**)&factory5)))
        {
            void** vtbl = *(void***)factory5;

            if (FAILED(((CHECKFEATURESUPPORTPROC)vtbl[FACTORY5_CHECK_FEATURE_SUPPORT])(
                factory5, DXGI_FEATURE_PRESENT_ALLOW_TEARING_, &tearing, sizeof(tearing))))
            {
                tearing = FALSE;
            }

            IUnknown_Release(factory5);
        }

        if (tearing)
            desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING_;

        HRESULT hr = IDXGIFactory2_CreateSwapChainForHwnd(
            factory, (IUnknown*)g_d3d11.device, g_ddraw.hwnd, &desc, NULL, NULL, &g_d3d11.swapchain);

        if (FAILED(hr))
        {
            /* Windows 8.1 */
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;

            hr = IDXGIFactory2_CreateSwapChainForHwnd(
                factory, (IUnknown*)g_d3d11.device, g_ddraw.hwnd, &desc, NULL, NULL, &g_d3d11.swapchain);
        }

        if (SUCCEEDED(hr))
        {
            /* the game handles alt+enter itself (or not at all) */
            IDXGIFactory2_MakeWindowAssociation(factory, g_ddraw.hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
            g_d3d11.bb_w = desc.Width;
            g_d3d11.bb_h = desc.Height;
            g_d3d11.sc_flags = desc.Flags;
            g_d3d11.tearing = tearing;
            poqhd_log("d3d11: variable refresh presentation %s\n", tearing ? "supported" : "not supported");
            ok = TRUE;

            IUnknown* sc2 = NULL;

            if (SUCCEEDED(IDXGISwapChain1_QueryInterface(g_d3d11.swapchain, &IID_IDXGISwapChain2_, (void**)&sc2)))
            {
                void** vtbl = *(void***)sc2;
                ((SETMAXFRAMELATENCYPROC)vtbl[SWAPCHAIN2_SET_MAX_FRAME_LATENCY])(sc2, 1);
                g_d3d11.frame_wait = ((GETFRAMELATENCYOBJECTPROC)vtbl[SWAPCHAIN2_GET_FRAME_LATENCY_OBJECT])(sc2);
                IUnknown_Release(sc2);
            }
        }
        else
        {
            poqhd_log("d3d11: CreateSwapChainForHwnd failed %08X\n", (unsigned)hr);
        }
    }

    SAFE_RELEASE(IDXGIFactory2, factory);
    SAFE_RELEASE(IDXGIAdapter, adapter);
    SAFE_RELEASE(IDXGIDevice1, dxgi_device);

    return ok;
}

static void d3d11_ambient_free()
{
    SAFE_RELEASE(ID3D11RenderTargetView, g_d3d11.amb_rtv);
    SAFE_RELEASE(ID3D11ShaderResourceView, g_d3d11.amb_srv);
    SAFE_RELEASE(ID3D11Texture2D, g_d3d11.amb_tex);
    g_d3d11.amb_w = g_d3d11.amb_h = 0;
}

static void d3d11_light_free()
{
    d3d11_tex_free(&g_d3d11.gl);
    SAFE_RELEASE(ID3D11RenderTargetView, g_d3d11.lit_rtv);
    SAFE_RELEASE(ID3D11ShaderResourceView, g_d3d11.lit_srv);
    SAFE_RELEASE(ID3D11Texture2D, g_d3d11.lit_tex);
    g_d3d11.gl_on = FALSE;
}

/* GPU light: the light input (dynamic) and the lit frame (float render target), game resolution */
static void d3d11_light_alloc(int w, int h)
{
    D3D11_TEXTURE2D_DESC desc;
    memset(&desc, 0, sizeof(desc));
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    if (!d3d11_tex_alloc(&g_d3d11.gl, w, h, DXGI_FORMAT_R32_UINT, TRUE) ||
        FAILED(ID3D11Device_CreateTexture2D(g_d3d11.device, &desc, NULL, &g_d3d11.lit_tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_d3d11.device, (ID3D11Resource*)g_d3d11.lit_tex, NULL, &g_d3d11.lit_srv)) ||
        FAILED(ID3D11Device_CreateRenderTargetView(g_d3d11.device, (ID3D11Resource*)g_d3d11.lit_tex, NULL, &g_d3d11.lit_rtv)))
    {
        poqhd_log("d3d11: GPU light resources failed\n");
        d3d11_light_free();
    }
}

/* (re)creates everything that depends on the display mode */
static BOOL d3d11_resize()
{
    SAFE_RELEASE(ID3D11RenderTargetView, g_d3d11.rtv);
    ID3D11DeviceContext_ClearState(g_d3d11.ctx);

    if (g_d3d11.bb_w != (int)g_ddraw.render.width || g_d3d11.bb_h != (int)g_ddraw.render.height)
    {
        HRESULT hr = IDXGISwapChain1_ResizeBuffers(
            g_d3d11.swapchain, 0, g_ddraw.render.width, g_ddraw.render.height, DXGI_FORMAT_UNKNOWN,
            g_d3d11.sc_flags);

        if (FAILED(hr))
        {
            poqhd_log("d3d11: ResizeBuffers %dx%d failed %08X\n", g_ddraw.render.width, g_ddraw.render.height, (unsigned)hr);
            return FALSE;
        }

        g_d3d11.bb_w = g_ddraw.render.width;
        g_d3d11.bb_h = g_ddraw.render.height;
    }

    ID3D11Texture2D* bb = NULL;

    if (FAILED(IDXGISwapChain1_GetBuffer(g_d3d11.swapchain, 0, &IID_ID3D11Texture2D, (void**)&bb)))
        return FALSE;

    HRESULT hr = ID3D11Device_CreateRenderTargetView(g_d3d11.device, (ID3D11Resource*)bb, NULL, &g_d3d11.rtv);
    ID3D11Texture2D_Release(bb);

    if (FAILED(hr))
        return FALSE;

    if (g_ddraw.bpp != 16 && g_ddraw.bpp != 32)
    {
        poqhd_log("d3d11: %d bpp is not supported\n", g_ddraw.bpp);
        return FALSE;
    }

    /* 16 bit frames are sampled as B5G6R5 where the GPU can (all D3D11.1 hardware) */
    UINT support = 0;

    g_d3d11.frame_565 =
        g_ddraw.bpp == 16 &&
        SUCCEEDED(ID3D11Device_CheckFormatSupport(g_d3d11.device, DXGI_FORMAT_B5G6R5_UNORM, &support)) &&
        (support & D3D11_FORMAT_SUPPORT_TEXTURE2D) && (support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE);

    g_d3d11.frame_fmt = g_d3d11.frame_565 ? DXGI_FORMAT_B5G6R5_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    g_d3d11.frame_bpp = g_ddraw.bpp;

    d3d11_tex_free(&g_d3d11.frame);

    if (!d3d11_tex_alloc(&g_d3d11.frame, g_ddraw.width, g_ddraw.height, g_d3d11.frame_fmt, TRUE))
    {
        poqhd_log("d3d11: frame texture %dx%d failed\n", g_ddraw.width, g_ddraw.height);
        return FALSE;
    }

    d3d11_light_free();
    d3d11_ambient_free();

    if (g_ddraw.bpp == 32)
        d3d11_light_alloc(g_ddraw.width, g_ddraw.height);

    free(g_d3d11.frame_cpu);
    g_d3d11.frame_cpu = NULL;

    if (g_ddraw.bpp == 16 && !g_d3d11.frame_565)
    {
        g_d3d11.frame_cpu = malloc((size_t)g_ddraw.width * g_ddraw.height * 2);

        if (!g_d3d11.frame_cpu)
            return FALSE;
    }

    d3d11_tex_free(&g_d3d11.text);

    if (g_poqhd.hdtext)
        d3d11_tex_alloc(&g_d3d11.text, g_ddraw.render.width, g_ddraw.render.height, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE);

    /* force a rebuild for the new size */
    poqhd_text_frame(NULL, 0, NULL, 0);

    InterlockedExchange(&g_ddraw.render.surface_updated, TRUE);

    poqhd_log("d3d11: %dx%d %dbpp (%s) on %dx%d\n", g_ddraw.width, g_ddraw.height, g_ddraw.bpp,
        g_d3d11.frame_565 ? "565" : "converted", g_d3d11.bb_w, g_d3d11.bb_h);

    return TRUE;
}

BOOL d3d11_create()
{
    if (g_d3d11.device && g_d3d11.swapchain && g_d3d11.hwnd == g_ddraw.hwnd)
        return d3d11_resize();

    d3d11_release();

    if (!g_d3d11.d3d11_dll)
        g_d3d11.d3d11_dll = real_LoadLibraryA("d3d11.dll");

    D3D11CREATEDEVICEPROC create_device =
        g_d3d11.d3d11_dll ? (D3D11CREATEDEVICEPROC)real_GetProcAddress(g_d3d11.d3d11_dll, "D3D11CreateDevice") : NULL;

    if (!create_device)
        return FALSE;

    static const D3D_FEATURE_LEVEL levels[] =
    {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };

    D3D_FEATURE_LEVEL level;
    HRESULT hr = create_device(
        NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels, 4, D3D11_SDK_VERSION, &g_d3d11.device, &level, &g_d3d11.ctx);

    if (FAILED(hr))
    {
        /* runtimes without 11_1 reject the whole list */
        hr = create_device(
            NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels + 1, 3, D3D11_SDK_VERSION, &g_d3d11.device, &level, &g_d3d11.ctx);
    }

    if (FAILED(hr))
    {
        poqhd_log("d3d11: D3D11CreateDevice failed %08X\n", (unsigned)hr);
        return FALSE;
    }

    g_d3d11.hwnd = g_ddraw.hwnd;

    if (!d3d11_create_shaders() || !d3d11_create_states() || !d3d11_create_swapchain())
    {
        d3d11_release();
        return FALSE;
    }

    poqhd_log("d3d11: device created, feature level %X\n", (unsigned)level);

    return d3d11_resize();
}

BOOL d3d11_release()
{
    if (g_d3d11.ctx)
        ID3D11DeviceContext_ClearState(g_d3d11.ctx);

    d3d11_tex_free(&g_d3d11.frame);
    d3d11_tex_free(&g_d3d11.text);
    d3d11_tex_free(&g_d3d11.cursor);
    d3d11_light_free();
    d3d11_ambient_free();
    d3d11_tex_free(&g_d3d11.fps);
    d3d11_tex_free(&g_d3d11.menu);
    d3d11_tex_free(&g_d3d11.video);

    for (int i = 0; i < POQHD_MAX_ART; i++)
    {
        d3d11_tex_free(&g_d3d11.art_orig[i]);
        d3d11_tex_free(&g_d3d11.art_hd[i]);
        d3d11_tex_free(&g_d3d11.art_rgba[i]);
        d3d11_tex_free(&g_d3d11.art_rgba_a[i]);
    }

    d3d11_tex_free(&g_d3d11.gpu_mask);
    d3d11_tex_free(&g_d3d11.glyph_tex);
    d3d11_layouts_free();

    for (int i = 0; i <= MAX_LAYERS; i++)
        d3d11_tex_free(&g_d3d11.ui_mask[i]);

    free(g_d3d11.ui_tile);
    free(g_d3d11.ui_min);
    g_d3d11.ui_tile = NULL;
    g_d3d11.ui_min = NULL;
    g_d3d11.ui_squares = 0;
    g_d3d11.gpu_on = FALSE;

    g_d3d11.hd_list.n = 0;

    for (int i = 0; i < MAX_LAYERS; i++)
    {
        d3d11_tex_free(&g_d3d11.ui[i]);
        d3d11_tex_free(&g_d3d11.ui_text[i]);
        g_d3d11.ui_key[i] = NULL;
    }

    SAFE_RELEASE(ID3D11RenderTargetView, g_d3d11.rtv);
    SAFE_RELEASE(IDXGISwapChain1, g_d3d11.swapchain);

    if (g_d3d11.frame_wait)
    {
        CloseHandle(g_d3d11.frame_wait);
        g_d3d11.frame_wait = NULL;
    }
    SAFE_RELEASE(ID3D11ShaderResourceView, g_d3d11.particles_srv);
    SAFE_RELEASE(ID3D11Buffer, g_d3d11.particles);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_particle);
    SAFE_RELEASE(ID3D11VertexShader, g_d3d11.vs_particle);
    SAFE_RELEASE(ID3D11RasterizerState, g_d3d11.raster);
    SAFE_RELEASE(ID3D11BlendState, g_d3d11.blend);
    SAFE_RELEASE(ID3D11BlendState, g_d3d11.blend_mul);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_solid);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_layer);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_hdart);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_rec);
    SAFE_RELEASE(ID3D11VertexShader, g_d3d11.vs_rec);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_batch);

    SAFE_RELEASE(ID3D11DepthStencilState, g_d3d11.ds_write);
    SAFE_RELEASE(ID3D11DepthStencilState, g_d3d11.ds_test);
    SAFE_RELEASE(ID3D11DepthStencilState, g_d3d11.ds_off);
    SAFE_RELEASE(ID3D11BlendState, g_d3d11.blend_none);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_cover);
    SAFE_RELEASE(ID3D11DepthStencilView, g_d3d11.dsv);
    SAFE_RELEASE(ID3D11Texture2D, g_d3d11.depth_tex);

    g_d3d11.depth_w = g_d3d11.depth_h = 0;
    SAFE_RELEASE(ID3D11ShaderResourceView, g_d3d11.atlas_srv);
    SAFE_RELEASE(ID3D11Texture2D, g_d3d11.atlas);
    SAFE_RELEASE(ID3D11ShaderResourceView, g_d3d11.recs_srv);
    SAFE_RELEASE(ID3D11Buffer, g_d3d11.recs);
    free(g_d3d11.rec_data);
    g_d3d11.rec_data = NULL;
    d3d11_atlas_reset();
    SAFE_RELEASE(ID3D11SamplerState, g_d3d11.linear);
    SAFE_RELEASE(ID3D11SamplerState, g_d3d11.point);
    SAFE_RELEASE(ID3D11Buffer, g_d3d11.cb);
    SAFE_RELEASE(ID3D11Buffer, g_d3d11.cb_k);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_light);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_ambient);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_world);
    SAFE_RELEASE(ID3D11PixelShader, g_d3d11.ps_copy);
    SAFE_RELEASE(ID3D11VertexShader, g_d3d11.vs);

    if (g_d3d11.ctx)
    {
        ID3D11DeviceContext_Flush(g_d3d11.ctx);
        SAFE_RELEASE(ID3D11DeviceContext, g_d3d11.ctx);
    }

    SAFE_RELEASE(ID3D11Device, g_d3d11.device);

    free(g_d3d11.frame_cpu);
    g_d3d11.frame_cpu = NULL;
    g_d3d11.bb_w = g_d3d11.bb_h = 0;
    g_d3d11.hwnd = NULL;

    return TRUE;
}

/* draws a textured quad; x/y in backbuffer pixels */
static void d3d11_quad(
    ID3D11ShaderResourceView* srv, ID3D11PixelShader* ps, ID3D11SamplerState* sampler,
    float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, const float* p0, const float* p1)
{
    D3D11_MAPPED_SUBRESOURCE m;

    if (FAILED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;

    D3D11CONSTANTS* c = m.pData;
    c->dst[0] = x0 / g_d3d11.bb_w * 2.0f - 1.0f;
    c->dst[1] = 1.0f - y0 / g_d3d11.bb_h * 2.0f;
    c->dst[2] = x1 / g_d3d11.bb_w * 2.0f - 1.0f;
    c->dst[3] = 1.0f - y1 / g_d3d11.bb_h * 2.0f;
    c->uv[0] = u0;
    c->uv[1] = v0;
    c->uv[2] = u1;
    c->uv[3] = v1;
    memcpy(c->p0, p0 ? p0 : (float[4]) { 0 }, sizeof(c->p0));
    memcpy(c->p1, p1 ? p1 : (float[4]) { 0 }, sizeof(c->p1));
    memcpy(c->p2, g_d3d11.qp2, sizeof(c->p2));
    memcpy(c->p3, g_d3d11.qp3, sizeof(c->p3));
    memset(g_d3d11.qp2, 0, sizeof(g_d3d11.qp2));
    memset(g_d3d11.qp3, 0, sizeof(g_d3d11.qp3));

    ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb, 0);

    ID3D11DeviceContext_PSSetShader(g_d3d11.ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 0, 1, &srv);
    ID3D11DeviceContext_PSSetSamplers(g_d3d11.ctx, 0, 1, &sampler);
    ID3D11DeviceContext_Draw(g_d3d11.ctx, 4, 0);
}

static void d3d11_upload(D3D11TEX* t, const void* pixels, int pitch)
{
    ID3D11DeviceContext_UpdateSubresource(g_d3d11.ctx, (ID3D11Resource*)t->tex, 0, NULL, pixels, pitch, 0);
}

/* the frame to upload: the primary's pixels and GPU light input, taken under g_ddraw.cs */
typedef struct
{
    BYTE* bits;
    int pitch;
    int bpp;
    DWORD* gl;
    BOOL gl_valid;
    int width;
    POQHD_ART_LIST* hd;             /* redrawn pictures on it */
} FRAMESRC;

/*
 * The redrawn pictures on the frame: which of them the frame still shows (a
 * sample of their pixels compared with the frame's), and whether a full screen
 * background is shown enough to draw its sides too.
 */
static void d3d11_hdart_frame(const FRAMESRC* f)
{
    g_d3d11.hd_list.n = 0;

    /* the menus only: in a game the UI windows are drawn as their own layers (poqhd_ui.c) */
    if (!f->hd || !f->hd->n || f->bpp != 32 || !g_d3d11.ps_hdart || g_ddraw.width > 800)
        return;

    g_d3d11.hd_list = *f->hd;

    for (int i = 0; i < g_d3d11.hd_list.n; i++)
    {
        POQHD_ART_REC* r = &g_d3d11.hd_list.r[i];
        POQHD_ART* a = poqhd_rec_art(r);
        int tested = 0, same = 0;

        g_d3d11.hd_draw[i] = 0;

        if (!a || a->state != POQHD_ART_DECODED || r->flip)
            continue;

        for (int sy = 0; sy < 12; sy++)
        {
            for (int sx = 0; sx < 12; sx++)
            {
                int x = r->x0 + (r->x1 - r->x0) * (2 * sx + 1) / 24;
                int y = r->y0 + (r->y1 - r->y0) * (2 * sy + 1) / 24;
                int ox = x - r->dx, oy = y - r->dy;

                if (x < 0 || y < 0 || x >= (int)g_ddraw.width || y >= (int)g_ddraw.height || ox < 0 || oy < 0 || ox >= a->w || oy >= a->h)
                    continue;

                WORD o = a->orig[oy * a->w + ox];

                if (o == 0xF81F)
                    continue;

                DWORD d = *(DWORD*)(f->bits + y * f->pitch + x * 4);
                WORD c = (WORD)((((d >> 19) & 31) << 11) | (((d >> 10) & 63) << 5) | ((d >> 3) & 31));

                tested++;
                same += c == o;
            }
        }

        if (tested && same * 8 >= tested)
        {
            BOOL full = a->wide && r->dx == 0 && r->dy == 0 && a->w == (int)g_ddraw.width && a->h == (int)g_ddraw.height;
            g_d3d11.hd_draw[i] = full && same * 10 >= tested * 7 ? 2 : 1;
        }
    }
}
/* ---- GPU drawing (poqhd_hdart.c): the frame drawn from its records where they reproduce it ---- */

#define GPU_SQUARE 16

#ifdef POQHD_DEV
/* ---- the check (development build): the frame redone from the records as the game draws it ---- */

static WORD gpu_half(WORD a, WORD b)
{
    return (WORD)(((((a >> 11) + (b >> 11)) >> 1) << 11) |
        (((((a >> 5) & 63) + ((b >> 5) & 63)) >> 1) << 5) |
        (((a & 31) + (b & 31)) >> 1));
}


/* a over b with alpha k / 256, per channel */
static WORD gpu_alpha(WORD a, WORD b, int k)
{
    int m = 256 - k;
    return (WORD)((((((a >> 11) * k + (b >> 11) * m) >> 8)) << 11) |
        (((((a >> 5) & 63) * k + ((b >> 5) & 63) * m) >> 8) << 5) |
        (((a & 31) * k + (b & 31) * m) >> 8));
}

/* the same within about a 565 step (pixels blended with a picture's own alpha) */
static BOOL gpu_near(WORD a, WORD b)
{
    return abs((a >> 11) - (b >> 11)) <= 2 && abs(((a >> 5) & 63) - ((b >> 5) & 63)) <= 4 && abs((a & 31) - (b & 31)) <= 2;
}

static WORD gpu_level(WORD a, WORD b, int l)
{
    int m = 16 - l;
    return (WORD)((((((a >> 11) * l + (b >> 11) * m) >> 4)) << 11) |
        (((((a >> 5) & 63) * l + ((b >> 5) & 63) * m) >> 4) << 5) |
        (((a & 31) * l + (b & 31) * m) >> 4));
}

/* the check's work, split into bands of rows */
typedef struct
{
    const FRAMESRC* f;
    const POQHD_ART_LIST* l;
    BOOL lit_ok;
    int W, H, tw;
    const POQHD_LIGHTMAP* grid;   /* the light grid of the records that carry their light, or NULL */
    LONG count[4];          /* squares the same, not drawn, not redone, different */
    LONG differ_mode[8];
    LONG sample;            /* the first different pixel */
} GPUJOB;

/* a scene pixel (unlit, 4) lit as the scene pass lights it */
static inline void gpu_scene_lit(WORD* px, BYTE* st, int p, int x, int y, const POQHD_LIGHTMAP* grid)
{
    px[p] = poqhd_light_pixel(px[p], poqhd_light_grid_level(grid, x, y), x, y);
    st[p] = 1 | (st[p] & 16);
}

static void gpu_redo_rows(void* ctx, int b, int e)
{
    GPUJOB* j = ctx;
    const POQHD_ART_LIST* l = j->l;
    int W = j->W;
    BOOL lit_ok = j->lit_ok;
    const POQHD_LIGHTMAP* grid = j->grid;
    WORD* px = g_d3d11.gpu_px;
    BYTE* st = g_d3d11.gpu_st;
    short* owner = g_d3d11.gpu_owner;

    memset(st + b * W, 0, (size_t)(e - b) * W);

    for (int i = 0; i < l->n; i++)
    {
        const POQHD_ART_REC* r = &l->r[i];
        POQHD_ART* a = poqhd_rec_art(r);
        int x0 = max(r->x0, 0), y0 = max(r->y0, b), x1 = min(r->x1, W), y1 = min(r->y1, e);

        if (y1 <= y0 || x1 <= x0)
            continue;

        int base = r->mode & ~POQHD_REC_LIT;
        BOOL lit = (r->mode & POQHD_REC_LIT) != 0;
        BOOL pic = base == POQHD_REC_KEYED || base == POQHD_REC_OPAQUE || base == POQHD_REC_HALF || base == POQHD_REC_LEVEL ||
            base == POQHD_REC_ALPHA;
        BOOL blended = base == POQHD_REC_HALF || base == POQHD_REC_LEVEL || base == POQHD_REC_ALPHA;

        /* a line of text: the bitmaps the game painted it with (where not known, or blended: not redone) */
        if (base == POQHD_REC_TEXT)
        {
            const POQHD_TEXT_HEAD* th = &l->text[r->art].h;

            for (int k = 0; k < 2 * th->n; k++)
            {
                int art, dx, dy;

                if (!poqhd_text_paint(l, r, k, &art, &dx, &dy))
                    continue;

                POQHD_ART* pa = poqhd_art(art);
                int px0 = max(x0, dx), py0 = max(y0, dy);
                int px1 = min(x1, dx + (pa ? pa->w : th->cell)), py1 = min(y1, dy + (pa ? pa->h : th->cell));

                for (int y = py0; y < py1; y++)
                {
                    for (int x = px0; x < px1; x++)
                    {
                        int p = y * W + x;

                        if (pa && th->alpha == 16)
                        {
                            WORD v = pa->orig[(y - dy) * pa->w + x - dx];

                            if (v == 0xF81F)
                                continue;

                            px[p] = v;
                            st[p] = 1;
                        }
                        else
                            st[p] = 2;

                        owner[p] = (short)i;
                    }
                }
            }

            continue;
        }

        /*
         * Its own light: in the scene (4: unlit until the scene is lit, then as
         * the scene pass lights it) or a sprite (lit as drawn, 1). Otherwise lit
         * (3): compared unlit, with the frame's light records.
         */
        int lk = lit && r->light && (r->light == POQHD_LIGHT_FIXED || grid) ? r->light : 0;
        BYTE mark = !lit ? 1 : lk == POQHD_LIGHT_SCENE ? 4 : lk ? 1 : 3;

        /* drawn in a way not redone, or a picture not known: those pixels can not be compared */
        if ((pic && (!a || r->x0 - r->dx < 0 || r->y0 - r->dy < 0 || r->x1 - r->dx > a->w || r->y1 - r->dy > a->h)) ||
            (!pic && base != POQHD_REC_FILL) || (lit && !lk && !lit_ok) ||
            (lk && lk != POQHD_LIGHT_SCENE && (base == POQHD_REC_LEVEL || base == POQHD_REC_ALPHA)) ||
            (base == POQHD_REC_ALPHA && (!a->alpha || a->alpha == (BYTE*)1)))
        {
            for (int y = y0; y < y1; y++)
            {
                memset(st + y * W + x0, 2, max(x1 - x0, 0));

                for (int x = x0; x < x1; x++)
                    owner[y * W + x] = (short)i;
            }

            continue;
        }

        for (int y = y0; y < y1; y++)
        {
            /* mirrored: the row and the columns from the other edge */
            int oy = (r->flip & POQHD_FLIP_Y) ? a->h - 1 - (y - r->dy) : y - r->dy;
            int fx = (r->flip & POQHD_FLIP_X) ? 1 : 0;
            const WORD* o = pic ? a->orig + oy * a->w : NULL;
            const BYTE* al = base == POQHD_REC_ALPHA ? a->alpha + oy * a->w : NULL;
            int row = y * W;

            for (int x = x0; x < x1; x++)
            {
                WORD v;
                int ox = fx ? a->w - 1 - (x - r->dx) : x - r->dx;
                int level = lk == POQHD_LIGHT_FIXED ? r->lv : lk == POQHD_LIGHT_ROW ? poqhd_light_grid_level(grid, x, r->lv) :
                    lk == POQHD_LIGHT_GRID ? poqhd_light_grid_level(grid, x, y) : 0;

                if (base == POQHD_REC_FILL)
                {
                    v = r->color;
                }
                else
                {
                    v = o[ox];

                    if (v == 0xF81F && base != POQHD_REC_OPAQUE)
                        continue;

                    if (al && al[ox] == 0)
                        continue;

                    /* a lit sprite 50% over what is below: as the game blends it, over the lit scene */
                    if (blended && lk && lk != POQHD_LIGHT_SCENE)
                    {
                        if ((st[row + x] & 15) == 4)
                            gpu_scene_lit(px, st, row + x, x, y, grid);

                        if ((st[row + x] & 15) != 1)
                        {
                            st[row + x] = 2;
                            owner[row + x] = (short)i;
                            continue;
                        }

                        px[row + x] = poqhd_light_blend(v, px[row + x], level, x, y);
                        st[row + x] = 1 | (st[row + x] & 16);
                        owner[row + x] = (short)i;
                        continue;
                    }

                    if (blended)
                    {
                        /* over what is below, which has to be known (and lit alike); the scene below lit first */
                        if (mark == 1 && (st[row + x] & 15) == 4 && grid)
                            gpu_scene_lit(px, st, row + x, x, y, grid);

                        if ((st[row + x] & 15) != mark)
                        {
                            st[row + x] = 2;
                            owner[row + x] = (short)i;
                            continue;
                        }

                        BYTE approx = (st[row + x] & 16) | (al ? 16 : 0);

                        v = base == POQHD_REC_HALF ? gpu_half(v, px[row + x]) :
                            base == POQHD_REC_LEVEL ? gpu_level(v, px[row + x], r->param) : gpu_alpha(v, px[row + x], al[ox]);
                        px[row + x] = v;
                        st[row + x] = mark | approx;
                        owner[row + x] = (short)i;
                        continue;
                    }
                }

                if (lk && lk != POQHD_LIGHT_SCENE)
                    v = poqhd_light_pixel(v, level, x, y);

                px[row + x] = v;
                st[row + x] = mark;
                owner[row + x] = (short)i;
            }
        }

    }

    /* the scene's pixels nothing was drawn over: lit as the scene pass lights them */
    if (grid)
    {
        for (int y = b; y < e; y++)
            for (int x = 0; x < W; x++)
                if ((st[y * W + x] & 15) == 4)
                    gpu_scene_lit(px, st, y * W + x, x, y, grid);
    }
}

#ifdef POQHD_DEV
/*
 * A frame where the records were found to differ: around the first
 * difference, the frame as the game drew it and as the records redo it,
 * side by side (poqhd_diff_<n>.bmp in the game folder, the first few)
 */
static void gpu_dump_difference(const FRAMESRC* f, const WORD* px, const BYTE* st, int W, int H, int sx, int sy)
{
    static int dumped;
    enum { DW = 160, DH = 100 };

    if (dumped >= 4)
        return;

    int x0 = min(max(sx - DW / 2, 0), max(W - DW, 0)), y0 = min(max(sy - DH / 2, 0), max(H - DH, 0));
    int w = min(DW, W), h = min(DH, H), ow = w * 2 + 4, stride = (ow * 3 + 3) & ~3;
    BYTE* img = calloc((size_t)stride, h);
    char path[MAX_PATH];

    if (!img)
        return;

    for (int y = 0; y < h; y++)
    {
        BYTE* o = img + (size_t)(h - 1 - y) * stride;    /* bottom-up */

        for (int x = 0; x < w; x++)
        {
            DWORD d = *(const DWORD*)(f->bits + (y0 + y) * f->pitch + (x0 + x) * 4);
            int p = (y0 + y) * W + x0 + x;
            WORD v = px[p];
            BOOL known = (st[p] & 15) == 1;

            o[x * 3] = (BYTE)d;
            o[x * 3 + 1] = (BYTE)(d >> 8);
            o[x * 3 + 2] = (BYTE)(d >> 16);

            BYTE* q = o + (w + 4 + x) * 3;

            q[0] = known ? (BYTE)((v & 31) << 3) : 255;
            q[1] = known ? (BYTE)(((v >> 5) & 63) << 2) : 0;
            q[2] = known ? (BYTE)((v >> 11) << 3) : 255;
        }
    }

    _snprintf(path, sizeof(path) - 1, "%spoqhd_diff_%d.bmp", g_config.game_path, dumped++);
    path[sizeof(path) - 1] = 0;

    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);

    if (file != INVALID_HANDLE_VALUE)
    {
        BITMAPFILEHEADER fh = { 0x4D42, sizeof(fh) + sizeof(BITMAPINFOHEADER) + (DWORD)stride * h, 0, 0, sizeof(fh) + sizeof(BITMAPINFOHEADER) };
        BITMAPINFOHEADER ih = { sizeof(ih), ow, h, 1, 24, BI_RGB };
        DWORD n;

        WriteFile(file, &fh, sizeof(fh), &n, NULL);
        WriteFile(file, &ih, sizeof(ih), &n, NULL);
        WriteFile(file, img, (DWORD)stride * h, &n, NULL);
        CloseHandle(file);
        poqhd_log("gpu: difference %d saved (%d,%d-%d,%d: the frame | the records redone, magenta where not redone)\n", dumped - 1, x0, y0, x0 + w, y0 + h);
    }

    free(img);
}
#endif

static void gpu_compare_rows(void* ctx, int b, int e)
{
    GPUJOB* j = ctx;
    const FRAMESRC* f = j->f;
    const POQHD_ART_LIST* l = j->l;
    int W = j->W, H = j->H, tw = j->tw;
    WORD* px = g_d3d11.gpu_px;
    BYTE* st = g_d3d11.gpu_st;
    short* owner = g_d3d11.gpu_owner;

    for (int ty = (b + GPU_SQUARE - 1) / GPU_SQUARE; ty < (e + GPU_SQUARE - 1) / GPU_SQUARE; ty++)
    {
        for (int tx = 0; tx < tw; tx++)
        {
            int why = 0;    /* 0 the same, 1 not drawn, 2 not redone, 3 differs */

            for (int y = ty * GPU_SQUARE; y < min((ty + 1) * GPU_SQUARE, H) && why < 3; y++)
            {
                const DWORD* frame = (const DWORD*)(f->bits + y * f->pitch);

                for (int x = tx * GPU_SQUARE; x < min((tx + 1) * GPU_SQUARE, W); x++)
                {
                    int p = y * W + x;

                    if ((st[p] & 15) == 0 || (st[p] & 15) == 2)
                    {
                        why = max(why, (st[p] & 15) == 0 ? 1 : 2);
                        continue;
                    }

                    WORD c;

                    if ((st[p] & 15) == 3)
                    {
                        /* lit: the unlit colour the light pass left there (none: overdrawn since) */
                        DWORD e = f->gl[y * f->width + x];
                        c = (e >> 16) == 0xFFFF ? (WORD)~px[p] : (WORD)e;
                    }
                    else
                    {
                        DWORD d = frame[x];
                        c = (WORD)((((d >> 19) & 31) << 11) | (((d >> 10) & 63) << 5) | ((d >> 3) & 31));
                    }

                    if (c != px[p] && !((st[p] & 16) && gpu_near(c, px[p])))
                    {
                        why = 3;
                        InterlockedIncrement(&j->differ_mode[(st[p] & 15) == 3 ? 7 : l->r[owner[p]].mode & 7]);

                        LONG mine = y * W + x, was;

                        while ((was = j->sample) < 0 || mine < was)
                        {
                            if (InterlockedCompareExchange(&j->sample, mine, was) == was)
                                break;
                        }

                        break;
                    }
                }
            }

            g_d3d11.gpu_check[ty * tw + tx] = why == 0 ? 255 : 0;
            InterlockedIncrement(&j->count[why]);

        }
    }
}
#endif

static const BYTE* d3d11_art_occ(int art, POQHD_ART* a, BOOL with_alpha);
static BOOL d3d11_art_solid(const BYTE* o, POQHD_ART* a, int dx, int dy, int x0, int y0, int x1, int y1);

/*
 * The squares drawn from the records (255): all, but where a record shows
 * that the GPU can not draw as the game did (a way of drawing not known, a
 * picture not known or not all of it, a light not known); there the game's
 * frame is shown. A list that lost records draws none. And per square the
 * last record covering all of it (gpu_min): what is before it is not drawn
 * there, and does not count. Returns how many squares are drawn.
 */
/*
 * What records are drawn into: the frame, or a UI window (its buffer's
 * records, drawn scaled to where the window is shown). Its size, its squares
 * (tile: 255 drawn from the records; low: the first record not covered) and
 * their mask texture, and view pixels -> back buffer pixels.
 */
typedef struct
{
    const POQHD_ART_LIST* l;
    int W, H, tw, th;
    BYTE* tile;
    short* low;
    ID3D11ShaderResourceView* mask;
    float kx, ky, vx, vy;
    BOOL layer;                 /* a UI window: its key colour is see-through */
} RECVIEW;

static RECVIEW g_view;

static void d3d11_view_frame()
{
    memset(&g_view, 0, sizeof(g_view));
    g_view.l = &g_d3d11.hd_list;
    g_view.W = g_ddraw.width;
    g_view.H = g_ddraw.height;
    g_view.tw = (g_view.W + GPU_SQUARE - 1) / GPU_SQUARE;
    g_view.th = (g_view.H + GPU_SQUARE - 1) / GPU_SQUARE;
    g_view.tile = g_d3d11.gpu_tile;
    g_view.low = g_d3d11.gpu_min;
    g_view.mask = g_d3d11.gpu_mask.srv;
    g_view.kx = (float)g_ddraw.render.viewport.width / g_ddraw.width;
    g_view.ky = (float)g_ddraw.render.viewport.height / g_ddraw.height;
    g_view.vx = (float)g_ddraw.render.viewport.x;
    g_view.vy = (float)g_ddraw.render.viewport.y;
}

static int d3d11_gpu_classify()
{
    const POQHD_ART_LIST* l = g_view.l;
    int tw = g_view.tw, th = g_view.th;
    BYTE* t = g_view.tile;
    short* low = g_view.low;
    BOOL grid = poqhd_light_grid(l->grid) != NULL;
    int W = g_view.W, H = g_view.H;

    memset(t, l->overflow ? 0 : 255, (size_t)tw * th);

    for (int s = 0; s < tw * th; s++)
        low[s] = -1;

    for (int i = l->n - 1; i >= 0 && !l->overflow; i--)
    {
        const POQHD_ART_REC* r = &l->r[i];
        int base = r->mode & ~POQHD_REC_LIT;
        int x0 = max((int)r->x0, 0), y0 = max((int)r->y0, 0), x1 = min((int)r->x1, W), y1 = min((int)r->y1, H);

        if (x1 <= x0 || y1 <= y0)
            continue;

        POQHD_ART* a = poqhd_rec_art(r);
        BOOL pic = base == POQHD_REC_KEYED || base == POQHD_REC_OPAQUE || base == POQHD_REC_HALF || base == POQHD_REC_LEVEL ||
            base == POQHD_REC_ALPHA;
        BOOL can = base == POQHD_REC_FILL || base == POQHD_REC_TEXT ||
            (pic && a && r->x0 - r->dx >= 0 && r->y0 - r->dy >= 0 && r->x1 - r->dx <= a->w && r->y1 - r->dy <= a->h &&
            (base != POQHD_REC_ALPHA || (a->alpha && a->alpha != (BYTE*)1)));

        /* lit: by its own light (a sprite's light blended in levels or by alpha is not drawn) */
        if (can && (r->mode & POQHD_REC_LIT))
            can = r->light && (r->light == POQHD_LIGHT_FIXED || grid) &&
                !(r->light != POQHD_LIGHT_SCENE && (base == POQHD_REC_LEVEL || base == POQHD_REC_ALPHA));

        /* what covers whole squares: fills, opaque paints, keyed pictures where they are solid */
        int covers = can && (base == POQHD_REC_FILL || base == POQHD_REC_OPAQUE || (base == POQHD_REC_KEYED && !r->flip)) ? base : -1;
        const BYTE* occ = covers == POQHD_REC_KEYED ? d3d11_art_occ(r->art, a, FALSE) : NULL;

        if (covers == POQHD_REC_KEYED && !occ)
            covers = -1;

        for (int sy = y0 / GPU_SQUARE; sy <= (y1 - 1) / GPU_SQUARE; sy++)
        {
            for (int sx = x0 / GPU_SQUARE; sx <= (x1 - 1) / GPU_SQUARE; sx++)
            {
                int s = sy * tw + sx;

                if (low[s] >= 0)
                    continue;    /* covered there by one after it */

                if (!can)
                    t[s] = 0;

                int qx0 = sx * GPU_SQUARE, qy0 = sy * GPU_SQUARE;
                int qx1 = min(qx0 + GPU_SQUARE, W), qy1 = min(qy0 + GPU_SQUARE, H);

                if (covers >= 0 && x0 <= qx0 && y0 <= qy0 && x1 >= qx1 && y1 >= qy1 &&
                    (covers != POQHD_REC_KEYED || d3d11_art_solid(occ, a, r->dx, r->dy, qx0, qy0, qx1, qy1)))
                    low[s] = (short)i;
            }
        }
    }

    int n = 0;

    for (int s = 0; s < tw * th; s++)
    {
        n += t[s] == 255;
        low[s] = max(low[s], 0);
    }

    return n;
}
/*
 * The squares drawn from the records into the square mask; the development
 * build also redoes the frame from the records and compares it with the
 * game's frame (f).
 */
static void d3d11_gpu_frame(const FRAMESRC* f)
{
    int W = g_ddraw.width, H = g_ddraw.height;
    int tw = (W + GPU_SQUARE - 1) / GPU_SQUARE, th = (H + GPU_SQUARE - 1) / GPU_SQUARE;

    g_d3d11.gpu_on = FALSE;

    if (!poqhd_gpu_draw() || !f->hd || f->bpp != 32 || !g_d3d11.ps_rec)
        return;

    if (g_d3d11.gpu_w != W || g_d3d11.gpu_h != H)
    {
        free(g_d3d11.gpu_tile);
        free(g_d3d11.gpu_min);
        g_d3d11.gpu_tile = malloc((size_t)tw * th);
        g_d3d11.gpu_min = malloc((size_t)tw * th * sizeof(short));
#ifdef POQHD_DEV
        free(g_d3d11.gpu_px);
        free(g_d3d11.gpu_st);
        free(g_d3d11.gpu_owner);
        free(g_d3d11.gpu_check);
        g_d3d11.gpu_check = malloc((size_t)tw * th);
        g_d3d11.gpu_px = malloc((size_t)W * H * 2);
        g_d3d11.gpu_st = malloc((size_t)W * H);
        g_d3d11.gpu_owner = malloc((size_t)W * H * 2);
#endif
        g_d3d11.gpu_w = W;
        g_d3d11.gpu_h = H;
    }

    if (!g_d3d11.gpu_tile || !g_d3d11.gpu_min ||
#ifdef POQHD_DEV
        !g_d3d11.gpu_px || !g_d3d11.gpu_st || !g_d3d11.gpu_owner || !g_d3d11.gpu_check ||
#endif
        !d3d11_tex_alloc(&g_d3d11.gpu_mask, tw, th, DXGI_FORMAT_R8_UNORM, TRUE))
    {
        g_d3d11.gpu_w = 0;
        return;
    }

    /* the menus' redrawn pictures took the list already when they could */
    if (g_d3d11.hd_list.n == 0 && f->hd->n)
    {
        g_d3d11.hd_list = *f->hd;
        memset(g_d3d11.hd_draw, 0, sizeof(g_d3d11.hd_draw));
    }

    const POQHD_ART_LIST* l = &g_d3d11.hd_list;

    d3d11_view_frame();

    int drawn = d3d11_gpu_classify();
    D3D11_MAPPED_SUBRESOURCE m;

    if (SUCCEEDED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.gpu_mask.tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        for (int y = 0; y < th; y++)
            memcpy((BYTE*)m.pData + y * m.RowPitch, g_d3d11.gpu_tile + y * tw, tw);

        ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.gpu_mask.tex, 0);
        g_d3d11.gpu_on = drawn > 0;
        g_d3d11.gpu_all = drawn == tw * th;
    }

#ifdef POQHD_DEV
    /*
     * The check: the frame redone from the records at the game's resolution
     * (with the game's integer light) and compared with the game's frame square
     * by square. Squares drawn from the records that come out unlike the
     * game's frame are records missing or wrong.
     */
    WORD* px = g_d3d11.gpu_px;
    short* owner = g_d3d11.gpu_owner;
    BOOL lit_ok = f->gl && f->gl_valid && g_poqhd.light_smooth == 2;
    GPUJOB j = { f, l, lit_ok, W, H, tw, poqhd_light_grid(l->grid), { 0 }, { 0 }, -1 };

    core_parallel_for(H, gpu_redo_rows, &j);
    core_parallel_for(H, gpu_compare_rows, &j);

    int ok = j.count[0], undrawn = j.count[1], other = j.count[2], differ = j.count[3];
    LONG* differ_mode = j.differ_mode;
    int sample_x = j.sample < 0 ? -1 : j.sample % W, sample_y = j.sample < 0 ? -1 : j.sample / W;
    int wrong = 0;

    for (int s = 0; s < tw * th; s++)
        wrong += g_d3d11.gpu_tile[s] == 255 && g_d3d11.gpu_check[s] != 255;

    static DWORD last_log;
    static int last_ok = -1;

    if (GetTickCount() - last_log > 5000 && ok != last_ok)
    {
        last_log = GetTickCount();
        last_ok = ok;

        poqhd_log("gpu: %d of %d squares drawn from the records, %d of them unlike the game's frame\n", drawn, tw * th, wrong);
#ifdef POQHD_DEV
        /* lit records: with their own light (kind: scene, sprite, row, fixed), and without */
        int own[5] = { 0 };

        for (int i = 0; i < l->n; i++)
            if (l->r[i].mode & POQHD_REC_LIT)
                own[l->r[i].light <= 4 ? l->r[i].light : 0]++;

        poqhd_log("gpu: lit records %d scene, %d sprite, %d row, %d fixed, %d without their light; grid %s\n",
            own[1], own[2], own[3], own[4], own[0], j.grid ? "kept" : "none");
#endif

        poqhd_log("gpu: %d records%s, %d of %d squares drawn (%d%%); not drawn %d, not redone %d, different %d "
            "(keyed %d opaque %d half %d level %d fill %d lit %d)%s\n",
            l->n, l->overflow ? " (some lost)" : "", ok, tw * th, ok * 100 / (tw * th), undrawn, other, differ,
            differ_mode[0], differ_mode[1], differ_mode[2], differ_mode[4], differ_mode[5], differ_mode[7],
            lit_ok ? "" : ", no light records");

        /* the records not redone, the largest first few */
        char other_list[512];
        int len = 0, shown = 0;

        other_list[0] = 0;

        for (int i = 0; i < l->n && shown < 8; i++)
        {
            const POQHD_ART_REC* r = &l->r[i];
            int base = r->mode & ~POQHD_REC_LIT;

            if ((base == POQHD_REC_OTHER || ((r->mode & POQHD_REC_LIT) && !lit_ok)) && (r->x1 - r->x0) * (r->y1 - r->y0) >= 1024)
            {
                len += _snprintf(other_list + len, sizeof(other_list) - len, " #%d mode %02X %d,%d-%d,%d;",
                    i, r->mode, r->x0, r->y0, r->x1, r->y1);
                shown++;
            }
        }

        if (shown)
            poqhd_log("gpu: not redone:%s\n", other_list);

        if (sample_x >= 0)
        {
            const POQHD_ART_REC* r = &l->r[owner[sample_y * W + sample_x]];
            POQHD_ART* a = poqhd_rec_art(r);
            DWORD d = *(const DWORD*)(f->bits + sample_y * f->pitch + sample_x * 4);

#ifdef POQHD_DEV
            gpu_dump_difference(f, px, g_d3d11.gpu_st, W, H, sample_x, sample_y);
#endif
            poqhd_log("gpu: first difference at %d,%d: frame %06X, redone %04X by record %d (picture %08X mode %d at %d,%d)\n",
                sample_x, sample_y, (unsigned)(d & 0xFFFFFF), px[sample_y * W + sample_x], (int)owner[sample_y * W + sample_x],
                a ? (unsigned)a->hash : 0, r->mode, r->dx, r->dy);

#ifdef POQHD_DEV
            /* everything drawn there, in order */
            char what[1024];
            int wl = 0;
            what[0] = 0;

            for (int i = 0; i < l->n && wl < (int)sizeof(what) - 64; i++)
            {
                const POQHD_ART_REC* q = &l->r[i];

                if (sample_x < q->x0 || sample_x >= q->x1 || sample_y < q->y0 || sample_y >= q->y1)
                    continue;

                POQHD_ART* qa = poqhd_art(q->art);
                int ox = sample_x - q->dx, oy = sample_y - q->dy;
                int v = (q->mode & ~POQHD_REC_LIT) == POQHD_REC_FILL ? q->color :
                    qa && ox >= 0 && oy >= 0 && ox < qa->w && oy < qa->h ? qa->orig[oy * qa->w + ox] : -1;
                int n = qa && qa->alpha && qa->alpha != (BYTE*)1 && v >= 0 && (q->mode & ~POQHD_REC_LIT) == POQHD_REC_ALPHA ?
                    qa->alpha[oy * qa->w + ox] : -1;

                wl += _snprintf(what + wl, sizeof(what) - wl, " #%d %02X %04X/%d", i, q->mode, v & 0xFFFF, n);

                wl += _snprintf(what + wl, sizeof(what) - wl, "(%d,%d-%d,%d %dx%d)", q->x0, q->y0, q->x1, q->y1, qa ? qa->w : 0, qa ? qa->h : 0);

                if (n >= 0)
                {
                    for (int dx = -64; dx <= 64; dx += 16)
                    {
                        int xx = ox + dx;
                        wl += _snprintf(what + wl, sizeof(what) - wl, "%s%d:%04X/%d", dx == -64 ? " [" : " ", dx,
                            xx >= 0 && xx < qa->w ? qa->orig[oy * qa->w + xx] : 0, xx >= 0 && xx < qa->w ? qa->alpha[oy * qa->w + xx] : -1);
                    }

                    wl += _snprintf(what + wl, sizeof(what) - wl, "]");
                }
            }

            poqhd_log("gpu: there:%s; light record %08X\n", what,
                f->gl ? (unsigned)f->gl[sample_y * f->width + sample_x] : 0);
#endif
        }
    }
#endif
}

/*
 * The original picture as RGBA (straight), with its own alpha channel or
 * without: see-through pixels coloured like their neighbours. In the scratch
 * buffer.
 */
static DWORD* d3d11_art_pixels(POQHD_ART* a, BOOL with_alpha)
{
    DWORD* rgba = d3d11_scratch((size_t)a->w * a->h);

    if (!rgba)
        return NULL;

    for (int i = 0; i < a->w * a->h; i++)
    {
        WORD c = a->orig[i];

        if (c == 0xF81F)
        {
            rgba[i] = 0;
        }
        else
        {
            DWORD r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
            DWORD k = with_alpha ? a->alpha[i] : 255;

            r = (r << 3) | (r >> 2);
            g = (g << 2) | (g >> 4);
            b = (b << 3) | (b >> 2);
            rgba[i] = (min(k, 255) << 24) | (b << 16) | (g << 8) | r;
        }
    }

    /* see-through pixels take their neighbours' colour (twice: the cubic filter reaches two pixels) */
    for (int pass = 0; pass < 2; pass++)
    {
        for (int y = 0; y < a->h; y++)
        {
            for (int x = 0; x < a->w; x++)
            {
                DWORD* p = &rgba[y * a->w + x];

                if (*p >> 24)
                    continue;

                int sr = 0, sg = 0, sb = 0, n = 0;

                for (int j = -1; j <= 1; j++)
                {
                    for (int i = -1; i <= 1; i++)
                    {
                        int xx = x + i, yy = y + j;

                        if ((i || j) && xx >= 0 && yy >= 0 && xx < a->w && yy < a->h)
                        {
                            DWORD q = rgba[yy * a->w + xx];

                            /* coloured: seen, or coloured in an earlier pass */
                            if ((q >> 24) || (pass && (q & 0x00FFFFFF)))
                            {
                                sr += q & 255;
                                sg += (q >> 8) & 255;
                                sb += (q >> 16) & 255;
                                n++;
                            }
                        }
                    }
                }

                if (n)
                    *p = ((sb / n) << 16) | ((sg / n) << 8) | (sr / n);
            }
        }
    }

    return rgba;
}

/* the same as a texture of its own */
static D3D11TEX* d3d11_art_rgba(int art, POQHD_ART* a, BOOL with_alpha)
{
    D3D11TEX* t = with_alpha ? &g_d3d11.art_rgba_a[art] : &g_d3d11.art_rgba[art];

    if (with_alpha && (!a->alpha || a->alpha == (BYTE*)1))
        return NULL;

    if (t->tex)
        return t;

    DWORD* rgba = d3d11_art_pixels(a, with_alpha);

    if (!rgba || !d3d11_tex_alloc(t, a->w, a->h, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE))
        return NULL;

    d3d11_upload(t, rgba, a->w * 4);
    return t;
}

/* room for a w x h picture (with its padding) in the atlas; FALSE when it is full */
static BOOL d3d11_atlas_room(int w, int h, int* page, int* x, int* y)
{
    int pw = w + 2 * ATLAS_PAD, ph = h + 2 * ATLAS_PAD;

    if (pw > ATLAS_SIZE || ph > ATLAS_SIZE)
        return FALSE;

    for (int p = 0; p < ATLAS_PAGES; p++)
    {
        /* a shelf about as high with room left */
        for (int s = 0; s < g_atlas.shelves[p]; s++)
        {
            ATLAS_SHELF* sh = &g_atlas.shelf[p][s];

            if (sh->h >= ph && sh->h <= ph + ph / 2 + 8 && sh->x + pw <= ATLAS_SIZE)
            {
                *page = p;
                *x = sh->x;
                *y = sh->y;
                sh->x += pw;
                return TRUE;
            }
        }

        /* a new shelf */
        if (g_atlas.shelves[p] < ATLAS_SHELVES && g_atlas.bottom[p] + ph <= ATLAS_SIZE)
        {
            ATLAS_SHELF* sh = &g_atlas.shelf[p][g_atlas.shelves[p]++];

            sh->y = g_atlas.bottom[p];
            sh->h = ph;
            sh->x = pw;
            g_atlas.bottom[p] += ph;
            *page = p;
            *x = 0;
            *y = sh->y;
            return TRUE;
        }
    }

    return FALSE;
}

/* the picture's place in the atlas, put in now if it is not; FALSE when it can not be */
static BOOL d3d11_atlas_get(int art, POQHD_ART* a, BOOL with_alpha, ATLAS_LOC* out)
{
    ATLAS_LOC* l = &g_atlas.loc[art];
    LONG version = a->version;

    if (l->gen == g_atlas.gen && l->version == version)
    {
        *out = *l;
        return TRUE;
    }

    if (with_alpha && (!a->alpha || a->alpha == (BYTE*)1))
        return FALSE;

    int page, x, y;

    if (!d3d11_atlas_room(a->w, a->h, &page, &x, &y))
        return FALSE;

    const DWORD* rgba = d3d11_art_pixels(a, with_alpha);
    int pw = a->w + 2 * ATLAS_PAD, ph = a->h + 2 * ATLAS_PAD;
    DWORD* padded = rgba ? malloc((size_t)pw * ph * 4) : NULL;

    if (!padded)
        return FALSE;

    /* the edge pixels repeated around it: the filter reads two pixels past the edge */
    for (int j = 0; j < ph; j++)
    {
        int sy = min(max(j - ATLAS_PAD, 0), a->h - 1);

        for (int i = 0; i < pw; i++)
            padded[j * pw + i] = rgba[sy * a->w + min(max(i - ATLAS_PAD, 0), a->w - 1)];
    }

    D3D11_BOX box = { (UINT)x, (UINT)y, 0, (UINT)(x + pw), (UINT)(y + ph), 1 };
    ID3D11DeviceContext_UpdateSubresource(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.atlas, (UINT)page, &box, padded, pw * 4, 0);
    free(padded);

    l->gen = g_atlas.gen;
    l->version = version;
    l->page = (short)page;
    l->x = (short)(x + ATLAS_PAD);
    l->y = (short)(y + ATLAS_PAD);
    *out = *l;
    return TRUE;
}

/*
 * Which 8x8 blocks of a picture have anything to show (1; with its own alpha:
 * alpha above 0), and which are solid, nothing seen through them (2).
 */
static const BYTE* d3d11_art_occ(int art, POQHD_ART* a, BOOL with_alpha)
{
    static LONG occ_version[POQHD_MAX_ART];
    LONG version = a->version;

    if (g_d3d11.occ[art] && occ_version[art] == version)
        return g_d3d11.occ[art];

    free(g_d3d11.occ[art]);
    g_d3d11.occ[art] = NULL;
    occ_version[art] = version;

    int bw = (a->w + 7) / 8, bh = (a->h + 7) / 8;
    BYTE* o = calloc((size_t)bw * bh, 1);
    BYTE* n = calloc((size_t)bw * bh, 1);    /* pixels shown, per block */

    if (!o || !n)
    {
        free(o);
        free(n);
        return NULL;
    }

    for (int y = 0; y < a->h; y++)
    {
        for (int x = 0; x < a->w; x++)
        {
            int i = y * a->w + x;

            if (a->orig[i] != 0xF81F && (!with_alpha || a->alpha[i] == 255 || (a->alpha[i] && (n[(y / 8) * bw + x / 8] |= 0x80, 1))))
                n[(y / 8) * bw + x / 8]++;
        }
    }

    for (int by = 0; by < bh; by++)
    {
        for (int bx = 0; bx < bw; bx++)
        {
            int c = n[by * bw + bx], all = (min(a->w - bx * 8, 8)) * (min(a->h - by * 8, 8));

            o[by * bw + bx] = c ? 1 | ((c & 0x7F) == all && !(c & 0x80) ? 2 : 0) : 0;
        }
    }

    free(n);
    g_d3d11.occ[art] = o;
    return o;
}

/* all of the frame rectangle x0..x1, y0..y1 inside the picture (at dx, dy) and solid there */
static BOOL d3d11_art_solid(const BYTE* o, POQHD_ART* a, int dx, int dy, int x0, int y0, int x1, int y1)
{
    if (x0 - dx < 0 || y0 - dy < 0 || x1 - dx > a->w || y1 - dy > a->h)
        return FALSE;

    int bw = (a->w + 7) / 8;

    for (int by = (y0 - dy) / 8; by <= (y1 - dy - 1) / 8; by++)
        for (int bx = (x0 - dx) / 8; bx <= (x1 - dx - 1) / 8; bx++)
            if (!(o[by * bw + bx] & 2))
                return FALSE;

    return TRUE;
}

/* anything of the picture (at dx, dy) to show in the frame rectangle x0..x1, y0..y1 */
static BOOL d3d11_art_shows(const BYTE* o, POQHD_ART* a, int dx, int dy, int x0, int y0, int x1, int y1)
{
    int bw = (a->w + 7) / 8;
    int bx0 = max(x0 - dx, 0) / 8, by0 = max(y0 - dy, 0) / 8;
    int bx1 = (min(x1 - dx, a->w) - 1) / 8, by1 = (min(y1 - dy, a->h) - 1) / 8;

    for (int by = by0; by <= by1; by++)
    {
        for (int bx = bx0; bx <= bx1; bx++)
        {
            if (o[by * bw + bx])
                return TRUE;
        }
    }

    return FALSE;
}

static void d3d11_batch_constants(D3D11CONSTANTS* c);

/*
 * The cover depth: each record drawn without anything showing through
 * (keyed and opaque pictures at full opacity, fills) leaves its number as the
 * depth of its pixels, in order, so the depth left is the last such record,
 * the one everything before it is covered by; the records then drawn with
 * the depth test skip what is covered. Leaving one out only draws more (what
 * is below is drawn and painted over again). FALSE: drawn without.
 */
static BOOL d3d11_depth_cover()
{
    const POQHD_ART_LIST* l = g_view.l;

    if (!g_d3d11.ps_cover || !g_d3d11.ds_write || !g_d3d11.ds_test || !g_d3d11.ds_off || !g_d3d11.blend_none)
        return FALSE;

    if (g_d3d11.depth_w != g_d3d11.bb_w || g_d3d11.depth_h != g_d3d11.bb_h)
    {
        SAFE_RELEASE(ID3D11DepthStencilView, g_d3d11.dsv);
        SAFE_RELEASE(ID3D11Texture2D, g_d3d11.depth_tex);

        D3D11_TEXTURE2D_DESC desc;
        memset(&desc, 0, sizeof(desc));
        desc.Width = g_d3d11.bb_w;
        desc.Height = g_d3d11.bb_h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_D16_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;

        if (FAILED(ID3D11Device_CreateTexture2D(g_d3d11.device, &desc, NULL, &g_d3d11.depth_tex)) ||
            FAILED(ID3D11Device_CreateDepthStencilView(g_d3d11.device, (ID3D11Resource*)g_d3d11.depth_tex, NULL, &g_d3d11.dsv)))
        {
            SAFE_RELEASE(ID3D11Texture2D, g_d3d11.depth_tex);
            g_d3d11.ps_cover = NULL;    /* not again */
            return FALSE;
        }

        g_d3d11.depth_w = g_d3d11.bb_w;
        g_d3d11.depth_h = g_d3d11.bb_h;
    }

    D3D11_MAPPED_SUBRESOURCE m;
    int n = 0;

    ID3D11DeviceContext_ClearDepthStencilView(g_d3d11.ctx, g_d3d11.dsv, D3D11_CLEAR_DEPTH, 0.0f, 0);
    ID3D11DeviceContext_OMSetRenderTargets(g_d3d11.ctx, 1, &g_d3d11.rtv, g_d3d11.dsv);
    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend_none, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(g_d3d11.ctx, g_d3d11.ds_write, 0);    /* in order: the last stays */

    if (FAILED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return FALSE;

    d3d11_batch_constants(m.pData);
    ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb, 0);
    ID3D11DeviceContext_VSSetShader(g_d3d11.ctx, g_d3d11.vs_rec, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_d3d11.ctx, g_d3d11.ps_cover, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 7, 1, &g_d3d11.atlas_srv);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_d3d11.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    int tw = g_view.tw;

    for (int i = 0; i <= l->n; i++)
    {
        if (i < l->n)
        {
            const POQHD_ART_REC* r = &l->r[i];
            int base = r->mode & ~POQHD_REC_LIT;
            int x0 = max(r->x0, 0), y0 = max(r->y0, 0), x1 = min(r->x1, g_view.W), y1 = min(r->y1, g_view.H);
            POQHD_ART* a = poqhd_rec_art(r);
            ATLAS_LOC loc = { 0 };

            if (x1 <= x0 || y1 <= y0 || (base != POQHD_REC_FILL && base != POQHD_REC_KEYED && base != POQHD_REC_OPAQUE) ||
                (base != POQHD_REC_FILL && (!a || !d3d11_atlas_get(r->art, a, FALSE, &loc))))
                continue;

            float rec[16] = { 0 };

            if (a)
            {
                rec[4] = r->dx; rec[5] = r->dy; rec[6] = (float)a->w; rec[7] = (float)a->h;
                rec[8] = loc.x; rec[9] = loc.y; rec[10] = 1; rec[11] = loc.page;
            }

            rec[13] = (base == POQHD_REC_FILL ? 2 : base == POQHD_REC_OPAQUE ? 1 : 0) + (a ? r->flip * 64 : 0);
            rec[14] = (float)i;    /* its depth, as the records drawn after have it */

            /* in the squares drawn from the records where it is not covered, by runs */
            for (int sy = y0 / GPU_SQUARE; sy <= (y1 - 1) / GPU_SQUARE; sy++)
            {
                for (int sx = x0 / GPU_SQUARE; sx <= (x1 - 1) / GPU_SQUARE; sx++)
                {
#define SHOWN(c) (g_view.tile[sy * tw + (c)] == 255 && i >= g_view.low[sy * tw + (c)])
                    if (!SHOWN(sx))
                        continue;

                    int ex = sx;

                    while (ex + 1 <= (x1 - 1) / GPU_SQUARE && SHOWN(ex + 1))
                        ex++;
#undef SHOWN

                    if (n == BATCH_MAX &&
                        SUCCEEDED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.recs, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
                    {
                        memcpy(m.pData, g_d3d11.rec_data, (size_t)n * 64);
                        ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.recs, 0);
                        ID3D11DeviceContext_VSSetShaderResources(g_d3d11.ctx, 8, 1, &g_d3d11.recs_srv);
                        ID3D11DeviceContext_Draw(g_d3d11.ctx, n * 6, 0);
                        n = 0;
                    }

                    if (n == BATCH_MAX)
                        break;

                    float* q = g_d3d11.rec_data + n * 16;

                    memcpy(q, rec, sizeof(rec));
                    q[0] = (float)max(x0, sx * GPU_SQUARE);
                    q[1] = (float)max(y0, sy * GPU_SQUARE);
                    q[2] = (float)min(x1, (ex + 1) * GPU_SQUARE);
                    q[3] = (float)min(y1, (sy + 1) * GPU_SQUARE);
                    n++;
                    sx = ex;
                }
            }

            continue;
        }

        if (n &&
            SUCCEEDED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.recs, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        {
            memcpy(m.pData, g_d3d11.rec_data, (size_t)n * 64);
            ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.recs, 0);
            ID3D11DeviceContext_VSSetShaderResources(g_d3d11.ctx, 8, 1, &g_d3d11.recs_srv);
            ID3D11DeviceContext_Draw(g_d3d11.ctx, n * 6, 0);
            n = 0;
        }
    }

    ID3D11ShaderResourceView* none = NULL;
    ID3D11DeviceContext_VSSetShaderResources(g_d3d11.ctx, 8, 1, &none);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_d3d11.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(g_d3d11.ctx, g_d3d11.vs, NULL, 0);
    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(g_d3d11.ctx, g_d3d11.ds_off, 0);    /* the records drawn alone */
    return TRUE;
}
#ifdef POQHD_DEV
static double g_batch_area;    /* frame pixels drawn by the batch, per frame */
static double g_cover_ms;      /* the cover depth's share of the draw calls */
static int g_atlas_resets;
static int g_batch_parts;
#endif

/*
 * A pack picture's redrawn version in the atlas, put in when it has been
 * read (its pixels are let go then); its outline is the original's (each
 * redrawn texel transparent where its original pixel is), so it covers
 * exactly what the original does: pictures meet as they did, and the depth
 * test of what it covers holds. FALSE while it is not there (it is asked for).
 */
static BOOL d3d11_atlas_get_hd(int art, POQHD_ART* a, ATLAS_LOC* out, float* scale)
{
    ATLAS_LOC* l = &g_atlas.loc_hd[art];

    if (l->gen == g_atlas.gen && a->hd_w)
    {
        *out = *l;
        *scale = (float)a->hd_w / a->w;
        return TRUE;
    }

    if (a->state != POQHD_ART_DECODED)
    {
        if (a->state == POQHD_ART_STREAM)
            poqhd_art_hd_want(art);

        return FALSE;
    }

    int s = a->hd_w / a->w, page, x, y;
    int pw = a->hd_w + 2 * ATLAS_PAD, ph = a->hd_h + 2 * ATLAS_PAD;
    DWORD* padded;

    if (s < 1 || !d3d11_atlas_room(a->hd_w, a->hd_h, &page, &x, &y) || !(padded = malloc((size_t)pw * ph * 4)))
        return FALSE;

    const DWORD* hd = (const DWORD*)a->hd;

    for (int j = 0; j < ph; j++)
    {
        int sy = min(max(j - ATLAS_PAD, 0), a->hd_h - 1);

        for (int i = 0; i < pw; i++)
        {
            int sx = min(max(i - ATLAS_PAD, 0), a->hd_w - 1);
            BOOL seen = a->orig[(sy / s) * a->w + sx / s] != 0xF81F;

            padded[j * pw + i] = (hd[sy * a->hd_w + sx] & 0x00FFFFFF) | (seen ? 0xFF000000 : 0);
        }
    }

    D3D11_BOX box = { (UINT)x, (UINT)y, 0, (UINT)(x + pw), (UINT)(y + ph), 1 };
    ID3D11DeviceContext_UpdateSubresource(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.atlas, (UINT)page, &box, padded, pw * 4, 0);
    free(padded);

    l->gen = g_atlas.gen;
    l->page = (short)page;
    l->x = (short)(x + ATLAS_PAD);
    l->y = (short)(y + ATLAS_PAD);
    *out = *l;
    *scale = (float)s;
    poqhd_art_hd_drop(art);
    return TRUE;
}

static BOOL d3d11_batch_init()
{
    if (g_d3d11.atlas)
        return TRUE;

    if (!g_d3d11.vs_rec || !g_d3d11.ps_batch)
        return FALSE;

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = td.Height = ATLAS_SIZE;
    td.MipLevels = 1;
    td.ArraySize = ATLAS_PAGES;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray.MipLevels = 1;
    sd.Texture2DArray.ArraySize = ATLAS_PAGES;

    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = BATCH_MAX * 4 * 16;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    D3D11_SHADER_RESOURCE_VIEW_DESC bsd;
    memset(&bsd, 0, sizeof(bsd));
    bsd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    bsd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    bsd.Buffer.FirstElement = 0;
    bsd.Buffer.NumElements = BATCH_MAX * 4;

    g_d3d11.rec_data = malloc(bd.ByteWidth);

    if (!g_d3d11.rec_data ||
        FAILED(ID3D11Device_CreateTexture2D(g_d3d11.device, &td, NULL, &g_d3d11.atlas)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_d3d11.device, (ID3D11Resource*)g_d3d11.atlas, &sd, &g_d3d11.atlas_srv)) ||
        FAILED(ID3D11Device_CreateBuffer(g_d3d11.device, &bd, NULL, &g_d3d11.recs)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_d3d11.device, (ID3D11Resource*)g_d3d11.recs, &bsd, &g_d3d11.recs_srv)))
    {
        poqhd_log("d3d11: GPU drawing atlas failed\n");
        SAFE_RELEASE(ID3D11ShaderResourceView, g_d3d11.atlas_srv);
        SAFE_RELEASE(ID3D11Texture2D, g_d3d11.atlas);
        SAFE_RELEASE(ID3D11ShaderResourceView, g_d3d11.recs_srv);
        SAFE_RELEASE(ID3D11Buffer, g_d3d11.recs);
        SAFE_RELEASE(ID3D11VertexShader, g_d3d11.vs_rec);
        free(g_d3d11.rec_data);
        g_d3d11.rec_data = NULL;
        return FALSE;
    }

    d3d11_atlas_reset();
    return TRUE;
}

/*
 * The glyphs of the text drawn (DirectWrite), at the screen's resolution, in
 * one coverage texture: by font, glyph, size (eighths of a pixel) and where
 * in a pixel its pen is (quarters). When it is full, what is gathered is
 * drawn and it starts over.
 */
#define GLYPH_TEX 2048
#define GLYPH_SLOTS 8192
#define GLYPH_PHASES 4

typedef struct
{
    DWORD key;              /* gid | face << 16 | phase << 22 | 1 << 31, 0: free */
    int em8;                /* the size, in eighths of a pixel */
    short x, y, w, h;       /* in the texture; w 0: no ink */
    short left, top;        /* its top left pixel from the pen's pixel on the baseline */
} GLYPHLOC;

static struct
{
    GLYPHLOC e[GLYPH_SLOTS];
    int n, x, y, row_h;
} g_glyphs;

static void d3d11_glyphs_reset()
{
    memset(&g_glyphs, 0, sizeof(g_glyphs));
}

/* NULL: the texture is full */
static const GLYPHLOC* d3d11_glyph_get(int face, int gid, int em8, int phase)
{
    DWORD key = (DWORD)gid | (DWORD)face << 16 | (DWORD)phase << 22 | 0x80000000u;
    DWORD h = ((key ^ (DWORD)em8 * 40503u) * 2654435761u) >> 19;

    for (int i = 0; i < GLYPH_SLOTS; i++)
    {
        GLYPHLOC* e = &g_glyphs.e[(h + i) & (GLYPH_SLOTS - 1)];

        if (e->key == key && e->em8 == em8)
            return e;

        if (e->key)
            continue;

        if (g_glyphs.n >= GLYPH_SLOTS / 2)
            return NULL;

        static BYTE cov[160 * 160];
        int w = 0, gh = 0, left = 0, top = 0;

        if (!poqhd_dw_raster(face, gid, em8 / 8.0f, phase / (float)GLYPH_PHASES, cov, sizeof(cov), &w, &gh, &left, &top))
            w = gh = 0;

        if (w > 0)
        {
            /* shelves, a texel of space around each */
            if (g_glyphs.x + w + 2 > GLYPH_TEX)
            {
                g_glyphs.x = 0;
                g_glyphs.y += g_glyphs.row_h;
                g_glyphs.row_h = 0;
            }

            if (g_glyphs.y + gh + 2 > GLYPH_TEX)
                return NULL;

            D3D11_BOX box = { g_glyphs.x + 1, g_glyphs.y + 1, 0, g_glyphs.x + 1 + w, g_glyphs.y + 1 + gh, 1 };
            ID3D11DeviceContext_UpdateSubresource(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.glyph_tex.tex, 0, &box, cov, w, 0);
            e->x = (short)(g_glyphs.x + 1);
            e->y = (short)(g_glyphs.y + 1);
            g_glyphs.x += w + 2;
            g_glyphs.row_h = max(g_glyphs.row_h, gh + 2);
        }

        e->key = key;
        e->em8 = em8;
        e->w = (short)w;
        e->h = (short)gh;
        e->left = (short)left;
        e->top = (short)top;
        g_glyphs.n++;
        return e;
    }

    return NULL;
}

/* lines of text laid out (by their characters and size), kept while they are drawn */
#define LAYOUT_SLOTS 1024

typedef struct
{
    DWORD hash;
    int em8, n, glyphs;
    WCHAR* text;
    POQHD_DW_GLYPH* g;
    float* cx;              /* where each character starts, n + 1 */
} LAYOUT;

static LAYOUT g_layouts[LAYOUT_SLOTS];

static const LAYOUT* d3d11_layout(const WCHAR* text, int n, int em8)
{
    DWORD hash = 2166136261u ^ (DWORD)em8 * 40503u;

    for (int k = 0; k < n; k++)
        hash = (hash ^ text[k]) * 16777619u;

    LAYOUT* c = &g_layouts[hash & (LAYOUT_SLOTS - 1)];

    if (c->g && c->hash == hash && c->em8 == em8 && c->n == n && !memcmp(c->text, text, n * sizeof(WCHAR)))
        return c;

    free(c->text);
    free(c->g);
    free(c->cx);
    memset(c, 0, sizeof(*c));

    int max = 2 * n + 8;

    c->text = malloc(n * sizeof(WCHAR));
    c->g = malloc(max * sizeof(POQHD_DW_GLYPH));
    c->cx = malloc((n + 1) * sizeof(float));

    if (c->text && c->g && c->cx && (c->glyphs = poqhd_dw_layout(text, n, em8 / 8.0f, c->g, max, c->cx)) >= 0)
    {
        memcpy(c->text, text, n * sizeof(WCHAR));
        c->hash = hash;
        c->em8 = em8;
        c->n = n;
        return c;
    }

    free(c->text);
    free(c->g);
    free(c->cx);
    memset(c, 0, sizeof(*c));
    return NULL;
}

static void d3d11_layouts_free()
{
    for (int i = 0; i < LAYOUT_SLOTS; i++)
    {
        free(g_layouts[i].text);
        free(g_layouts[i].g);
        free(g_layouts[i].cx);
    }

    memset(g_layouts, 0, sizeof(g_layouts));
}
/* the records' constants: frame pixels to the back buffer's */
static void d3d11_batch_constants(D3D11CONSTANTS* c)
{
    memset(c, 0, sizeof(*c));
    c->dst[0] = g_view.kx;
    c->dst[1] = g_view.ky;
    c->dst[2] = g_view.vx;
    c->dst[3] = g_view.vy;
    c->p0[0] = (float)g_d3d11.bb_w;
    c->p0[1] = (float)g_d3d11.bb_h;
    c->p2[2] = (float)g_view.W;
    c->p2[3] = (float)g_view.H;
}

/* draws the records gathered so far in one draw */
static void d3d11_batch_flush(int* n)
{
    if (!*n)
        return;

    D3D11_MAPPED_SUBRESOURCE m;

    if (SUCCEEDED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.recs, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        memcpy(m.pData, g_d3d11.rec_data, (size_t)*n * 64);
        ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.recs, 0);

        if (SUCCEEDED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        {
            d3d11_batch_constants(m.pData);
            ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb, 0);

            ID3D11ShaderResourceView* none = NULL;

            ID3D11DeviceContext_VSSetShader(g_d3d11.ctx, g_d3d11.vs_rec, NULL, 0);
            ID3D11DeviceContext_VSSetShaderResources(g_d3d11.ctx, 8, 1, &g_d3d11.recs_srv);
            ID3D11DeviceContext_PSSetShader(g_d3d11.ctx, g_d3d11.ps_batch, NULL, 0);
            ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 7, 1, &g_d3d11.atlas_srv);
            ID3D11DeviceContext_PSSetSamplers(g_d3d11.ctx, 0, 1, &g_d3d11.linear);
            ID3D11DeviceContext_IASetPrimitiveTopology(g_d3d11.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

            if (g_d3d11.depth_on)
                ID3D11DeviceContext_OMSetDepthStencilState(g_d3d11.ctx, g_d3d11.ds_test, 0);

            ID3D11DeviceContext_Draw(g_d3d11.ctx, *n * 6, 0);

            if (g_d3d11.depth_on)
                ID3D11DeviceContext_OMSetDepthStencilState(g_d3d11.ctx, g_d3d11.ds_off, 0);
            ID3D11DeviceContext_IASetPrimitiveTopology(g_d3d11.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            ID3D11DeviceContext_VSSetShaderResources(g_d3d11.ctx, 8, 1, &none);
            ID3D11DeviceContext_VSSetShader(g_d3d11.ctx, g_d3d11.vs, NULL, 0);
        }
    }

    *n = 0;
}

/*
 * The records, at the screen's resolution, in the squares where they
 * reproduce the frame: in one draw from the atlas; a redrawn (HD) picture
 * and what does not fit the atlas on its own, in order.
 */
/* the frame's light grid as a texture (R8_UINT, its size), put in when it changed; FALSE if there is none */
static BOOL d3d11_grid_upload(DWORD id)
{
    const POQHD_LIGHTMAP* g = poqhd_light_grid(id);

    if (!g)
        return FALSE;

    if (g_d3d11.grid_id == id && g_d3d11.grid_tex.tex)
        return TRUE;

    if (!g_d3d11.grid_tex.tex || g_d3d11.grid_tex.w != g->cols || g_d3d11.grid_tex.h != g->rows)
    {
        d3d11_tex_free(&g_d3d11.grid_tex);

        if (!d3d11_tex_alloc(&g_d3d11.grid_tex, g->cols, g->rows, DXGI_FORMAT_R8_UINT, FALSE))
            return FALSE;
    }

    ID3D11DeviceContext_UpdateSubresource(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.grid_tex.tex, 0, NULL, g->levels, g->cols, 0);

    if (g->id != id)
        return FALSE;   /* written over meanwhile */

    g_d3d11.grid_id = id;
    return TRUE;
}

/* a lit record's own light for the shaders (kind * 16384 + value), 0: none known (the frame's light records) */
static float d3d11_rec_light(const POQHD_ART_REC* r)
{
    return (r->mode & POQHD_REC_LIT) && r->light && (r->light == POQHD_LIGHT_FIXED || g_d3d11.grid_on) ?
        r->light * 16384.0f + min(max(r->lv, 0), 16383) : 0;
}

/*
 * A batch record into the view's squares drawn from the records, where it
 * shows (fx: the frame pixels it covers, in fractions; occ: the blocks of
 * its picture at dx, dy with anything in them, or NULL), by runs of squares.
 */
static void d3d11_batch_put(int i, const float* rec, float fx0, float fy0, float fx1, float fy1,
    const BYTE* occ, const POQHD_ART* a, int dx, int dy, int* n)
{
    int tw = g_view.tw;
    int sx0 = (int)fx0 / GPU_SQUARE, sx1 = ((int)ceilf(fx1) - 1) / GPU_SQUARE;
    int sy0 = (int)fy0 / GPU_SQUARE, sy1 = ((int)ceilf(fy1) - 1) / GPU_SQUARE;

    for (int sy = sy0; sy <= sy1; sy++)
    {
        for (int sx = sx0; sx <= sx1; sx++)
        {
#define SHOWN(c) (g_view.tile[sy * tw + (c)] == 255 && i >= g_view.low[sy * tw + (c)] && \
    (!occ || d3d11_art_shows(occ, a, dx, dy, (c) * GPU_SQUARE, sy * GPU_SQUARE, ((c) + 1) * GPU_SQUARE, (sy + 1) * GPU_SQUARE)))

            if (!SHOWN(sx))
                continue;

            /* a run of such squares */
            int ex = sx;

            while (ex + 1 <= sx1 && SHOWN(ex + 1))
                ex++;
#undef SHOWN

            if (*n == BATCH_MAX)
                d3d11_batch_flush(n);

            float* q = g_d3d11.rec_data + *n * 16;

            memcpy(q, rec, 16 * sizeof(float));
            q[0] = max(fx0, (float)(sx * GPU_SQUARE));
            q[1] = max(fy0, (float)(sy * GPU_SQUARE));
            q[2] = min(fx1, (float)((ex + 1) * GPU_SQUARE));
            q[3] = min(fy1, (float)((sy + 1) * GPU_SQUARE));
            (*n)++;
#ifdef POQHD_DEV
            g_batch_parts++;
            g_batch_area += (q[2] - q[0]) * (q[3] - q[1]);
#endif
            sx = ex;
        }
    }
}

/*
 * A line of the game's text (POQHD_REC_TEXT) drawn as text of its own, at
 * the screen's resolution:
 *  - in the font the game laid it out for (poqhd_text_em: its CJK
 *    characters as large as the game font's), the font's line (ascent,
 *    descent) in the middle of the game's line (its font's cell);
 *  - each run of characters the game put one after another laid out by the
 *    font, to whole pixels as wide as the game made it;
 *  - within what the game drew of it;
 *  - its shadow first, then itself.
 */
static void d3d11_text_draw(int i, const POQHD_ART_REC* r, float tint, int* n)
{
    static BOOL tried, ok;
    static float ascent, descent;

    if (!tried)
    {
        tried = TRUE;
        ok = poqhd_dw_init(g_poqhd.text_font, g_poqhd.text_weight) && poqhd_dw_line(&ascent, &descent);
    }

    const POQHD_ART_LIST* l = g_view.l;
    const POQHD_TEXT_HEAD* h = &l->text[r->art].h;
    const POQHD_TEXT_GLYPH* tg = &l->text[r->art + 1].g;
    int cn = h->n;
    if (!ok || !cn || cn > 512 || poqhd_text_em(h->cell) <= 0)
        return;

    float vx = g_view.vx, vy = g_view.vy, kx = g_view.kx, ky = g_view.ky;
    int em8 = (int)(poqhd_text_em(h->cell) * ky * 8 + 0.5f);
    static WCHAR text[512];

    for (int k = 0; k < cn; k++)
        text[k] = tg[k].ch;

    const LAYOUT* lay = d3d11_layout(text, cn, em8);

    if (!lay)
        return;

    /* the baseline: the font's line (ascent, descent) in the middle of the game's (its cell) */
    float em = em8 / 8.0f;
    float base = floorf(vy + r->dy * ky + (h->cell * ky - (ascent + descent) * em) / 2 + ascent * em + 0.5f);
    float cx0 = max(r->x0, 0), cy0 = max(r->y0, 0), cx1 = min(r->x1, g_view.W), cy1 = min(r->y1, g_view.H);
    int sdx = max((int)(kx + 0.5f), 1), sdy = max((int)(ky + 0.5f), 1);
    float rec[16] = { 0 };

    rec[12] = h->alpha / 16.0f;
    rec[13] = 256 + tint;
    rec[14] = (float)i;    /* its depth */

    for (int pass = h->has_shadow ? 0 : 1; pass < 2; pass++)
    {
        for (int a = 0, b; a < cn; a = b)
        {
            /* a run: characters one after another */
            for (b = a + 1; b < cn && tg[b].x == tg[b - 1].x + tg[b - 1].adv; b++)
                ;

            float wide = (tg[b - 1].x + tg[b - 1].adv - tg[a].x) * kx, laid = lay->cx[b] - lay->cx[a];
            float s = wide > 0 && laid > 0 ? wide / laid : 1;
            float ox = vx + (r->dx + tg[a].x) * kx + (pass ? 0 : sdx);

            for (int j = 0; j < lay->glyphs; j++)
            {
                const POQHD_DW_GLYPH* g = &lay->g[j];

                if (g->ch < a || g->ch >= b)
                    continue;

                /* its pen on a whole pixel and a quarter of one */
                float pen = ox + (g->x - lay->cx[a]) * s;
                float px = floorf(pen);
                int phase = (int)((pen - px) * GLYPH_PHASES + 0.5f);

                if (phase == GLYPH_PHASES)
                    px += 1, phase = 0;

                const GLYPHLOC* e = d3d11_glyph_get(g->face, g->gid, em8, phase);

                if (!e)
                {
                    /* the texture is full: what is gathered drawn, it starts over */
                    d3d11_batch_flush(n);
                    d3d11_glyphs_reset();

                    if (!(e = d3d11_glyph_get(g->face, g->gid, em8, phase)))
                        continue;
                }

                if (!e->w)
                    continue;

                float X = px + e->left, Y = base - floorf(g->y + 0.5f) + e->top + (pass ? 0 : sdy);

                rec[4] = (X - vx) / kx;
                rec[5] = (Y - vy) / ky;
                rec[6] = e->w / kx;
                rec[7] = e->h / ky;
                rec[8] = e->x;
                rec[9] = e->y;
                rec[10] = e->w;
                rec[11] = e->h;
                rec[15] = pass ? tg[g->ch].fg : h->shadow;

                float f0 = max(rec[4], cx0), f1 = max(rec[5], cy0), f2 = min(rec[4] + rec[6], cx1), f3 = min(rec[5] + rec[7], cy1);

                if (f2 > f0 && f3 > f1)
                    d3d11_batch_put(i, rec, f0, f1, f2, f3, NULL, NULL, 0, 0, n);
            }
        }
    }
}

/* the records of the view, in its squares drawn from them */
static void d3d11_draw_records()
{
    float vx = g_view.vx, vy = g_view.vy, kx = g_view.kx, ky = g_view.ky;
    float tint = g_poqhd.gpu_draw == 2 ? 16.0f : 0.0f;
    const POQHD_ART_LIST* l = g_view.l;
    BOOL batch = d3d11_batch_init();
    int n = 0;
    BOOL retried = FALSE;

    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 6, 1, &g_view.mask);

    /* the light grid of the frame for the records that carry their light */
    ID3D11DeviceContext_PSSetConstantBuffers(g_d3d11.ctx, 1, 1, &g_d3d11.cb_k);
    g_d3d11.grid_on = d3d11_grid_upload(l->grid);

    if (g_d3d11.grid_on)
        ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 11, 1, &g_d3d11.grid_tex.srv);

    /* the font's glyphs (by their size on screen); when it filled up it starts over */
    if (!g_d3d11.glyph_tex.tex && d3d11_tex_alloc(&g_d3d11.glyph_tex, GLYPH_TEX, GLYPH_TEX, DXGI_FORMAT_R8_UNORM, FALSE))
        d3d11_glyphs_reset();

    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 12, 1, &g_d3d11.glyph_tex.srv);

#ifdef POQHD_DEV
    LARGE_INTEGER c0, c1, cf;
    QueryPerformanceCounter(&c0);
#endif
    g_d3d11.depth_on = batch && d3d11_depth_cover();
#ifdef POQHD_DEV
    QueryPerformanceCounter(&c1);
    QueryPerformanceFrequency(&cf);
    g_cover_ms += (double)(c1.QuadPart - c0.QuadPart) * 1000.0 / cf.QuadPart;
#endif
    prof_mark(7, "cover depth");

    for (int i = 0; i < l->n; i++)
    {
        const POQHD_ART_REC* r = &l->r[i];
        float fx0 = max(r->x0, 0), fy0 = max(r->y0, 0), fx1 = min(r->x1, g_view.W), fy1 = min(r->y1, g_view.H);

        if (fx1 <= fx0 || fy1 <= fy0)
            continue;

        int base = r->mode & ~POQHD_REC_LIT;
        float lit = (r->mode & POQHD_REC_LIT) ? 32.0f : 0.0f;
        POQHD_ART* a = poqhd_rec_art(r);

        /* a line of text */
        if (base == POQHD_REC_TEXT)
        {
            if (batch)
                d3d11_text_draw(i, r, tint, &n);

            continue;
        }

        /* a UI window cleared to its key colour: see-through there (it covers what was before) */
        if (g_view.layer && base == POQHD_REC_FILL && r->color == 0xF81F)
            continue;

        if (base != POQHD_REC_FILL && (!a || (base != POQHD_REC_KEYED && base != POQHD_REC_OPAQUE && base != POQHD_REC_HALF &&
            base != POQHD_REC_LEVEL && base != POQHD_REC_ALPHA)))
            continue;

        /* a redrawn picture of its own file (the menus) is drawn alone; the pack's go into the atlas */
        BOOL hd = a && !a->pak && a->state == POQHD_ART_DECODED && base != POQHD_REC_ALPHA;
        float alpha = base == POQHD_REC_HALF ? 0.5f : base == POQHD_REC_LEVEL ? r->param / 16.0f : 1.0f;

        /* into the batch: in the squares drawn by the GPU where it is not covered, row by row */
        if (batch && !hd)
        {
            ATLAS_LOC loc = { 0 };

            if (a && !d3d11_atlas_get(r->art, a, base == POQHD_REC_ALPHA, &loc))
            {
                /* the atlas is full: what is gathered is drawn, the atlas starts over (once a frame) */
                if (!retried)
                {
                    d3d11_batch_flush(&n);
                    d3d11_atlas_reset();
                    retried = TRUE;
#ifdef POQHD_DEV
                    g_atlas_resets++;
#endif
                }

                if (!d3d11_atlas_get(r->art, a, base == POQHD_REC_ALPHA, &loc))
                    goto alone;
            }

            float rec[16];
            ATLAS_LOC hl;
            float hs = 1;
            BOOL redrawn = a && a->pak && base != POQHD_REC_ALPHA && base != POQHD_REC_OPAQUE && d3d11_atlas_get_hd(r->art, a, &hl, &hs);

#ifdef POQHD_DEV
            g_prof_hd += redrawn;
            g_prof_pak += a && a->pak;
#endif

            if (redrawn)
            {
                rec[4] = r->dx; rec[5] = r->dy; rec[6] = (float)a->w; rec[7] = (float)a->h;
                rec[8] = hl.x; rec[9] = hl.y; rec[10] = hs; rec[11] = hl.page;
                rec[13] = lit + tint + r->flip * 64;
            }
            else if (a)
            {
                rec[4] = r->dx; rec[5] = r->dy; rec[6] = (float)a->w; rec[7] = (float)a->h;
                rec[8] = loc.x; rec[9] = loc.y; rec[10] = 1; rec[11] = loc.page;
                rec[13] = (base == POQHD_REC_OPAQUE ? 1 : 0) + 8 + lit + tint + r->flip * 64;
            }
            else
            {
                rec[4] = rec[5] = rec[6] = rec[7] = 0;
                rec[8] = ((r->color >> 11) & 31) / 31.0f; rec[9] = ((r->color >> 5) & 63) / 63.0f; rec[10] = (r->color & 31) / 31.0f; rec[11] = 0;
                rec[13] = 2 + lit + tint;
            }

            rec[12] = alpha;
            rec[14] = (float)i;    /* its depth */
            rec[15] = d3d11_rec_light(r);

            /* the blocks of the picture with anything in them (an opaque paint shows all) */
            const BYTE* occ = a && base != POQHD_REC_OPAQUE && !r->flip ? d3d11_art_occ(r->art, a, base == POQHD_REC_ALPHA) : NULL;

            d3d11_batch_put(i, rec, fx0, fy0, fx1, fy1, occ, a, r->dx, r->dy, &n);
            continue;
        }

    alone:
        d3d11_batch_flush(&n);
        g_d3d11.qp2[2] = (float)g_view.W;
        g_d3d11.qp2[3] = (float)g_view.H;

        if (!a)
        {
            float p0[4] = { ((r->color >> 11) & 31) / 31.0f, ((r->color >> 5) & 63) / 63.0f, (r->color & 31) / 31.0f, 0 };
            float p1[4] = { 0, 0, 1, 2 + tint + lit };

            d3d11_quad(g_view.mask, g_d3d11.ps_rec, g_d3d11.linear,
                vx + fx0 * kx, vy + fy0 * ky, vx + fx1 * kx, vy + fy1 * ky, fx0, fy0, fx1, fy1, p0, p1);
            continue;
        }

        D3D11TEX* t = NULL;
        float kind = (base == POQHD_REC_OPAQUE ? 1 : 0) + lit;
        float u0 = 0, us = 1;

        if (hd)
        {
            t = &g_d3d11.art_hd[r->art];

            if (!t->tex)
            {
                if (!d3d11_tex_alloc(t, a->hd_w, a->hd_h, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE))
                    continue;

                d3d11_upload(t, a->hd, a->hd_w * 4);
            }

            kind += 4;
            u0 = a->u0;
            us = a->us;
        }
        else
        {
            t = d3d11_art_rgba(r->art, a, base == POQHD_REC_ALPHA);

            if (!t)
                continue;

            kind += 8;
        }

        float p0[4] = { r->dx, r->dy, (float)a->w, (float)a->h };
        float p1[4] = { u0, us, alpha, kind + tint + r->flip * 64 };

        g_d3d11.qp3[0] = d3d11_rec_light(r);
        g_d3d11.qp2[0] = (float)t->w;
        g_d3d11.qp2[1] = (float)t->h;
        d3d11_quad(t->srv, g_d3d11.ps_rec, g_d3d11.linear,
            vx + fx0 * kx, vy + fy0 * ky, vx + fx1 * kx, vy + fy1 * ky, fx0, fy0, fx1, fy1, p0, p1);
    }

    d3d11_batch_flush(&n);

    ID3D11ShaderResourceView* none = NULL;
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 1, 1, &none);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 7, 1, &none);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 9, 1, &none);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 10, 1, &none);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 11, 1, &none);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 12, 1, &none);
    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, NULL, NULL, 0xFFFFFFFF);

    if (g_d3d11.depth_on)
    {
        ID3D11DeviceContext_OMSetRenderTargets(g_d3d11.ctx, 1, &g_d3d11.rtv, NULL);
        ID3D11DeviceContext_OMSetDepthStencilState(g_d3d11.ctx, NULL, 0);
    }

    g_d3d11.depth_on = FALSE;
}

static void d3d11_draw_gpu()
{
    if (!g_d3d11.gpu_on || !g_d3d11.gpu_mask.srv)
        return;

    d3d11_view_frame();
    d3d11_draw_records();
}

/*
 * A UI window from its buffer's records, scaled into (x0, y0)-(x1, y1) on
 * the back buffer, in the squares where they make its picture. Returns the
 * squares drawn: 0 none, 1 some (the mask is bound, for its picture in the
 * others), 2 all.
 */
#ifdef POQHD_DEV
/* how a window was drawn, when that changes (by window) */
static void d3d11_ui_note(void* key, const POQHD_ART_LIST* recs, int w, int h, int drawn, int squares)
{
    static struct { void* key; int drawn; } seen[MAX_LAYERS + 1];

    for (int i = 0; i <= MAX_LAYERS; i++)
    {
        if (seen[i].key == key || !seen[i].key)
        {
            if (seen[i].key == key && seen[i].drawn == drawn)
                return;

            seen[i].key = key;
            seen[i].drawn = drawn;
            break;
        }
    }

    poqhd_log("ui: a %dx%d %s, %d of %d squares drawn from its %d records%s\n", w, h, key ? "window" : "cursor", drawn, squares,
        recs ? recs->n : 0, recs && recs->overflow ? " (records lost)" : "");
}
#endif

/* a window (the cursor: key NULL, the last mask) from its records; see d3d11_draw_ui_records */
static int d3d11_draw_view_records(int slot, void* key, const POQHD_ART_LIST* recs, int w, int h, float x0, float y0, float x1, float y1)
{
#ifdef POQHD_DEV
    if (!recs || !recs->n)
        d3d11_ui_note(key, recs, w, h, 0, 0);
#endif

    if (!recs || !recs->n || !g_d3d11.ps_rec || !g_d3d11.ps_layer || w <= 0 || h <= 0)
        return 0;

    int tw = (w + GPU_SQUARE - 1) / GPU_SQUARE, th = (h + GPU_SQUARE - 1) / GPU_SQUARE;

    if (g_d3d11.ui_squares < tw * th)
    {
        free(g_d3d11.ui_tile);
        free(g_d3d11.ui_min);
        g_d3d11.ui_tile = malloc((size_t)tw * th);
        g_d3d11.ui_min = malloc((size_t)tw * th * sizeof(short));
        g_d3d11.ui_squares = g_d3d11.ui_tile && g_d3d11.ui_min ? tw * th : 0;

        if (!g_d3d11.ui_squares)
            return 0;
    }

    D3D11TEX* mask = &g_d3d11.ui_mask[slot];

    if (mask->tex && (mask->w != tw || mask->h != th))
        d3d11_tex_free(mask);

    if (!d3d11_tex_alloc(mask, tw, th, DXGI_FORMAT_R8_UNORM, TRUE))
        return 0;

    memset(&g_view, 0, sizeof(g_view));
    g_view.l = recs;
    g_view.W = w;
    g_view.H = h;
    g_view.tw = tw;
    g_view.th = th;
    g_view.tile = g_d3d11.ui_tile;
    g_view.low = g_d3d11.ui_min;
    g_view.mask = mask->srv;
    g_view.kx = (x1 - x0) / w;
    g_view.ky = (y1 - y0) / h;
    g_view.vx = x0;
    g_view.vy = y0;
    g_view.layer = TRUE;

    int drawn = d3d11_gpu_classify();
    D3D11_MAPPED_SUBRESOURCE m;

#ifdef POQHD_DEV
    if (!drawn)
        d3d11_ui_note(key, recs, w, h, 0, tw * th);
#endif

    if (!drawn || FAILED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)mask->tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return 0;

    for (int y = 0; y < th; y++)
        memcpy((BYTE*)m.pData + y * m.RowPitch, g_view.tile + y * tw, tw);

    ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)mask->tex, 0);

#ifdef POQHD_DEV
    d3d11_ui_note(key, recs, w, h, drawn, tw * th);
#endif

    d3d11_draw_records();

    /* the window's picture goes where the records do not */
    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 6, 1, &mask->srv);
    return drawn == tw * th ? 2 : 1;
}

static int d3d11_draw_ui_records(int slot, POQHD_UI_LAYER* l, float x0, float y0, float x1, float y1)
{
    return d3d11_draw_view_records(slot, l->key, l->recs, l->w, l->h, x0, y0, x1, y1);
}

/* copies the primary surface into the frame texture, returns TRUE if the text overlay changed */
static BOOL d3d11_upload_frame(const FRAMESRC* f)
{
    D3D11_MAPPED_SUBRESOURCE m;
    BOOL text_changed = FALSE;

    if (FAILED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.frame.tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return FALSE;

    if (g_d3d11.frame_cpu)
    {
        /* no B5G6R5 support: the text pass works on a 16 bit copy, then convert */
        int pitch = g_ddraw.width * 2;

        blt_clean((BYTE*)g_d3d11.frame_cpu, 0, 0, g_ddraw.width, g_ddraw.height, pitch,
            f->bits, 0, 0, f->pitch, 16);

        text_changed = poqhd_text_frame(g_d3d11.frame_cpu, pitch, f->bits, f->pitch);

        blt_rgb565_to_rgba8888(m.pData, 0, 0, g_ddraw.width, g_ddraw.height, m.RowPitch,
            g_d3d11.frame_cpu, 0, 0, pitch);

        /* the converters write RGBA, the texture is BGRA */
        for (int y = 0; y < g_ddraw.height; y++)
        {
            DWORD* p = (DWORD*)((BYTE*)m.pData + y * m.RowPitch);

            for (int x = 0; x < g_ddraw.width; x++)
                p[x] = (p[x] & 0xFF00FF00) | ((p[x] >> 16) & 0xFF) | ((p[x] & 0xFF) << 16);
        }
    }
    else
    {
        blt_clean(m.pData, 0, 0, g_ddraw.width, g_ddraw.height, m.RowPitch,
            f->bits, 0, 0, f->pitch, f->bpp);

        text_changed = poqhd_text_frame(m.pData, m.RowPitch, f->bits, f->pitch);
    }

    ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.frame.tex, 0);

    d3d11_hdart_frame(f);
#ifdef POQHD_DEV
    LARGE_INTEGER q0, q1, qf;
    QueryPerformanceCounter(&q0);
#endif
    d3d11_gpu_frame(f);
#ifdef POQHD_DEV
    {
        static double sum;
        static int n;
        QueryPerformanceCounter(&q1);
        QueryPerformanceFrequency(&qf);
        sum += (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart;

        if (++n == 300)
        {
            poqhd_log("gpu: check %.2f ms a frame\n", sum / n);
            sum = 0;
            n = 0;
        }
    }
#endif

    /* GPU light input, when the frame copy produced one */
    g_d3d11.gl_on = FALSE;

    if (g_poqhd.light_smooth == 2 && f->gl && f->gl_valid && g_d3d11.gl.tex &&
        SUCCEEDED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.gl.tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        for (int y = 0; y < g_ddraw.height; y++)
            memcpy((BYTE*)m.pData + y * m.RowPitch, f->gl + y * f->width, (size_t)g_ddraw.width * 4);

        ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.gl.tex, 0);
        g_d3d11.gl_on = TRUE;

        static DWORD last_log;

        if (GetTickCount() - last_log > 30000)
        {
            int lit = 0, n = 0;

            for (int i = 0; i < g_ddraw.width * g_ddraw.height; i += 7, n++)
                lit += (f->gl[i] >> 16) != LIGHT_NONE;

            poqhd_log("d3d11: GPU light active, %d%% of the frame\n", n ? lit * 100 / n : 0);
            last_log = GetTickCount();
        }
    }

    return text_changed;
}

/* the light factors of the levels (cb_k) for the frame's light pass and the lit records; FALSE if there are none */
static BOOL d3d11_light_k()
{
    float k[18][4];
    D3D11_MAPPED_SUBRESOURCE m;

    if (g_poqhd.light_smooth != 2 || !g_d3d11.cb_k || !poqhd_light_factors(k) ||
        FAILED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb_k, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        return FALSE;
    }

    memcpy(m.pData, k, sizeof(k));
    ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb_k, 0);
    return TRUE;
}

/* lights the frame on the GPU when there is light input; returns the texture the world passes read */
static ID3D11ShaderResourceView* d3d11_light_pass(BOOL k_ok)
{
    if (!g_d3d11.gl_on || !g_d3d11.lit_rtv || !k_ok)
        return g_d3d11.frame.srv;

    D3D11_VIEWPORT lit_vp = { 0, 0, (float)g_ddraw.width, (float)g_ddraw.height, 0, 1 };
    D3D11_VIEWPORT bb_vp = { 0, 0, (float)g_d3d11.bb_w, (float)g_d3d11.bb_h, 0, 1 };
    ID3D11ShaderResourceView* none = NULL;

    ID3D11DeviceContext_OMSetRenderTargets(g_d3d11.ctx, 1, &g_d3d11.lit_rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(g_d3d11.ctx, 1, &lit_vp);
    ID3D11DeviceContext_PSSetConstantBuffers(g_d3d11.ctx, 1, 1, &g_d3d11.cb_k);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 1, 1, &g_d3d11.gl.srv);

    d3d11_quad(g_d3d11.frame.srv, g_d3d11.ps_light, g_d3d11.point,
        0, 0, (float)g_d3d11.bb_w, (float)g_d3d11.bb_h, 0, 0, 1, 1, NULL, NULL);

    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 1, 1, &none);
    ID3D11DeviceContext_OMSetRenderTargets(g_d3d11.ctx, 1, &g_d3d11.rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(g_d3d11.ctx, 1, &bb_vp);

    return g_d3d11.lit_srv;
}

/* src_w x src_h is the source size, it fills the backbuffer like "cover" */
static void d3d11_draw_ambient(ID3D11ShaderResourceView* src, int src_w, int src_h)
{
    if (!g_poqhd.ambient || !src)
        return;

    /* "cover" the whole render area with the source frame, cropping the overflow */
    float src_aspect = (float)src_w / src_h;
    float dst_aspect = (float)g_d3d11.bb_w / g_d3d11.bb_h;
    float u0 = 0.0f, u1 = 1.0f, v0 = 0.0f, v1 = 1.0f;

    if (dst_aspect > src_aspect)
    {
        float f = src_aspect / dst_aspect;
        v0 = (1.0f - f) / 2.0f;
        v1 = (1.0f + f) / 2.0f;
    }
    else
    {
        float f = dst_aspect / src_aspect;
        u0 = (1.0f - f) / 2.0f;
        u1 = (1.0f + f) / 2.0f;
    }

    /*
     * Blurred at a small size (it has no detail to lose: taps ~3.5% of the
     * frame apart, 7x7 kernel, blur radius ~10%), then stretched into the
     * bars only: the frame covers the rest.
     */
    int aw = 192, ah = max(16, 192 * g_d3d11.bb_h / max(g_d3d11.bb_w, 1));

    if (g_d3d11.amb_w != aw || g_d3d11.amb_h != ah)
    {
        d3d11_ambient_free();

        D3D11_TEXTURE2D_DESC desc;
        memset(&desc, 0, sizeof(desc));
        desc.Width = aw;
        desc.Height = ah;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;    /* no steps in the stretched gradient */
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

        if (FAILED(ID3D11Device_CreateTexture2D(g_d3d11.device, &desc, NULL, &g_d3d11.amb_tex)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(g_d3d11.device, (ID3D11Resource*)g_d3d11.amb_tex, NULL, &g_d3d11.amb_srv)) ||
            FAILED(ID3D11Device_CreateRenderTargetView(g_d3d11.device, (ID3D11Resource*)g_d3d11.amb_tex, NULL, &g_d3d11.amb_rtv)))
        {
            d3d11_ambient_free();
            return;
        }

        g_d3d11.amb_w = aw;
        g_d3d11.amb_h = ah;
    }

    float p0[4] = { 0.035f, 0.035f, 0, 0 };
    D3D11_VIEWPORT amb_vp = { 0, 0, (float)aw, (float)ah, 0, 1 };
    D3D11_VIEWPORT bb_vp = { 0, 0, (float)g_d3d11.bb_w, (float)g_d3d11.bb_h, 0, 1 };

    ID3D11DeviceContext_OMSetRenderTargets(g_d3d11.ctx, 1, &g_d3d11.amb_rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(g_d3d11.ctx, 1, &amb_vp);
    d3d11_quad(src, g_d3d11.ps_ambient, g_d3d11.linear,
        0, 0, (float)g_d3d11.bb_w, (float)g_d3d11.bb_h, u0, v0, u1, v1, p0, NULL);
    ID3D11DeviceContext_OMSetRenderTargets(g_d3d11.ctx, 1, &g_d3d11.rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(g_d3d11.ctx, 1, &bb_vp);

    /* the bars: above, below, left and right of the frame */
    float bw = (float)g_d3d11.bb_w, bh = (float)g_d3d11.bb_h;
    float x0 = (float)g_ddraw.render.viewport.x, y0 = (float)g_ddraw.render.viewport.y;
    float x1 = x0 + g_ddraw.render.viewport.width, y1 = y0 + g_ddraw.render.viewport.height;
    float bars[4][4] = { { 0, 0, bw, y0 }, { 0, y1, bw, bh }, { 0, y0, x0, y1 }, { x1, y0, bw, y1 } };

    for (int i = 0; i < 4; i++)
    {
        float* b = bars[i];

        if (b[2] > b[0] && b[3] > b[1])
            d3d11_quad(g_d3d11.amb_srv, g_d3d11.ps_copy, g_d3d11.linear, b[0], b[1], b[2], b[3], b[0] / bw, b[1] / bh, b[2] / bw, b[3] / bh, NULL, NULL);
    }
}
/* the redrawn pictures the frame shows, over the upscaled frame */
static void d3d11_draw_hdart()
{
    float vx = (float)g_ddraw.render.viewport.x, vy = (float)g_ddraw.render.viewport.y;
    float kx = (float)g_ddraw.render.viewport.width / g_ddraw.width;
    float ky = (float)g_ddraw.render.viewport.height / g_ddraw.height;
    BOOL blended = FALSE;

    for (int i = 0; i < g_d3d11.hd_list.n; i++)
    {
        POQHD_ART_REC* r = &g_d3d11.hd_list.r[i];
        POQHD_ART* a = poqhd_rec_art(r);

        if (!g_d3d11.hd_draw[i] || !a || a->state != POQHD_ART_DECODED)
            continue;

        D3D11TEX* o = &g_d3d11.art_orig[r->art];
        D3D11TEX* h = &g_d3d11.art_hd[r->art];

        if (!o->tex)
        {
            if (!d3d11_tex_alloc(o, a->w, a->h, DXGI_FORMAT_R16_UINT, FALSE))
                continue;

            d3d11_upload(o, a->orig, a->w * 2);
        }

        if (!h->tex)
        {
            if (!d3d11_tex_alloc(h, a->hd_w, a->hd_h, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE))
                continue;

            d3d11_upload(h, a->hd, a->hd_w * 4);
        }

        if (!blended)
        {
            ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend, NULL, 0xFFFFFFFF);
            blended = TRUE;
        }

        /* frame area of the quad: the painted part, or the whole width for a background's sides */
        float fx0 = r->x0, fy0 = r->y0, fx1 = r->x1, fy1 = r->y1;
        BOOL sides = g_d3d11.hd_draw[i] == 2;

        if (sides)
        {
            fx0 = -vx / kx;
            fx1 = (g_d3d11.bb_w - vx) / kx;
        }

        float p0[4] = { r->dx, r->dy, (float)a->w, (float)a->h };
        float p1[4] = { a->u0, a->us, sides ? 1.0f : 0.0f, g_d3d11.gpu_on ? 1.0f : 0.0f };
        ID3D11ShaderResourceView* views[2] = { o->srv, h->srv };

        ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 3, 2, views);
        d3d11_quad(g_d3d11.frame.srv, g_d3d11.ps_hdart, g_d3d11.linear,
            vx + fx0 * kx, vy + fy0 * ky, vx + fx1 * kx, vy + fy1 * ky, fx0, fy0, fx1, fy1, p0, p1);
    }

    if (blended)
    {
        ID3D11ShaderResourceView* none[2] = { NULL, NULL };
        ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 3, 2, none);
        ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, NULL, NULL, 0xFFFFFFFF);
    }
}
static void d3d11_draw_frame(ID3D11ShaderResourceView* src)
{
    float x0 = (float)g_ddraw.render.viewport.x;
    float y0 = (float)g_ddraw.render.viewport.y;
    float x1 = x0 + g_ddraw.render.viewport.width;
    float y1 = y0 + g_ddraw.render.viewport.height;

    BOOL scaled = g_ddraw.render.viewport.width != g_ddraw.width || g_ddraw.render.viewport.height != g_ddraw.height;

    float filter =
        !scaled || g_config.filter == FILTER_NEAREST ? 0.0f :
        g_config.filter == FILTER_LINEAR ? 1.0f : g_config.filter == 3 ? 3.0f : 2.0f;

    /* the deband radius (outer ring) is given for a 1080p frame and scales with it */
    float deband = g_poqhd.deband > 0 ? g_poqhd.deband * g_ddraw.height / 1080.0f : 0.0f;

    BOOL gpu = g_d3d11.gpu_on && g_d3d11.gpu_mask.srv;
    float p0[4] = { filter, deband, g_d3d11.frame_no, gpu ? 1.0f : 0.0f };
    float p1[4] = { (float)g_ddraw.width, (float)g_ddraw.height, 1.0f / g_ddraw.width, 1.0f / g_ddraw.height };

    if (gpu)
        ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 6, 1, &g_d3d11.gpu_mask.srv);

    d3d11_quad(src, g_d3d11.ps_world, g_d3d11.linear, x0, y0, x1, y1, 0, 0, 1, 1, p0, p1);
}

#define MAX_DRAWN_PARTICLES 8192

/* rain and snow of the frame on screen, over the world (poqhd_weather.c) */
static void d3d11_draw_weather()
{
    if (!g_d3d11.vs_particle || !g_d3d11.ps_particle || !g_poqhd.weather_hd)
        return;

    if (!g_d3d11.particle_copy)
        g_d3d11.particle_copy = malloc(MAX_DRAWN_PARTICLES * sizeof(POQHD_PARTICLE));

    int n = g_d3d11.particle_copy ? poqhd_weather_particles(g_d3d11.particle_copy, MAX_DRAWN_PARTICLES) : 0;

    if (n <= 0)
        return;

    if (!g_d3d11.particles)
    {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = MAX_DRAWN_PARTICLES * sizeof(POQHD_PARTICLE);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        D3D11_SHADER_RESOURCE_VIEW_DESC sd;
        memset(&sd, 0, sizeof(sd));
        sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.FirstElement = 0;
        sd.Buffer.NumElements = MAX_DRAWN_PARTICLES * 3;

        if (FAILED(ID3D11Device_CreateBuffer(g_d3d11.device, &bd, NULL, &g_d3d11.particles)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(g_d3d11.device, (ID3D11Resource*)g_d3d11.particles, &sd, &g_d3d11.particles_srv)))
        {
            poqhd_log("d3d11: particle buffer failed\n");
            SAFE_RELEASE(ID3D11Buffer, g_d3d11.particles);
            SAFE_RELEASE(ID3D11VertexShader, g_d3d11.vs_particle);
            return;
        }
    }

    D3D11_MAPPED_SUBRESOURCE m;

    if (FAILED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.particles, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;

    memcpy(m.pData, g_d3d11.particle_copy, n * sizeof(POQHD_PARTICLE));
    ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.particles, 0);

    if (FAILED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;

    /* logical game pixels -> backbuffer pixels, as the world frame is placed */
    D3D11CONSTANTS* c = m.pData;
    memset(c, 0, sizeof(*c));
    c->dst[0] = (float)g_ddraw.render.viewport.width / g_ddraw.width;
    c->dst[1] = (float)g_ddraw.render.viewport.height / g_ddraw.height;
    c->dst[2] = (float)g_ddraw.render.viewport.x;
    c->dst[3] = (float)g_ddraw.render.viewport.y;
    c->p0[0] = (float)g_d3d11.bb_w;
    c->p0[1] = (float)g_d3d11.bb_h;
    ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.cb, 0);

    ID3D11ShaderResourceView* none = NULL;

    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_VSSetShader(g_d3d11.ctx, g_d3d11.vs_particle, NULL, 0);
    ID3D11DeviceContext_VSSetShaderResources(g_d3d11.ctx, 2, 1, &g_d3d11.particles_srv);
    ID3D11DeviceContext_PSSetShader(g_d3d11.ctx, g_d3d11.ps_particle, NULL, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_d3d11.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ID3D11DeviceContext_Draw(g_d3d11.ctx, n * 6, 0);

    ID3D11DeviceContext_IASetPrimitiveTopology(g_d3d11.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShaderResources(g_d3d11.ctx, 2, 1, &none);
    ID3D11DeviceContext_VSSetShader(g_d3d11.ctx, g_d3d11.vs, NULL, 0);
    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, NULL, NULL, 0xFFFFFFFF);
}

/* a playing Media Foundation video replaces the game's frame; FALSE when none is playing */
static BOOL d3d11_draw_video(BOOL* new_frame)
{
    DWORD* pixels;
    int w, h;
    DWORD serial;

    if (!poqhd_mf_frame(&pixels, &w, &h, &serial))
        return FALSE;

    if (!d3d11_tex_alloc(&g_d3d11.video, w, h, DXGI_FORMAT_B8G8R8X8_UNORM, TRUE))
        return FALSE;

    D3D11_MAPPED_SUBRESOURCE m;

    if (serial != g_d3d11.video_serial &&
        SUCCEEDED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.video.tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        poqhd_mf_frame_lock();

        /* the frame may have been replaced by one of another size meanwhile */
        if (poqhd_mf_frame(&pixels, &w, &h, &serial) && w == g_d3d11.video.w && h == g_d3d11.video.h)
        {
            for (int y = 0; y < h; y++)
                memcpy((BYTE*)m.pData + y * m.RowPitch, pixels + (size_t)y * w, (size_t)w * 4);

            g_d3d11.video_serial = serial;
            *new_frame = TRUE;
        }

        poqhd_mf_frame_unlock();
        ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)g_d3d11.video.tex, 0);
    }

    /* fit the display, keeping the aspect ratio */
    float k = min((float)g_d3d11.bb_w / w, (float)g_d3d11.bb_h / h);
    float dw = w * k, dh = h * k;
    float x0 = (g_d3d11.bb_w - dw) / 2, y0 = (g_d3d11.bb_h - dh) / 2;

    float filter = g_config.filter == FILTER_NEAREST ? 0.0f :
        g_config.filter == FILTER_LINEAR ? 1.0f : g_config.filter == 3 ? 3.0f : 2.0f;

    float p0[4] = { filter, 0, g_d3d11.frame_no, 0 };
    float p1[4] = { (float)w, (float)h, 1.0f / w, 1.0f / h };

    /* black bars around the picture, like a film */
    d3d11_quad(g_d3d11.video.srv, g_d3d11.ps_world, g_d3d11.linear, x0, y0, x0 + dw, y0 + dh, 0, 0, 1, 1, p0, p1);
    return TRUE;
}

static void d3d11_draw_text()
{
    if (!g_d3d11.text.srv)
        return;

    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend, NULL, 0xFFFFFFFF);

    d3d11_quad(g_d3d11.text.srv, g_d3d11.ps_copy, g_d3d11.point,
        0, 0, (float)g_d3d11.text.w, (float)g_d3d11.text.h, 0, 0, 1, 1, NULL, NULL);

    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, NULL, NULL, 0xFFFFFFFF);
}

static void d3d11_upload_ui_layer(int slot, POQHD_UI_LAYER* l)
{
    D3D11TEX* t = &g_d3d11.ui[slot];

    if (t->w != l->w || t->h != l->h)
        g_d3d11.ui_key[slot] = NULL;

    if (!d3d11_tex_alloc(t, l->w, l->h, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE))
        return;

    if (g_d3d11.ui_key[slot] == l->key && g_d3d11.ui_serial[slot] == l->serial)
        return;

    DWORD* dst = d3d11_scratch((size_t)l->w * l->h);

    if (!dst)
        return;

    /* RGB565 with a magenta key -> premultiplied BGRA */
    for (int i = 0, n = l->w * l->h; i < n; i++)
    {
        WORD c = l->pixels[i];

        if (c == 0xF81F)
        {
            dst[i] = 0;
        }
        else
        {
            DWORD r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;
            dst[i] = 0xFF000000 | (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
        }
    }

    d3d11_upload(t, dst, l->w * 4);
    g_d3d11.ui_key[slot] = l->key;
    g_d3d11.ui_serial[slot] = l->serial;
}

/* renders a UI window's vector text at display resolution into its text texture */
static BOOL d3d11_upload_ui_text(int slot, POQHD_UI_LAYER* l, float scale)
{
    int w = (int)(l->w * scale + 0.5f), h = (int)(l->h * scale + 0.5f);
    D3D11TEX* t = &g_d3d11.ui_text[slot];

    if (w <= 0 || h <= 0)
        return FALSE;

    if (t->w != w || t->h != h)
        g_d3d11.ui_text_serial[slot] = 0;

    if (!d3d11_tex_alloc(t, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE))
        return FALSE;

    if (g_d3d11.ui_text_serial[slot] != l->serial)
    {
        DWORD* buf = d3d11_scratch((size_t)w * h);

        if (!buf)
            return FALSE;

        memset(buf, 0, (size_t)w * h * 4);
        poqhd_text_render(buf, w, h, 0, 0, scale, l->glyphs, l->glyph_count);
        d3d11_upload(t, buf, w * 4);
        g_d3d11.ui_text_serial[slot] = l->serial;
    }

    return TRUE;
}

static void d3d11_draw_ui()
{
    POQHD_UI_LAYER* layers;

    poqhd_ui_lock();

    int n = min(poqhd_ui_layers(&layers), MAX_LAYERS);
    POQHD_UI_CURSOR* c = poqhd_ui_cursor();

    if (n <= 0 && !c)
    {
        poqhd_ui_unlock();
        return;
    }

    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend, NULL, 0xFFFFFFFF);

    float sx = (float)g_ddraw.render.viewport.width / g_ddraw.width;
    float sy = (float)g_ddraw.render.viewport.height / g_ddraw.height;
    float ox = (float)g_ddraw.render.viewport.x;
    float oy = (float)g_ddraw.render.viewport.y;

    for (int i = 0; i < n; i++)
    {
        POQHD_UI_LAYER* l = &layers[i];

        d3d11_upload_ui_layer(i, l);

        if (!g_d3d11.ui[i].srv)
            continue;

        float x0 = ox + l->dx * sx, y0 = oy + l->dy * sy;
        float x1 = ox + (l->dx + l->dw) * sx, y1 = oy + (l->dy + l->dh) * sy;

        /* translucent background: darken what is under the window, at its scaled place */
        if (l->dim_count > 0 && l->w > 0 && l->h > 0)
        {
            float kx = (x1 - x0) / l->w, ky = (y1 - y0) / l->h;
            float p0[4] = { l->dim_rgb[0], l->dim_rgb[1], l->dim_rgb[2], 1 };

            ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend_mul, NULL, 0xFFFFFFFF);

            for (int k = 0; k < l->dim_count; k++)
            {
                RECT* r = &l->dims[k];
                d3d11_quad(NULL, g_d3d11.ps_solid, g_d3d11.point,
                    x0 + r->left * kx, y0 + r->top * ky, x0 + r->right * kx, y0 + r->bottom * ky, 0, 0, 1, 1, p0, NULL);
            }

            ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend, NULL, 0xFFFFFFFF);
        }

        /* from its records where they make it; its picture (and the text taken out of it) elsewhere */
        int recs = d3d11_draw_ui_records(i, l, x0, y0, x1, y1);
        ID3D11PixelShader* ps = recs ? g_d3d11.ps_layer : g_d3d11.ps_copy;
        float size[4] = { (float)l->w, (float)l->h, 0, 0 };

        if (recs < 2)
        {
            d3d11_quad(g_d3d11.ui[i].srv, ps, g_d3d11.linear, x0, y0, x1, y1, 0, 0, 1, 1, NULL, size);

            if (l->glyph_count > 0 && d3d11_upload_ui_text(i, l, l->dw * sx / l->w))
                d3d11_quad(g_d3d11.ui_text[i].srv, ps, g_d3d11.point, x0, y0, x1, y1, 0, 0, 1, 1, NULL, size);
        }
    }

    ID3D11ShaderResourceView* no_mask = NULL;
    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 6, 1, &no_mask);

    /* the game cursor, at the real mouse position and UI scale */
    if (c && d3d11_tex_alloc(&g_d3d11.cursor, c->w, c->h, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE))
    {
        if (g_d3d11.cursor_serial != c->serial)
        {
            d3d11_upload(&g_d3d11.cursor, c->pixels, c->w * 4);
            g_d3d11.cursor_serial = c->serial;
        }

        POINT pt;

        if (real_GetCursorPos(&pt) && real_ScreenToClient(g_ddraw.hwnd, &pt))
        {
            float k = sx * g_poqhd.ui_scale;
            float x0 = pt.x + c->ox * k, y0 = pt.y + c->oy * k;
            float x1 = x0 + c->w * k, y1 = y0 + c->h * k;

            /* from its records where they make it, its picture elsewhere */
            int recs = d3d11_draw_view_records(MAX_LAYERS, NULL, c->recs, c->w, c->h, x0, y0, x1, y1);
            float size[4] = { (float)c->w, (float)c->h, 0, 0 };

            if (recs < 2)
                d3d11_quad(g_d3d11.cursor.srv, recs ? g_d3d11.ps_layer : g_d3d11.ps_copy, g_d3d11.linear,
                    x0, y0, x1, y1, 0, 0, 1, 1, NULL, size);
        }
    }

    poqhd_ui_unlock();

    ID3D11DeviceContext_PSSetShaderResources(g_d3d11.ctx, 6, 1, &no_mask);
    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, NULL, NULL, 0xFFFFFFFF);
}

/* an overlay image at its pixel size; serial tells when it has to be uploaded again */
static void d3d11_draw_image(D3D11TEX* t, DWORD* serial, POQHD_IMAGE* img, float x, float y)
{
    if (!img || !d3d11_tex_alloc(t, img->w, img->h, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE))
        return;

    if (*serial != img->serial || t->w != img->w)
    {
        d3d11_upload(t, img->pixels, img->w * 4);
        *serial = img->serial;
    }

    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, g_d3d11.blend, NULL, 0xFFFFFFFF);
    d3d11_quad(t->srv, g_d3d11.ps_copy, g_d3d11.point, x, y, x + img->w, y + img->h, 0, 0, 1, 1, NULL, NULL);
    ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, NULL, NULL, 0xFFFFFFFF);
}

typedef struct
{
    DWORD* pixels;      /* RGBA */
    int w, h;
} D3D11SHOT;

static DWORD WINAPI d3d11_screenshot_save(LPVOID param)
{
    D3D11SHOT* s = param;
    char filename[MAX_PATH];
    char str_time[64];
    time_t t = time(NULL);

    CreateDirectoryA(g_config.screenshot_dir, NULL);
    strftime(str_time, sizeof(str_time), "%Y-%m-%d_%H-%M-%S", localtime(&t));

    for (int i = 0; i < 100; i++)
    {
        _snprintf(filename, sizeof(filename) - 1, i ? "%spoq_%s_%d.png" : "%spoq_%s.png",
            g_config.screenshot_dir, str_time, i);

        filename[sizeof(filename) - 1] = 0;

        if (!FILE_EXISTS(filename))
            break;
    }

    unsigned error = lodepng_encode32_file(filename, (unsigned char*)s->pixels, s->w, s->h);
    poqhd_log("screenshot: %s %s\n", filename, error ? lodepng_error_text(error) : "saved");

    free(s->pixels);
    free(s);
    return 0;
}

/* copies the finished backbuffer (display resolution) and saves it as PNG on another thread */
static void d3d11_capture()
{
    ID3D11Texture2D* bb = NULL;
    ID3D11Texture2D* staging = NULL;

    if (FAILED(IDXGISwapChain1_GetBuffer(g_d3d11.swapchain, 0, &IID_ID3D11Texture2D, (void**)&bb)))
        return;

    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(bb, &desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    D3D11_MAPPED_SUBRESOURCE m;

    if (SUCCEEDED(ID3D11Device_CreateTexture2D(g_d3d11.device, &desc, NULL, &staging)))
    {
        ID3D11DeviceContext_CopyResource(g_d3d11.ctx, (ID3D11Resource*)staging, (ID3D11Resource*)bb);

        D3D11SHOT* s = calloc(1, sizeof(*s));
        DWORD* px = malloc((size_t)desc.Width * desc.Height * 4);

        if (s && px && SUCCEEDED(ID3D11DeviceContext_Map(g_d3d11.ctx, (ID3D11Resource*)staging, 0, D3D11_MAP_READ, 0, &m)))
        {
            for (UINT y = 0; y < desc.Height; y++)
            {
                DWORD* src = (DWORD*)((BYTE*)m.pData + y * m.RowPitch);
                DWORD* dst = px + y * desc.Width;

                for (UINT x = 0; x < desc.Width; x++)
                    dst[x] = 0xFF000000 | (src[x] & 0x00FF00) | ((src[x] >> 16) & 0xFF) | ((src[x] & 0xFF) << 16);
            }

            ID3D11DeviceContext_Unmap(g_d3d11.ctx, (ID3D11Resource*)staging, 0);

            s->pixels = px;
            s->w = desc.Width;
            s->h = desc.Height;

            HANDLE thread = CreateThread(NULL, 0, d3d11_screenshot_save, s, 0, NULL);

            if (thread)
            {
                CloseHandle(thread);
                s = NULL;
                px = NULL;
            }
        }

        free(px);
        free(s);
        ID3D11Texture2D_Release(staging);
    }

    ID3D11Texture2D_Release(bb);
}

void d3d11_screenshot()
{
    InterlockedExchange(&g_d3d11.screenshot, TRUE);
    ReleaseSemaphore(g_ddraw.render.sem, 1, NULL);
}

static void d3d11_device_lost(HRESULT hr)
{
    poqhd_log("d3d11: device lost %08X (reason %08X), recreating\n", (unsigned)hr,
        g_d3d11.device ? (unsigned)ID3D11Device_GetDeviceRemovedReason(g_d3d11.device) : 0);

    d3d11_release();

    for (int i = 0; i < 20 && g_ddraw.render.run; i++)
    {
        if (d3d11_create())
            break;

        d3d11_release();
        Sleep(250);
    }

    InterlockedExchange(&g_ddraw.render.surface_updated, TRUE);
}

DWORD WINAPI d3d11_render_main(void)
{
    Sleep(250);

    /*
     * Wait until the swap chain can take a frame first, then for the game's next
     * frame: Present never blocks and always shows the newest game frame.
     */
    while (g_ddraw.render.run &&
        (!g_d3d11.frame_wait || WaitForSingleObject(g_d3d11.frame_wait, 100) != WAIT_FAILED) &&
        WaitForSingleObject(g_ddraw.render.sem, INFINITE) != WAIT_FAILED &&
        g_ddraw.render.run)
    {
        BOOL text_changed = FALSE;
        BOOL game_frame = FALSE;

        if (!g_d3d11.swapchain || !g_d3d11.rtv)
        {
            Sleep(50);
            continue;
        }


        EnterCriticalSection(&g_ddraw.cs);

        static int last_bpp;
        if (g_ddraw.primary && g_ddraw.primary->bpp != last_bpp)
        {
            last_bpp = g_ddraw.primary->bpp;
            poqhd_log("d3d11: primary %dx%d %dbpp, mode %dbpp\n", g_ddraw.primary->width, g_ddraw.primary->height, last_bpp, g_ddraw.bpp);
        }

        if (g_ddraw.primary &&
            g_ddraw.primary->bpp == g_ddraw.bpp &&
            g_ddraw.primary->width == g_ddraw.width &&
            g_ddraw.primary->height == g_ddraw.height &&
            g_d3d11.frame.w == (int)g_ddraw.width &&
            g_d3d11.frame.h == (int)g_ddraw.height &&
            g_d3d11.frame_bpp == g_ddraw.bpp)
        {
            if (InterlockedExchange(&g_ddraw.render.surface_updated, FALSE))
            {
                SURFACE* p = g_ddraw.primary;

                /*
                 * Triple buffered primary: the latest frame's slot is marked as
                 * being read and uploaded without the lock, the game meanwhile
                 * fills another slot. A single buffer is uploaded under the lock.
                 */
                if (p->slot_count > 0)
                {
                    p->slot_reading = p->slot_latest;
                    FRAMESRC f = { p->surface, p->pitch, p->bpp, p->gl, p->gl_valid, p->width, p->slot_hd[p->slot_latest] };
                    LeaveCriticalSection(&g_ddraw.cs);

                    text_changed = d3d11_upload_frame(&f);

                    /*
                     * Also when the primary was released meanwhile: its Release
                     * waits for this before it frees the slots.
                     */
                    EnterCriticalSection(&g_ddraw.cs);
                    p->slot_reading = -1;
                }
                else
                {
                    FRAMESRC f = { p->surface, p->pitch, p->bpp, p->gl, p->gl_valid, p->width, p->hd };
                    text_changed = d3d11_upload_frame(&f);
                }

                game_frame = TRUE;
            }

        }

        LeaveCriticalSection(&g_ddraw.cs);

        /*
         * Locked to the display, every present takes a refresh: while the game
         * delivers frames, only those are presented, so none is pushed back by
         * one in between (cursor, overlay); they wait for the next game frame.
         */
        static DWORD last_game_frame;

        if (game_frame)
            last_game_frame = GetTickCount();
        else if (poqhd_pacing_locked() && GetTickCount() - last_game_frame < 100)
            continue;

        if (text_changed && g_d3d11.text.tex)
        {
            DWORD* overlay = poqhd_text_overlay(g_d3d11.text.w, g_d3d11.text.h);

            if (overlay)
                d3d11_upload(&g_d3d11.text, overlay, g_d3d11.text.w * 4);
        }


        prof_begin();
        prof_mark(0, "start");

        static const float black[4] = { 0, 0, 0, 1 };
        D3D11_VIEWPORT vp = { 0, 0, (float)g_d3d11.bb_w, (float)g_d3d11.bb_h, 0, 1 };

        ID3D11DeviceContext_OMSetRenderTargets(g_d3d11.ctx, 1, &g_d3d11.rtv, NULL);
        ID3D11DeviceContext_ClearRenderTargetView(g_d3d11.ctx, g_d3d11.rtv, black);
        ID3D11DeviceContext_RSSetViewports(g_d3d11.ctx, 1, &vp);
        ID3D11DeviceContext_RSSetState(g_d3d11.ctx, g_d3d11.raster);
        ID3D11DeviceContext_IASetPrimitiveTopology(g_d3d11.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ID3D11DeviceContext_IASetInputLayout(g_d3d11.ctx, NULL);
        ID3D11DeviceContext_VSSetShader(g_d3d11.ctx, g_d3d11.vs, NULL, 0);
        ID3D11DeviceContext_VSSetConstantBuffers(g_d3d11.ctx, 0, 1, &g_d3d11.cb);
        ID3D11DeviceContext_PSSetConstantBuffers(g_d3d11.ctx, 0, 1, &g_d3d11.cb);
        ID3D11DeviceContext_OMSetBlendState(g_d3d11.ctx, NULL, NULL, 0xFFFFFFFF);
        prof_mark(1, "clear");

        BOOL video_frame = FALSE;

        if (d3d11_draw_video(&video_frame))
        {
            /* a video plays: nothing of the game is shown, the counter shows the video's frame rate */
            game_frame = video_frame;
        }
        else if (g_d3d11.frame.srv)
        {
            /*
             * Every square drawn from the records and no sides around the
             * frame: the game's own frame is not shown, nor lit.
             */
            BOOL k_ok = d3d11_light_k();
            BOOL sides = g_ddraw.render.viewport.x != 0 || g_ddraw.render.viewport.y != 0;
            BOOL records_only = g_d3d11.gpu_on && g_d3d11.gpu_all && !sides;
            ID3D11ShaderResourceView* world = records_only ? NULL : d3d11_light_pass(k_ok);
            prof_mark(2, "light");

            if (sides)
                d3d11_draw_ambient(world, g_ddraw.width, g_ddraw.height);

            prof_mark(3, "sides");

            if (!records_only)
                d3d11_draw_frame(world);

            prof_mark(4, "frame");
            {
#ifdef POQHD_DEV
                LARGE_INTEGER q0, q1, qf;
                static double sum;
                static int n;
                QueryPerformanceCounter(&q0);
#endif
                d3d11_draw_gpu();
#ifdef POQHD_DEV
                QueryPerformanceCounter(&q1);
                QueryPerformanceFrequency(&qf);
                sum += (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart;

                if (++n == 300)
                {
                    poqhd_log("gpu: draw calls %.2f ms a frame, waiting for the GPU included (cover depth %.2f; %d records, %d parts, %.1f frame pixels per pixel; "
                        "the atlas started over %d times)\n", sum / n, g_cover_ms / n, g_d3d11.hd_list.n,
                        g_batch_parts / n, g_batch_area / n / (g_ddraw.width * g_ddraw.height), g_atlas_resets);
                    g_cover_ms = 0;
                    g_atlas_resets = 0;
                    g_batch_parts = 0;
                    g_batch_area = 0;
                    sum = 0;
                    n = 0;
                }
#endif
            }
            prof_mark(8, "records");
            d3d11_draw_hdart();
            d3d11_draw_weather();
            d3d11_draw_text();
            d3d11_draw_ui();
            prof_mark(9, "ui");
        }

        float k = g_d3d11.bb_h / 1080.0f;
        POQHD_IMAGE* menu = poqhd_menu_image(k);

        d3d11_draw_image(&g_d3d11.fps, &g_d3d11.fps_serial, poqhd_fps_image(game_frame, k), 16 * k, 16 * k);

        if (menu)
        {
            d3d11_draw_image(&g_d3d11.menu, &g_d3d11.menu_serial, menu,
                (float)((g_d3d11.bb_w - menu->w) / 2), (float)((g_d3d11.bb_h - menu->h) / 2));
        }

        if (InterlockedExchange(&g_d3d11.screenshot, FALSE))
            d3d11_capture();

        prof_mark(10, "overlays");
        prof_end();

        g_d3d11.frame_no = (float)(((int)g_d3d11.frame_no + 1) & 1023);

        /*
         * frame_pacing: 1 = present at once and let a variable refresh display follow,
         * 2 (locked) = on vblank, each game frame stays up for the same number of refreshes.
         */
        HRESULT hr;

        if (g_poqhd.frame_pacing == 1 && g_d3d11.tearing && !g_config.vsync)
            hr = IDXGISwapChain1_Present(g_d3d11.swapchain, 0, DXGI_PRESENT_ALLOW_TEARING_);
        else
            hr = IDXGISwapChain1_Present(g_d3d11.swapchain, g_config.vsync || poqhd_pacing_locked() ? 1 : 0, 0);

        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        {
            d3d11_device_lost(hr);
        }
        else if (hr == DXGI_STATUS_OCCLUDED)
        {
            Sleep(10);
        }
        else if (!g_ddraw.primary)
        {
            /* Force redraw for GDI games (ClueFinders) */
            RedrawWindow(g_ddraw.hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN);
        }

        if (!g_ddraw.render.run)
            break;

    }

    return 0;
}
