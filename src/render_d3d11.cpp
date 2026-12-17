/*
 * PoqHD Direct3D 11 renderer.
 *
 * Presents through a DXGI flip-model swap chain, which lets a borderless
 * full screen window bypass the compositor (independent flip) the way an
 * exclusive mode used to, without its mode switches and alt-tab problems.
 *
 * Every frame is composed from:
 *   - the game frame (16 bit primary), upscaled with a cubic filter and
 *     optionally debanded (smooths the 565 steps of the engine's lighting),
 *   - redrawn menu pictures where the frame shows the originals (poqhd_hdart.c),
 *   - GPU drawing: the frame redrawn from its records (pictures, fills, text),
 *   - the UI windows and the cursor (poqhd_ui.c).
 *
 * C++ for its resources: D3D objects are held by com_ptr (poqhd_com.h).
 */
#include <math.h>
#include <windows.h>
#include <initguid.h>
#include <d3d11.h>
#include <dxgi1_5.h>     /* IDXGISwapChain2 (frame latency), IDXGIFactory5 (tearing) */
#include <stdio.h>
#include <time.h>
#include "render_d3d11.h"
/* built as C (src/lodepng.c): its C interface only */
#define LODEPNG_NO_COMPILE_CPP
extern "C" {
#include "lodepng.h"
}
#include "core.h"
#include "poqhd.h"
#include "poqhd_dwrite.h"
#include "poqhd_com.h"
#include <utility>

/* windows.h has them only for C; the same here (mixed types compare as in C) */
#ifndef max
#define max(a, b) (((a) > (b)) ? (a) : (b))
#endif
#ifndef min
#define min(a, b) (((a) < (b)) ? (a) : (b))
#endif

static void d3d11_layouts_free();

#define MAX_LAYERS POQHD_MAX_UI_LAYERS

typedef struct
{
    float dst[4];       /* x0, y0, x1, y1 in NDC */
    float uv[4];        /* u0, v0, u1, v1 */
    float p0[4];
    float p1[4];
    float p2[4];
    float p3[4];        /* ps_rec: x = its own light (kind * 16384 + value, as ps_batch's d.w) */
    float view[4];      /* ps_rec: frame -> back buffer scale, offset */
} D3D11CONSTANTS;

/* a texture and its view */
struct D3D11TEX
{
    com_ptr<ID3D11Texture2D> tex;
    com_ptr<ID3D11ShaderResourceView> srv;
    int w, h;

    void reset()
    {
        srv.reset();
        tex.reset();
        w = h = 0;
    }
};

/*
 * The renderer: everything it made on the device and for it. d3d11_release
 * destroys it whole and makes it anew (com_ptr, heap_array, win_handle let
 * go of what they hold, the device last: it is declared before the rest).
 */
struct D3D11RENDERER
{
    HWND hwnd;
    com_ptr<ID3D11Device> device;
    com_ptr<ID3D11DeviceContext> ctx;
    com_ptr<IDXGISwapChain1> swapchain;
    win_handle frame_wait;          /* signalled when the swap chain can take a frame without blocking */
    UINT sc_flags;                  /* swap chain flags, ResizeBuffers needs the same */
    BOOL tearing;                   /* frames can be presented immediately (variable refresh) */
    com_ptr<ID3D11RenderTargetView> rtv;
    int bb_w, bb_h;

    com_ptr<ID3D11VertexShader> vs;
    com_ptr<ID3D11PixelShader> ps_copy;
    com_ptr<ID3D11PixelShader> ps_world;
    com_ptr<ID3D11PixelShader> ps_light;
    com_ptr<ID3D11PixelShader> ps_solid;
    com_ptr<ID3D11PixelShader> ps_hdart;
    com_ptr<ID3D11PixelShader> ps_rec;
    com_ptr<ID3D11BlendState> blend_mul;        /* dst * src colour: window background darkening */
    com_ptr<ID3D11Buffer> cb;
    com_ptr<ID3D11SamplerState> point;
    com_ptr<ID3D11SamplerState> linear;
    com_ptr<ID3D11BlendState> blend;
    com_ptr<ID3D11RasterizerState> raster;

    D3D11TEX frame;                 /* the game's primary surface, dynamic */

    /* GPU light: unlit colour | light << 16 per pixel, and the lit frame at full precision */
    D3D11TEX gl;
    BOOL gl_on;
    com_ptr<ID3D11Texture2D> lit_tex;
    com_ptr<ID3D11ShaderResourceView> lit_srv;
    com_ptr<ID3D11RenderTargetView> lit_rtv;
    com_ptr<ID3D11Buffer> cb_k;

    int frame_bpp;

    D3D11TEX ui[MAX_LAYERS];
    void* ui_key[MAX_LAYERS];
    DWORD ui_serial[MAX_LAYERS];

    D3D11TEX cursor;
    DWORD cursor_serial;

    D3D11TEX fps;                   /* frame rate counter */
    DWORD fps_serial;
    D3D11TEX video;                 /* Media Foundation video frame, dynamic */
    DWORD video_serial;

    /* redrawn pictures: the original's pixels (R16_UINT) and the redrawn one, per art */
    D3D11TEX art_orig[POQHD_MAX_ART];
    D3D11TEX art_hd[POQHD_MAX_ART];
    D3D11TEX art_rgba[POQHD_MAX_ART]; /* the original as a picture (straight, its alpha levels if it has them), GPU drawing */
    LONG art_rgba_version[POQHD_MAX_ART];   /* of its pixels (POQHD_ART.version) */
    POQHD_ART_LIST hd_list;         /* on the frame shown */
    BYTE hd_draw[POQHD_MAX_ART_REC];  /* shown */

    /* GPU drawing: the frame's squares that the records reproduce (R8, 255 = yes) */
    D3D11TEX gpu_mask;
    BOOL gpu_on;
    heap_array<BYTE> gpu_tile;      /* per square: 255 drawn from the records, 0 the game's frame */
    heap_array<short> gpu_min;      /* per square: the last record covering all of it (those before are not drawn there) */
#ifdef POQHD_DEV
    heap_array<WORD> gpu_px;        /* the check: the frame redone from the records */
    heap_array<BYTE> gpu_st;        /* per pixel: 0 not drawn, 1 drawn, 2 drawn in a way not redone */
    heap_array<short> gpu_owner;    /* the record that drew it last */
    heap_array<BYTE> gpu_check;     /* per square, 255 where the redone frame is the game's */
#endif
    int gpu_w, gpu_h;
    float qp2[4];                   /* the next quad's p2 */
    float qp3[4];                   /* and p3 */
    float qview[4];                 /* and its view (d3d11_quad_view) */

    /* GPU drawing in one draw: the pictures in an atlas, the records as a buffer */
    com_ptr<ID3D11VertexShader> vs_rec;
    com_ptr<ID3D11PixelShader> ps_batch;
    com_ptr<ID3D11Texture2D> atlas;
    com_ptr<ID3D11ShaderResourceView> atlas_srv;
    com_ptr<ID3D11Buffer> recs;
    com_ptr<ID3D11ShaderResourceView> recs_srv;
    heap_array<float> rec_data;     /* 4 float4 per record */
    heap_array<BYTE> occ[POQHD_MAX_ART];    /* per picture: which 8x8 blocks have anything to show */

    /*
     * Covered pixels never shaded: the cover pass writes each record's number
     * (D16, back buffer size) where nothing shows through it; each record is
     * then drawn only where that is not above its own (early depth test).
     */
    com_ptr<ID3D11Texture2D> depth_tex;
    com_ptr<ID3D11DepthStencilView> dsv;
    int depth_w, depth_h;

    com_ptr<ID3D11DepthStencilState> ds_write;
    com_ptr<ID3D11DepthStencilState> ds_test;
    com_ptr<ID3D11DepthStencilState> ds_off;
    com_ptr<ID3D11BlendState> blend_none;   /* no colour written */
    com_ptr<ID3D11PixelShader> ps_cover;    /* the cover depth's records */
    D3D11TEX glyph_tex;             /* vector glyphs of the game's font (coverage), at the screen's resolution */
    D3D11TEX ui_mask[MAX_LAYERS + 1];   /* a UI window's squares drawn from its records (the last: the cursor's) */
    heap_array<BYTE> ui_tile;       /* a UI window's squares, as gpu_tile, gpu_min (one window at a time) */
    heap_array<short> ui_min;
    int ui_squares;
    com_ptr<ID3D11PixelShader> ps_layer;    /* a UI window's picture where it is not drawn from its records */
    BOOL depth_on;                  /* this frame's records are depth tested */
    BOOL cover_pass;                /* the batch draws the cover depth (d3d11_depth_cover) */

    /* weather particles */
    com_ptr<ID3D11VertexShader> vs_particle;
    com_ptr<ID3D11PixelShader> ps_particle;
    com_ptr<ID3D11Buffer> particles;
    com_ptr<ID3D11ShaderResourceView> particles_srv;
    heap_array<POQHD_PARTICLE> particle_copy;

    heap_array<DWORD> scratch;
    size_t scratch_size;

    float frame_no;
    LONG screenshot;
    BOOL gpu_all;                       /* every square drawn from the records */
    D3D11TEX grid_tex[2];               /* light grids (R8_UINT, a level per 4x4 pixels): the frame's, another view's */
    DWORD grid_id[2];
    BOOL frame_grid;                    /* the frame's is there (taken with its records) */
    BOOL k_ok;                          /* the light factors (cb_k) are there */
    BOOL grid_on;

    /*
     * The world's twin (poqhd.h): its strokes drawn as they come, twin_k
     * texels a pixel of its buffer; a part moved goes through twin_copy.
     */
    com_ptr<ID3D11Texture2D> twin, twin_copy;
    com_ptr<ID3D11RenderTargetView> twin_rtv;
    com_ptr<ID3D11ShaderResourceView> twin_srv;
    int twin_w, twin_h, twin_k;         /* its buffer's size */
    LONG twin_seq;                      /* the strokes drawn into it */
    BOOL twin_ok;                       /* it is its buffer's (from a START on) */
    BOOL twin_asked;                    /* one made anew asked for (strokes came for none) */
    heap_array<BYTE> twin_tile;         /* its squares: all drawn from the records */
    heap_array<short> twin_low;
    D3D11TEX twin_mask;
    D3D11TEX twin_pixels;               /* a stroke's pixels */
#ifdef POQHD_DEV
    heap_array<WORD> twin_px;           /* the check: the strokes redone at the buffer's size */
    heap_array<BYTE> twin_st;           /* per pixel as gpu_st: 1 known (| 16 blended by alpha), else not */
    heap_array<short> twin_owner;
#endif
};

/* made once, never destroyed (poqhd_com.h) */
static D3D11RENDERER& g_d3d11 = poqhd_static<D3D11RENDERER>();

#ifdef POQHD_DEV
/*
 * GPU time of the frame's steps (dev build): timestamps around them, read
 * back four frames later, averaged over 300 frames into the log.
 */
#define PROF_MARKS 12
#define PROF_RING 4

struct PROFQUERIES
{
    com_ptr<ID3D11Query> dj[PROF_RING];
    com_ptr<ID3D11Query> ts[PROF_RING][PROF_MARKS];
};

static PROFQUERIES& g_profq = poqhd_static<PROFQUERIES>();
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

    if (!g_prof_pending[s] || g_d3d11.ctx->GetData(g_profq.dj[s], &dj, sizeof(dj), 0) != S_OK)
        return;

    g_prof_pending[s] = FALSE;

    for (int i = 0; i < PROF_MARKS; i++)
    {
        if (g_prof_used[s][i] && g_d3d11.ctx->GetData(g_profq.ts[s][i], &ts[i], sizeof(UINT64), 0) != S_OK)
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

        size_t art_bytes;
        int papers, tombs;
        int arts = poqhd_art_used(&art_bytes, &papers, &tombs);

        poqhd_log("gpu time (ms, %dx%d):%s; total %.2f; redrawn %d of %d pack records; pictures %d of %d, %d MB; papers %d, %d gone\n", g_d3d11.bb_w,
            g_d3d11.bb_h, line, total, (int)(g_prof_hd / max(g_prof_frames, 1)), (int)(g_prof_pak / max(g_prof_frames, 1)), arts,
            POQHD_MAX_ART, (int)(art_bytes >> 20), papers, tombs);
        g_prof_hd = g_prof_pak = 0;
        memset(g_prof_sum, 0, sizeof(g_prof_sum));
        g_prof_frames = 0;
    }
}

static void prof_begin()
{
    int s = g_prof_slot;

    if (!g_profq.dj[s])
    {
        D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };

        if (FAILED(g_d3d11.device->CreateQuery(&qd, g_profq.dj[s].put())))
            return;

        qd.Query = D3D11_QUERY_TIMESTAMP;

        for (int i = 0; i < PROF_MARKS; i++)
            g_d3d11.device->CreateQuery(&qd, g_profq.ts[s][i].put());
    }

    prof_collect(s);

    if (g_prof_pending[s])
        g_prof_pending[s] = FALSE;    /* not ready after four frames: dropped */

    memset(g_prof_used[s], 0, sizeof(g_prof_used[s]));
    g_d3d11.ctx->Begin(g_profq.dj[s]);
}

static void prof_mark(int i, const char* name)
{
    int s = g_prof_slot;

    if (!g_profq.dj[s] || !g_profq.ts[s][i])
        return;

    g_prof_name[i] = name;
    g_prof_used[s][i] = TRUE;
    g_d3d11.ctx->End(g_profq.ts[s][i]);
}

static void prof_end()
{
    int s = g_prof_slot;

    if (!g_profq.dj[s])
        return;

    g_d3d11.ctx->End(g_profq.dj[s]);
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

/* the shaders (src/shaders.hlsl), compiled when the DLL is built */
#include "shaders.h"

static BOOL d3d11_tex_alloc(D3D11TEX* t, int w, int h, DXGI_FORMAT fmt, BOOL dynamic)
{
    if (t->tex && t->w == w && t->h == h)
        return TRUE;

    t->reset();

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

    if (FAILED(g_d3d11.device->CreateTexture2D(&desc, NULL, t->tex.put())) ||
        FAILED(g_d3d11.device->CreateShaderResourceView(t->tex, NULL, t->srv.put())))
    {
        t->reset();
        return FALSE;
    }

    t->w = w;
    t->h = h;
    return TRUE;
}

/* a dynamic resource mapped for the CPU, unmapped when this goes */
class d3d11_mapped
{
public:
    explicit d3d11_mapped(ID3D11Resource* r, D3D11_MAP how = D3D11_MAP_WRITE_DISCARD) : r_(r)
    {
        ok_ = r && SUCCEEDED(g_d3d11.ctx->Map(r, 0, how, 0, &m_));
    }

    ~d3d11_mapped()
    {
        if (ok_)
            g_d3d11.ctx->Unmap(r_, 0);
    }

    d3d11_mapped(const d3d11_mapped&) = delete;
    d3d11_mapped& operator=(const d3d11_mapped&) = delete;

    explicit operator bool() const { return ok_; }
    template <class T = BYTE> T* data() const { return static_cast<T*>(m_.pData); }
    template <class T = BYTE> T* row(int y) const { return (T*)((BYTE*)m_.pData + (size_t)y * m_.RowPitch); }
    int pitch() const { return (int)m_.RowPitch; }

private:
    ID3D11Resource* r_;
    D3D11_MAPPED_SUBRESOURCE m_;
    bool ok_;
};

/* bytes into a dynamic buffer */
static BOOL d3d11_write(ID3D11Resource* r, const void* src, size_t bytes)
{
    d3d11_mapped m(r);

    if (m)
        memcpy(m.data(), src, bytes);

    return !!m;
}

/* rows into a dynamic texture */
static BOOL d3d11_write_rows(ID3D11Resource* r, const void* src, size_t src_pitch, size_t row_bytes, int rows)
{
    d3d11_mapped m(r);

    for (int y = 0; m && y < rows; y++)
        memcpy(m.row(y), (const BYTE*)src + y * src_pitch, row_bytes);

    return !!m;
}

static DWORD* d3d11_scratch(size_t pixels)
{
    if (g_d3d11.scratch_size < pixels)
        g_d3d11.scratch_size = g_d3d11.scratch.alloc(pixels) ? pixels : 0;

    return g_d3d11.scratch;
}

#define D3D11_VS(name, out) SUCCEEDED(g_d3d11.device->CreateVertexShader(g_shader_##name, sizeof(g_shader_##name), NULL, out))
#define D3D11_PS(name, out) SUCCEEDED(g_d3d11.device->CreatePixelShader(g_shader_##name, sizeof(g_shader_##name), NULL, out))

static BOOL d3d11_create_shaders()
{
    BOOL ok = D3D11_VS(vs_main, g_d3d11.vs.put()) &&
        D3D11_PS(ps_copy, g_d3d11.ps_copy.put()) && D3D11_PS(ps_world, g_d3d11.ps_world.put()) &&
        D3D11_PS(ps_light, g_d3d11.ps_light.put()) &&
        D3D11_PS(ps_solid, g_d3d11.ps_solid.put()) && D3D11_PS(ps_hdart, g_d3d11.ps_hdart.put()) &&
        D3D11_PS(ps_rec, g_d3d11.ps_rec.put()) && D3D11_PS(ps_layer, g_d3d11.ps_layer.put());

    if (!ok)
    {
        poqhd_log("d3d11: creating the shaders failed\n");
        return FALSE;
    }

    /* weather particles; the renderer works without them */
    D3D11_VS(vs_particle, g_d3d11.vs_particle.put());
    D3D11_PS(ps_particle, g_d3d11.ps_particle.put());

    /* GPU drawing in one draw; without it record by record */
    D3D11_VS(vs_rec, g_d3d11.vs_rec.put());
    D3D11_PS(ps_batch, g_d3d11.ps_batch.put());
    D3D11_PS(ps_cover, g_d3d11.ps_cover.put());
    return TRUE;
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

    BOOL ok = SUCCEEDED(g_d3d11.device->CreateBuffer(&bd, NULL, g_d3d11.cb.put()));

    bd.ByteWidth = 18 * 16;
    ok = ok && SUCCEEDED(g_d3d11.device->CreateBuffer(&bd, NULL, g_d3d11.cb_k.put()));

    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    ok = ok && SUCCEEDED(g_d3d11.device->CreateSamplerState(&sd, g_d3d11.point.put()));

    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    ok = ok && SUCCEEDED(g_d3d11.device->CreateSamplerState(&sd, g_d3d11.linear.put()));

    ok = ok && SUCCEEDED(g_d3d11.device->CreateBlendState(&bld, g_d3d11.blend.put()));

    bld.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
    bld.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_COLOR;
    bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    ok = ok && SUCCEEDED(g_d3d11.device->CreateBlendState(&bld, g_d3d11.blend_mul.put()));
    ok = ok && SUCCEEDED(g_d3d11.device->CreateRasterizerState(&rd, g_d3d11.raster.put()));

    /* GPU drawing's depth: written by the cover pass, tested (not written) by the records */
    D3D11_DEPTH_STENCIL_DESC dd;
    memset(&dd, 0, sizeof(dd));
    dd.DepthEnable = TRUE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;

    /* (these may fail: GPU drawing goes without its cover depth then) */
    if (ok)
        g_d3d11.device->CreateDepthStencilState(&dd, g_d3d11.ds_write.put());

    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;

    if (ok)
        g_d3d11.device->CreateDepthStencilState(&dd, g_d3d11.ds_test.put());

    dd.DepthEnable = FALSE;

    if (ok)
        g_d3d11.device->CreateDepthStencilState(&dd, g_d3d11.ds_off.put());

    bld.RenderTarget[0].BlendEnable = FALSE;
    bld.RenderTarget[0].RenderTargetWriteMask = 0;

    if (ok)
        g_d3d11.device->CreateBlendState(&bld, g_d3d11.blend_none.put());

    return ok;
}

static BOOL d3d11_create_swapchain()
{
    com_ptr<IDXGIDevice1> dxgi_device;
    com_ptr<IDXGIAdapter> adapter;
    com_ptr<IDXGIFactory2> factory;
    BOOL ok = FALSE;

    if (SUCCEEDED(g_d3d11.device->QueryInterface(IID_IDXGIDevice1, dxgi_device.put_void())) &&
        SUCCEEDED(dxgi_device->GetAdapter(adapter.put())) &&
        SUCCEEDED(adapter->GetParent(IID_IDXGIFactory2, factory.put_void())))
    {
        DXGI_ADAPTER_DESC ad;

        if (SUCCEEDED(adapter->GetDesc(&ad)))
            poqhd_log("d3d11: adapter %ls\n", ad.Description);

        dxgi_device->SetMaximumFrameLatency(1);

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
        com_ptr<IDXGIFactory5> factory5;
        BOOL tearing = FALSE;

        if (SUCCEEDED(factory->QueryInterface(IID_IDXGIFactory5, factory5.put_void())) &&
            FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))))
        {
            tearing = FALSE;
        }

        if (tearing)
            desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        HRESULT hr = factory->CreateSwapChainForHwnd(g_d3d11.device, g_ddraw.hwnd, &desc, NULL, NULL, g_d3d11.swapchain.put());

        if (SUCCEEDED(hr))
        {
            /* the game handles alt+enter itself (or not at all) */
            factory->MakeWindowAssociation(g_ddraw.hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
            g_d3d11.bb_w = desc.Width;
            g_d3d11.bb_h = desc.Height;
            g_d3d11.sc_flags = desc.Flags;
            g_d3d11.tearing = tearing;
            poqhd_log("d3d11: variable refresh presentation %s\n", tearing ? "supported" : "not supported");
            ok = TRUE;

            com_ptr<IDXGISwapChain2> sc2;

            if (SUCCEEDED(g_d3d11.swapchain->QueryInterface(IID_IDXGISwapChain2, sc2.put_void())))
            {
                sc2->SetMaximumFrameLatency(1);
                g_d3d11.frame_wait = sc2->GetFrameLatencyWaitableObject();
            }
        }
        else
        {
            poqhd_log("d3d11: CreateSwapChainForHwnd failed %08X\n", (unsigned)hr);
        }
    }

    return ok;
}

static void d3d11_light_free()
{
    g_d3d11.gl.reset();
    g_d3d11.lit_rtv.reset();
    g_d3d11.lit_srv.reset();
    g_d3d11.lit_tex.reset();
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
        FAILED(g_d3d11.device->CreateTexture2D(&desc, NULL, g_d3d11.lit_tex.put())) ||
        FAILED(g_d3d11.device->CreateShaderResourceView(g_d3d11.lit_tex, NULL, g_d3d11.lit_srv.put())) ||
        FAILED(g_d3d11.device->CreateRenderTargetView(g_d3d11.lit_tex, NULL, g_d3d11.lit_rtv.put())))
    {
        poqhd_log("d3d11: GPU light resources failed\n");
        d3d11_light_free();
    }
}

/* (re)creates everything that depends on the display mode */
static BOOL d3d11_resize()
{
    g_d3d11.rtv.reset();
    g_d3d11.ctx->ClearState();

    if (g_d3d11.bb_w != (int)g_ddraw.render.width || g_d3d11.bb_h != (int)g_ddraw.render.height)
    {
        HRESULT hr = g_d3d11.swapchain->ResizeBuffers(0, g_ddraw.render.width, g_ddraw.render.height, DXGI_FORMAT_UNKNOWN,
            g_d3d11.sc_flags);

        if (FAILED(hr))
        {
            poqhd_log("d3d11: ResizeBuffers %dx%d failed %08X\n", g_ddraw.render.width, g_ddraw.render.height, (unsigned)hr);
            return FALSE;
        }

        g_d3d11.bb_w = g_ddraw.render.width;
        g_d3d11.bb_h = g_ddraw.render.height;
    }

    com_ptr<ID3D11Texture2D> bb;

    if (FAILED(g_d3d11.swapchain->GetBuffer(0, IID_ID3D11Texture2D, bb.put_void())))
        return FALSE;

    HRESULT hr = g_d3d11.device->CreateRenderTargetView(bb, NULL, g_d3d11.rtv.put());

    if (FAILED(hr))
        return FALSE;

    if (g_ddraw.bpp != 16 && g_ddraw.bpp != 32)
    {
        poqhd_log("d3d11: %d bpp is not supported\n", g_ddraw.bpp);
        return FALSE;
    }

    g_d3d11.frame_bpp = g_ddraw.bpp;

    /* nothing of the frame before is drawn (its records are of another size) */
    g_d3d11.frame.reset();
    g_d3d11.gpu_on = FALSE;
    g_d3d11.hd_list.n = 0;

    /* 16 bit frames sampled as they are (B5G6R5: every driver since Windows 8 has it) */
    DXGI_FORMAT fmt = g_ddraw.bpp == 16 ? DXGI_FORMAT_B5G6R5_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;

    if (!d3d11_tex_alloc(&g_d3d11.frame, g_ddraw.width, g_ddraw.height, fmt, TRUE))
    {
        poqhd_log("d3d11: frame texture %dx%d failed\n", g_ddraw.width, g_ddraw.height);
        return FALSE;
    }

    d3d11_light_free();

    if (g_ddraw.bpp == 32)
        d3d11_light_alloc(g_ddraw.width, g_ddraw.height);

    InterlockedExchange(&g_ddraw.render.surface_updated, TRUE);

    poqhd_log("d3d11: %dx%d %dbpp on %dx%d\n", g_ddraw.width, g_ddraw.height, g_ddraw.bpp, g_d3d11.bb_w, g_d3d11.bb_h);

    return TRUE;
}

BOOL d3d11_create()
{
    if (g_d3d11.device && g_d3d11.swapchain && g_d3d11.hwnd == g_ddraw.hwnd)
        return d3d11_resize();

    d3d11_release();

    /* the shaders are shader model 4.0: DirectX 10 class GPUs and later */
    static const D3D_FEATURE_LEVEL levels[] =
    {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };

    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        g_d3d11.device.put(), &level, g_d3d11.ctx.put());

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
    {
        g_d3d11.ctx->ClearState();
        g_d3d11.ctx->Flush();
    }

    /* what is kept outside the renderer, made for its device */
    d3d11_layouts_free();
    d3d11_atlas_reset();
#ifdef POQHD_DEV
    g_profq = PROFQUERIES();
#endif

    /* all of it let go, made anew; a screenshot asked for still to be taken */
    LONG screenshot = g_d3d11.screenshot;

    g_d3d11.~D3D11RENDERER();
    ::new (&g_d3d11) D3D11RENDERER();

    g_d3d11.screenshot = screenshot;
    return TRUE;
}

/* drawn into: rtv, w x h, its size standing for the back buffer's (d3d11_quad, the records' view), nothing blended */
static void d3d11_target(ID3D11RenderTargetView* rtv, int w, int h)
{
    D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };

    g_d3d11.bb_w = w;
    g_d3d11.bb_h = h;
    g_d3d11.ctx->OMSetRenderTargets(1, &rtv, NULL);
    g_d3d11.ctx->RSSetViewports(1, &vp);
    g_d3d11.ctx->OMSetBlendState(NULL, NULL, 0xFFFFFFFF);
}

/* what quads are drawn with (d3d11_quad), opaque */
static void d3d11_quad_state()
{
    g_d3d11.ctx->RSSetState(g_d3d11.raster);
    g_d3d11.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_d3d11.ctx->IASetInputLayout(NULL);
    g_d3d11.ctx->VSSetShader(g_d3d11.vs, NULL, 0);
    g_d3d11.ctx->VSSetConstantBuffers(0, 1, g_d3d11.cb.addr());
    g_d3d11.ctx->PSSetConstantBuffers(0, 1, g_d3d11.cb.addr());
    g_d3d11.ctx->OMSetBlendState(NULL, NULL, 0xFFFFFFFF);
}

/* the next quad's view (frame or picture pixels -> back buffer: scale, offset), for the shaders that place pixels by it */
static void d3d11_quad_view(float kx, float ky, float vx, float vy)
{
    g_d3d11.qview[0] = kx;
    g_d3d11.qview[1] = ky;
    g_d3d11.qview[2] = vx;
    g_d3d11.qview[3] = vy;
}

/* draws a textured quad; x/y in backbuffer pixels */
static void d3d11_quad(
    ID3D11ShaderResourceView* srv, ID3D11PixelShader* ps, ID3D11SamplerState* sampler,
    float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, const float* p0, const float* p1)
{
    D3D11CONSTANTS c = {};

    c.dst[0] = x0 / g_d3d11.bb_w * 2.0f - 1.0f;
    c.dst[1] = 1.0f - y0 / g_d3d11.bb_h * 2.0f;
    c.dst[2] = x1 / g_d3d11.bb_w * 2.0f - 1.0f;
    c.dst[3] = 1.0f - y1 / g_d3d11.bb_h * 2.0f;
    c.uv[0] = u0;
    c.uv[1] = v0;
    c.uv[2] = u1;
    c.uv[3] = v1;

    if (p0)
        memcpy(c.p0, p0, sizeof(c.p0));

    if (p1)
        memcpy(c.p1, p1, sizeof(c.p1));

    memcpy(c.p2, g_d3d11.qp2, sizeof(c.p2));
    memcpy(c.p3, g_d3d11.qp3, sizeof(c.p3));
    memcpy(c.view, g_d3d11.qview, sizeof(c.view));
    memset(g_d3d11.qp2, 0, sizeof(g_d3d11.qp2));
    memset(g_d3d11.qp3, 0, sizeof(g_d3d11.qp3));
    memset(g_d3d11.qview, 0, sizeof(g_d3d11.qview));

    if (!d3d11_write(g_d3d11.cb, &c, sizeof(c)))
        return;

    g_d3d11.ctx->PSSetShader(ps, NULL, 0);
    g_d3d11.ctx->PSSetShaderResources(0, 1, &srv);
    g_d3d11.ctx->PSSetSamplers(0, 1, &sampler);
    g_d3d11.ctx->Draw(4, 0);
}

static void d3d11_upload(D3D11TEX* t, const void* pixels, int pitch)
{
    g_d3d11.ctx->UpdateSubresource(t->tex, 0, NULL, pixels, pitch, 0);
}

/* the frame to upload: the primary's pixels and GPU light input, taken under g_ddraw.cs */
typedef struct
{
    BYTE* bits;
    int pitch;
    int bpp;
    DWORD* gl;
    BOOL gl_valid;
    int width, height;              /* taken with it (the mode may change while it is copied) */
    POQHD_ART_LIST* hd;             /* redrawn pictures on it */
} FRAMESRC;

/*
 * The redrawn pictures on the frame: which of them the frame still shows (a
 * sample of their pixels compared with the frame's).
 */
static void d3d11_hdart_frame(const FRAMESRC* f)
{
    g_d3d11.hd_list.n = 0;

    /* the menus only: in a game the UI windows are drawn as their own layers (poqhd_ui.c) */
    if (!f->hd || !f->hd->n || f->bpp != 32 || !g_d3d11.ps_hdart || !g_poqhd.menu)
        return;

    poqhd_art_list_copy(&g_d3d11.hd_list, f->hd);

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

                if (x < 0 || y < 0 || x >= f->width || y >= f->height || ox < 0 || oy < 0 || ox >= a->w || oy >= a->h)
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

        g_d3d11.hd_draw[i] = tested && same * 8 >= tested;
    }
}

/* ---- GPU drawing (poqhd_hdart.c): the frame drawn from its records where they reproduce it ---- */

#define GPU_SQUARE 16
#define GPU_SQUARES(n) (((n) + GPU_SQUARE - 1) / GPU_SQUARE)    /* squares across n pixels */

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
    LONG differ_mode[POQHD_REC_TWIN + 2];    /* by the record's mode; the last: lit (gl) */
    LONG sample;            /* the first different pixel */
    WORD* px;               /* the redo: its pixels, what they are (gpu_st), who drew them */
    BYTE* st;
    short* owner;
    BOOL keep;              /* drawn over what is there (the twin's strokes), not over nothing */
    BOOL twin;              /* the twin as redone is the one the records name */
} GPUJOB;

/* a scene pixel (unlit, 4) lit as the scene pass lights it */
static inline void gpu_scene_lit(WORD* px, BYTE* st, int p, int x, int y, const POQHD_LIGHTMAP* grid)
{
    px[p] = poqhd_light_pixel(px[p], poqhd_light_grid_level(grid, x, y), x, y);
    st[p] = 1 | (st[p] & 16);
}

static void gpu_redo_rows(void* ctx, int b, int e)
{
    GPUJOB* j = (GPUJOB *)ctx;
    const POQHD_ART_LIST* l = j->l;
    int W = j->W;
    BOOL lit_ok = j->lit_ok;
    const POQHD_LIGHTMAP* grid = j->grid;
    WORD* px = j->px;
    BYTE* st = j->st;
    short* owner = j->owner;

    if (!j->keep)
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

        /* the world's twin: as its strokes redone left it (the scene's: unlit until the scene is lit) */
        if (base == POQHD_REC_TWIN)
        {
            int tw = g_d3d11.twin_w, th = g_d3d11.twin_h;
            BOOL known = j->twin && (!lit || (r->light == POQHD_LIGHT_SCENE && grid));

            for (int y = y0; y < y1; y++)
            {
                for (int x = x0; x < x1; x++)
                {
                    int p = y * W + x, tx = x - r->dx, ty = y - r->dy;
                    BYTE s = known && tx >= 0 && ty >= 0 && tx < tw && ty < th ? g_d3d11.twin_st[ty * tw + tx] : 0;

                    if ((s & 15) == 1)
                    {
                        px[p] = g_d3d11.twin_px[ty * tw + tx];
                        st[p] = (lit ? 4 : 1) | (s & 16);
                    }
                    else
                        st[p] = 2;

                    owner[p] = (short)i;
                }
            }

            continue;
        }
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

                        if (pa && pa->orig && th->alpha == 16)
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
            (base == POQHD_REC_ALPHA && !a->alpha))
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

/* what the game drew: the frame (32 bit) or the twin's buffer (565) */
typedef struct
{
    const BYTE* bits;
    int pitch;
    BOOL rgb565;
} GAMEPIX;

static DWORD gpu_game_pixel(const GAMEPIX* g, int x, int y)
{
    return g->rgb565 ? rgb565_to_xrgb(*(const WORD*)(g->bits + y * g->pitch + x * 2)) : *(const DWORD*)(g->bits + y * g->pitch + x * 4);
}

/*
 * Found to differ: around the first difference, what the game drew and the
 * redo, side by side (<name>_<n>.bmp in the game folder, the first few)
 */
static void gpu_dump_difference(const char* name, int* dumped, const GAMEPIX* g, const WORD* px, const BYTE* st, int W, int H, int sx, int sy)
{
    enum { DW = 160, DH = 100 };

    if (*dumped >= 4)
        return;

    int x0 = min(max(sx - DW / 2, 0), max(W - DW, 0)), y0 = min(max(sy - DH / 2, 0), max(H - DH, 0));
    int w = min(DW, W), h = min(DH, H), ow = w * 2 + 4, stride = (ow * 3 + 3) & ~3;
    heap_array<BYTE> img;
    char path[MAX_PATH];

    if (!img.alloc_zero((size_t)stride * h))
        return;

    for (int y = 0; y < h; y++)
    {
        BYTE* o = img + (size_t)(h - 1 - y) * stride;    /* bottom-up */

        for (int x = 0; x < w; x++)
        {
            DWORD d = gpu_game_pixel(g, x0 + x, y0 + y);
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

    _snprintf(path, sizeof(path) - 1, "%s%s_%d.bmp", g_config.game_path, name, (*dumped)++);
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
        poqhd_log("gpu: %s_%d.bmp saved (%d,%d-%d,%d: the game's | redone, magenta where not redone)\n", name, *dumped - 1, x0, y0,
            x0 + w, y0 + h);
    }
}

static void gpu_compare_rows(void* ctx, int b, int e)
{
    GPUJOB* j = (GPUJOB *)ctx;
    const FRAMESRC* f = j->f;
    const POQHD_ART_LIST* l = j->l;
    int W = j->W, H = j->H, tw = j->tw;
    const WORD* px = j->px;
    const BYTE* st = j->st;
    const short* owner = j->owner;

    for (int ty = GPU_SQUARES(b); ty < GPU_SQUARES(e); ty++)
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
                        InterlockedIncrement(&j->differ_mode[(st[p] & 15) == 3 ? POQHD_REC_TWIN + 1 : l->r[owner[p]].mode & ~POQHD_REC_LIT]);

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

static const BYTE* d3d11_art_occ(int art, POQHD_ART* a);
static BOOL d3d11_art_solid(const BYTE* o, POQHD_ART* a, int dx, int dy, int x0, int y0, int x1, int y1);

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
    ID3D11ShaderResourceView* grid;    /* its light grid (d3d11_grid_upload), NULL: none */
    BOOL layer;                 /* a UI window: its key colour is see-through */
    BOOL offscreen;             /* into a texture of its own (no cover depth: that is the back buffer's size) */
} RECVIEW;

static RECVIEW g_view;

/* the world's twin as the records of l name it: their strokes drawn, none since */
static BOOL d3d11_twin_usable(const POQHD_ART_LIST* l)
{
    return l->twin && g_d3d11.twin_ok && g_d3d11.twin_seq == l->twin && g_d3d11.twin_srv && g_d3d11.vs_rec && g_d3d11.ps_batch;
}

static void d3d11_twin_apply(LONG seq);

/* the records l of W x H pixels, shown from vx, vy at kx, ky times their size; their squares */
static void d3d11_view_set(const POQHD_ART_LIST* l, int W, int H, BYTE* tile, short* low, ID3D11ShaderResourceView* mask,
    float kx, float ky, float vx, float vy)
{
    memset(&g_view, 0, sizeof(g_view));
    g_view.l = l;
    g_view.W = W;
    g_view.H = H;
    g_view.tw = GPU_SQUARES(W);
    g_view.th = GPU_SQUARES(H);
    g_view.tile = tile;
    g_view.low = low;
    g_view.mask = mask;
    g_view.kx = kx;
    g_view.ky = ky;
    g_view.vx = vx;
    g_view.vy = vy;
}

/* the frame's, of the size the squares were made for */
static void d3d11_view_frame()
{
    d3d11_view_set(&g_d3d11.hd_list, g_d3d11.gpu_w, g_d3d11.gpu_h, g_d3d11.gpu_tile, g_d3d11.gpu_min, g_d3d11.gpu_mask.srv,
        (float)g_ddraw.render.viewport.width / g_d3d11.gpu_w, (float)g_ddraw.render.viewport.height / g_d3d11.gpu_h,
        (float)g_ddraw.render.viewport.x, (float)g_ddraw.render.viewport.y);
    g_view.grid = g_d3d11.frame_grid ? g_d3d11.grid_tex[0].srv.get() : NULL;
}

/*
 * A record drawn with a redrawn picture's own outline (its alpha, not the
 * original's): the sprites' pack, and a redrawn picture of its own file (the
 * menus, drawn alone). Its edge is seen through where the original is solid:
 * it covers nothing for sure.
 */
static BOOL d3d11_own_outline(const POQHD_ART_REC* r, const POQHD_ART* a)
{
    return a && (r->mode & ~POQHD_REC_LIT) != POQHD_REC_ALPHA &&
        (a->pak_outline || (!a->pak && a->state == POQHD_ART_DECODED));
}

/*
 * The squares drawn from the records (255): all, but where a record shows
 * that the GPU can not draw as the game did (a way of drawing not known, a
 * picture not known or not all of it, a light not known); there the game's
 * frame is shown. And per square the last record covering all of it
 * (gpu_min): what is before it is not drawn there, and does not count.
 * Returns how many squares are drawn.
 */
static BOOL d3d11_text_ready();

static int d3d11_gpu_classify()
{
    const POQHD_ART_LIST* l = g_view.l;
    BOOL text = d3d11_text_ready();
    int tw = g_view.tw, th = g_view.th;
    BYTE* t = g_view.tile;
    short* low = g_view.low;
    BOOL grid = g_view.grid != NULL;
    int W = g_view.W, H = g_view.H;

    memset(t, 255, (size_t)tw * th);

    for (int s = 0; s < tw * th; s++)
        low[s] = -1;

    for (int i = l->n - 1; i >= 0; i--)
    {
        const POQHD_ART_REC* r = &l->r[i];
        int base = r->mode & ~POQHD_REC_LIT;
        int x0 = max((int)r->x0, 0), y0 = max((int)r->y0, 0), x1 = min((int)r->x1, W), y1 = min((int)r->y1, H);

        if (x1 <= x0 || y1 <= y0)
            continue;

        POQHD_ART* a = poqhd_rec_art(r);
        BOOL pic = base == POQHD_REC_KEYED || base == POQHD_REC_OPAQUE || base == POQHD_REC_HALF || base == POQHD_REC_LEVEL ||
            base == POQHD_REC_ALPHA;
        BOOL can = base == POQHD_REC_FILL || (base == POQHD_REC_TEXT && text) || (base == POQHD_REC_TWIN && d3d11_twin_usable(l)) ||
            (pic && a && r->x0 - r->dx >= 0 && r->y0 - r->dy >= 0 && r->x1 - r->dx <= a->w && r->y1 - r->dy <= a->h &&
            (base != POQHD_REC_ALPHA || a->alpha));

        /* lit: by its own light (a sprite's light blended in levels or by alpha is not drawn) */
        if (can && (r->mode & POQHD_REC_LIT))
            can = r->light && g_d3d11.k_ok && (r->light == POQHD_LIGHT_FIXED || grid) &&
                !(r->light != POQHD_LIGHT_SCENE && (base == POQHD_REC_LEVEL || base == POQHD_REC_ALPHA));

        /* what covers whole squares: fills, the twin, opaque paints, keyed pictures where they are solid */
        int covers = can && !d3d11_own_outline(r, a) &&
            (base == POQHD_REC_FILL || base == POQHD_REC_TWIN || base == POQHD_REC_OPAQUE || (base == POQHD_REC_KEYED && !r->flip)) ? base : -1;
        const BYTE* occ = covers == POQHD_REC_KEYED ? d3d11_art_occ(r->art, a) : NULL;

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
 * A light grid as a texture (R8_UINT, its size): the frame's (0, taken with
 * its records, drawn until the next) or another view's (1, drawn at once),
 * put in when it changed; NULL if there is none
 */
static ID3D11ShaderResourceView* d3d11_grid_upload(int which, DWORD id)
{
    D3D11TEX* t = &g_d3d11.grid_tex[which];

    if (g_d3d11.grid_id[which] == id && id && t->tex)
        return t->srv;

    const POQHD_LIGHTMAP* g = poqhd_light_grid(id);

    if (!g)
        return NULL;

    if (!t->tex || t->w != g->cols || t->h != g->rows)
    {
        t->reset();
        g_d3d11.grid_id[which] = 0;
    }

    if (t->tex || d3d11_tex_alloc(t, g->cols, g->rows, DXGI_FORMAT_R8_UINT, FALSE))
    {
        g_d3d11.ctx->UpdateSubresource(t->tex, 0, NULL, g->levels, g->cols, 0);
        g_d3d11.grid_id[which] = id;
    }

    poqhd_light_grid_done(g);
    return g_d3d11.grid_id[which] == id ? t->srv.get() : NULL;
}

/* the light factors of the levels (cb_k) for the frame's light pass and the lit records; FALSE if there are none */
static BOOL d3d11_light_k()
{
    float k[18][4];

    g_d3d11.k_ok = g_d3d11.cb_k && poqhd_light_factors(k) && d3d11_write(g_d3d11.cb_k, k, sizeof(k));
    return g_d3d11.k_ok;
}
/*
 * The squares drawn from the records into the square mask; the development
 * build also redoes the frame from the records and compares it with the
 * game's frame (f).
 */
static void d3d11_gpu_frame(const FRAMESRC* f)
{
    int W = f->width, H = f->height;
    int tw = GPU_SQUARES(W), th = GPU_SQUARES(H);

    g_d3d11.gpu_on = FALSE;

    /* no records (none taken, or what the frame shows is not known): the frame as it is */
    if (!poqhd_gpu_draw() || !f->hd || !f->hd->n || f->bpp != 32 || !g_d3d11.ps_rec)
        return;

    if (g_d3d11.gpu_w != W || g_d3d11.gpu_h != H)
    {
        g_d3d11.gpu_tile.alloc((size_t)tw * th);
        g_d3d11.gpu_min.alloc((size_t)tw * th);
#ifdef POQHD_DEV
        g_d3d11.gpu_check.alloc((size_t)tw * th);
        g_d3d11.gpu_px.alloc((size_t)W * H);
        g_d3d11.gpu_st.alloc((size_t)W * H);
        g_d3d11.gpu_owner.alloc((size_t)W * H);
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
        poqhd_art_list_copy(&g_d3d11.hd_list, f->hd);
        memset(g_d3d11.hd_draw, 0, sizeof(g_d3d11.hd_draw));
    }

#ifdef POQHD_DEV
    const POQHD_ART_LIST* l = &g_d3d11.hd_list;    /* the check */
#endif

    /* the world's twin as the frame shows it */
    d3d11_twin_apply(g_d3d11.hd_list.twin);

    /* the light its lit records are drawn with, as it is now */
    g_d3d11.frame_grid = d3d11_grid_upload(0, g_d3d11.hd_list.grid) != NULL;
    d3d11_light_k();
    d3d11_view_frame();

    int drawn = d3d11_gpu_classify();

    if (d3d11_write_rows(g_d3d11.gpu_mask.tex, g_d3d11.gpu_tile, tw, tw, th))
    {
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
    GPUJOB j = { f, l, lit_ok, W, H, tw, poqhd_light_grid(l->grid), { 0 }, { 0 }, -1, px, g_d3d11.gpu_st, owner, FALSE,
        d3d11_twin_usable(l) && g_d3d11.twin_px };

    core_parallel_for(H, gpu_redo_rows, &j);
    core_parallel_for(H, gpu_compare_rows, &j);
    poqhd_light_grid_done(j.grid);

    int ok = j.count[0], undrawn = j.count[1], other = j.count[2], differ = j.count[3];
    LONG* differ_mode = j.differ_mode;
    int sample_x = j.sample < 0 ? -1 : j.sample % W, sample_y = j.sample < 0 ? -1 : j.sample / W;
    int wrong = 0;

    for (int s = 0; s < tw * th; s++)
        wrong += g_d3d11.gpu_tile[s] == 255 && g_d3d11.gpu_check[s] != 255;

    static DWORD last_log;
    static int last_ok = -1;

    /* a frame much unlike the game's is logged at once (dev: single bad frames, e.g. after switching a setting) */
    static DWORD last_bad;
    BOOL bad = j.count[3] > 200 && GetTickCount() - last_bad > 500;

    if (bad)
        last_bad = GetTickCount();

    if ((GetTickCount() - last_log > 5000 && ok != last_ok) || bad)
    {
        last_log = GetTickCount();
        last_ok = ok;

        poqhd_log("gpu: %d of %d squares drawn from the records, %d of them unlike the game's frame\n", drawn, tw * th, wrong);
        /* lit records: with their own light (kind: scene, sprite, row, fixed), and without */
        int own[5] = { 0 };

        for (int i = 0; i < l->n; i++)
            if (l->r[i].mode & POQHD_REC_LIT)
                own[l->r[i].light <= 4 ? l->r[i].light : 0]++;

        poqhd_log("gpu: lit records %d scene, %d sprite, %d row, %d fixed, %d without their light; grid %s\n",
            own[1], own[2], own[3], own[4], own[0], j.grid ? "kept" : "none");

        poqhd_log("gpu: %d records, %d of %d squares drawn (%d%%); not drawn %d, not redone %d, different %d "
            "(keyed %d opaque %d half %d alpha %d level %d fill %d text %d twin %d lit %d)%s\n",
            l->n, ok, tw * th, ok * 100 / (tw * th), undrawn, other, differ, differ_mode[POQHD_REC_KEYED], differ_mode[POQHD_REC_OPAQUE],
            differ_mode[POQHD_REC_HALF], differ_mode[POQHD_REC_ALPHA], differ_mode[POQHD_REC_LEVEL], differ_mode[POQHD_REC_FILL],
            differ_mode[POQHD_REC_TEXT], differ_mode[POQHD_REC_TWIN], differ_mode[POQHD_REC_TWIN + 1],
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

            static int dumped;
            GAMEPIX g = { f->bits, f->pitch, FALSE };

            gpu_dump_difference("poqhd_diff", &dumped, &g, px, g_d3d11.gpu_st, W, H, sample_x, sample_y);
            poqhd_log("gpu: first difference at %d,%d: frame %06X, redone %04X by record %d (picture %08X mode %d at %d,%d)\n",
                sample_x, sample_y, (unsigned)(d & 0xFFFFFF), px[sample_y * W + sample_x], (int)owner[sample_y * W + sample_x],
                a ? (unsigned)a->hash : 0, r->mode, r->dx, r->dy);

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
                int n = qa && qa->alpha && v >= 0 && (q->mode & ~POQHD_REC_LIT) == POQHD_REC_ALPHA ?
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
        }
    }
#endif
}

/*
 * The original picture as RGBA (straight), with its alpha levels if it has
 * them (a picture with alpha is an entry of its own, drawn with them):
 * see-through pixels coloured like their neighbours. In the scratch buffer.
 */
static DWORD* d3d11_art_pixels(POQHD_ART* a)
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
            DWORD x = rgb565_to_xrgb(c);    /* as R8G8B8A8, the order of the redrawn pictures */

            rgba[i] = (a->alpha ? (DWORD)a->alpha[i] << 24 : 0xFF000000) | ((x & 0xFF) << 16) | (x & 0xFF00) | ((x >> 16) & 0xFF);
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

/* the same as a texture of its own (made again when the game changed its pixels) */
static D3D11TEX* d3d11_art_rgba(int art, POQHD_ART* a)
{
    D3D11TEX* t = &g_d3d11.art_rgba[art];
    LONG version = a->version;

    if (t->tex && g_d3d11.art_rgba_version[art] == version)
        return t;

    DWORD* rgba = d3d11_art_pixels(a);

    if (!rgba || !d3d11_tex_alloc(t, a->w, a->h, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE))
        return NULL;

    d3d11_upload(t, rgba, a->w * 4);
    g_d3d11.art_rgba_version[art] = version;
    return t;
}

/*
 * The picture entries the table let go (poqhd_art_dying): what was made of
 * them goes (their textures, their places in the atlas, where they show),
 * then they are handed back for other pictures.
 */
static void d3d11_art_forget()
{
    int arts[1024];
    int n = poqhd_art_dying(arts, 1024);

    for (int i = 0; i < n; i++)
    {
        int art = arts[i];

        g_d3d11.art_orig[art].reset();
        g_d3d11.art_hd[art].reset();
        g_d3d11.art_rgba[art].reset();
        g_d3d11.occ[art].reset();
        g_atlas.loc[art].gen = g_atlas.gen - 1;
        g_atlas.loc_hd[art].gen = g_atlas.gen - 1;
    }

    if (n)
        poqhd_art_release(arts, n);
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

/*
 * A w x h picture put into the atlas at l, pixel(x, y) its pixels, the edge
 * pixels repeated around it: the filter reads two pixels past the edge.
 * 1: put; 0: no memory; -1: the atlas has no room for it.
 */
template <class PIXEL>
static int d3d11_atlas_put(int w, int h, PIXEL pixel, ATLAS_LOC* l)
{
    int pw = w + 2 * ATLAS_PAD, ph = h + 2 * ATLAS_PAD, page, x, y;
    heap_array<DWORD> padded;

    if (!padded.alloc((size_t)pw * ph))
        return 0;

    if (!d3d11_atlas_room(w, h, &page, &x, &y))
        return -1;

    for (int j = 0; j < ph; j++)
    {
        int sy = min(max(j - ATLAS_PAD, 0), h - 1);

        for (int i = 0; i < pw; i++)
            padded[j * pw + i] = pixel(min(max(i - ATLAS_PAD, 0), w - 1), sy);
    }

    D3D11_BOX box = { (UINT)x, (UINT)y, 0, (UINT)(x + pw), (UINT)(y + ph), 1 };
    g_d3d11.ctx->UpdateSubresource(g_d3d11.atlas, (UINT)page, &box, padded, pw * 4, 0);

    l->gen = g_atlas.gen;
    l->page = (short)page;
    l->x = (short)(x + ATLAS_PAD);
    l->y = (short)(y + ATLAS_PAD);
    return 1;
}

/* the picture's place in the atlas, put in now if it is not; FALSE when it can not be */
static BOOL d3d11_atlas_get(int art, POQHD_ART* a, ATLAS_LOC* out)
{
    ATLAS_LOC* l = &g_atlas.loc[art];
    LONG version = a->version;

    if (l->gen != g_atlas.gen || l->version != version)
    {
        const DWORD* rgba = d3d11_art_pixels(a);

        if (!rgba || d3d11_atlas_put(a->w, a->h, [&](int x, int y) { return rgba[y * a->w + x]; }, l) <= 0)
            return FALSE;

        l->version = version;
    }

    *out = *l;
    return TRUE;
}

/*
 * A pixel the original shows with all eight around it shown (the picture's
 * edge counts as shown: what is beyond it is not drawn): a picture with its
 * own outline is solid there.
 */
static BOOL d3d11_art_inside(const POQHD_ART* a, int x, int y)
{
    for (int j = max(y - 1, 0); j <= min(y + 1, a->h - 1); j++)
        for (int i = max(x - 1, 0); i <= min(x + 1, a->w - 1); i++)
            if (a->orig[j * a->w + i] == 0xF81F)
                return FALSE;

    return TRUE;
}

/*
 * Which 8x8 blocks of a picture have anything to show (1; with alpha levels:
 * alpha above 0), and which are solid, nothing seen through them (2; with its
 * own outline, d3d11_art_inside: its redrawn edge may be seen through).
 */
static const BYTE* d3d11_art_occ(int art, POQHD_ART* a)
{
    static LONG occ_version[POQHD_MAX_ART];
    LONG version = a->version;

    if (g_d3d11.occ[art] && occ_version[art] == version)
        return g_d3d11.occ[art];

    g_d3d11.occ[art].reset();
    occ_version[art] = version;

    int bw = (a->w + 7) / 8, bh = (a->h + 7) / 8;
    heap_array<BYTE> o, n;    /* n: pixels shown, per block */

    if (!o.alloc_zero((size_t)bw * bh) || !n.alloc_zero((size_t)bw * bh))
        return NULL;

    for (int y = 0; y < a->h; y++)
    {
        for (int x = 0; x < a->w; x++)
        {
            int i = y * a->w + x;

            if (a->orig[i] != 0xF81F && (!a->alpha || a->alpha[i] == 255 || (a->alpha[i] && (n[(y / 8) * bw + x / 8] |= 0x80, 1))))
            {
                n[(y / 8) * bw + x / 8]++;

                if (a->pak_outline && !d3d11_art_inside(a, x, y))
                    n[(y / 8) * bw + x / 8] |= 0x80;
            }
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

    g_d3d11.occ[art] = std::move(o);
    return g_d3d11.occ[art];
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
static BOOL d3d11_art_shows(const BYTE* o, const POQHD_ART* a, int dx, int dy, int x0, int y0, int x1, int y1)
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
 * test of what it covers holds. The sprites' (pak_outline) have their own,
 * solid where the original is solid around (d3d11_art_inside), so what their
 * solid blocks cover is still covered. 1: there; 0: not (yet: it is asked
 * for); -1: the atlas has no room for it.
 */
static int d3d11_atlas_get_hd(int art, POQHD_ART* a, ATLAS_LOC* out, float* scale)
{
    ATLAS_LOC* l = &g_atlas.loc_hd[art];

    if (l->gen == g_atlas.gen && a->hd_w)
    {
        *out = *l;
        *scale = (float)a->hd_w / a->w;
        return 1;
    }

    if (a->state != POQHD_ART_DECODED)
    {
        if (a->state == POQHD_ART_STREAM)
            poqhd_art_hd_want(art);

        return 0;
    }

    int s = a->hd_w / a->w;
    const DWORD* hd = (const DWORD*)a->hd;

    if (s < 1)
        return 0;

    int got = d3d11_atlas_put(a->hd_w, a->hd_h, [&](int x, int y)
    {
        DWORD c = hd[y * a->hd_w + x], alpha;

        /* its own outline: the redrawn alpha, solid inside the original's (d3d11_art_occ's solid blocks) */
        if (a->pak_outline)
            alpha = d3d11_art_inside(a, x / s, y / s) ? 0xFF000000 : c & 0xFF000000;
        else
            alpha = a->orig[(y / s) * a->w + x / s] != 0xF81F ? 0xFF000000 : 0;

        return (c & 0x00FFFFFF) | alpha;
    }, l);

    if (got <= 0)
        return got;

    *out = *l;
    *scale = (float)s;
    poqhd_art_hd_drop(art);
    return 1;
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

    if (!g_d3d11.rec_data.alloc(bd.ByteWidth / sizeof(float)) ||
        FAILED(g_d3d11.device->CreateTexture2D(&td, NULL, g_d3d11.atlas.put())) ||
        FAILED(g_d3d11.device->CreateShaderResourceView(g_d3d11.atlas, &sd, g_d3d11.atlas_srv.put())) ||
        FAILED(g_d3d11.device->CreateBuffer(&bd, NULL, g_d3d11.recs.put())) ||
        FAILED(g_d3d11.device->CreateShaderResourceView(g_d3d11.recs, &bsd, g_d3d11.recs_srv.put())))
    {
        poqhd_log("d3d11: GPU drawing atlas failed\n");
        g_d3d11.atlas_srv.reset();
        g_d3d11.atlas.reset();
        g_d3d11.recs_srv.reset();
        g_d3d11.recs.reset();
        g_d3d11.vs_rec.reset();
        g_d3d11.rec_data.reset();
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

/* text can be drawn: the batch and the glyphs' texture are there (made the first time) */
static BOOL d3d11_text_ready()
{
    if (!g_d3d11.glyph_tex.tex && d3d11_tex_alloc(&g_d3d11.glyph_tex, GLYPH_TEX, GLYPH_TEX, DXGI_FORMAT_R8_UNORM, FALSE))
        d3d11_glyphs_reset();

    return d3d11_batch_init() && g_d3d11.glyph_tex.tex;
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

            D3D11_BOX box = { (UINT)g_glyphs.x + 1, (UINT)g_glyphs.y + 1, 0, (UINT)(g_glyphs.x + 1 + w), (UINT)(g_glyphs.y + 1 + gh), 1 };
            g_d3d11.ctx->UpdateSubresource(g_d3d11.glyph_tex.tex, 0, &box, cov, w, 0);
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

struct LAYOUT
{
    DWORD hash;
    int em8, n, glyphs;
    heap_array<WCHAR> text;
    heap_array<POQHD_DW_GLYPH> g;
    heap_array<float> cx;   /* where each character starts, n + 1 */

    void clear()
    {
        text.reset();
        g.reset();
        cx.reset();
        hash = 0;
        em8 = n = glyphs = 0;
    }
};

static LAYOUT g_layouts[LAYOUT_SLOTS];

static const LAYOUT* d3d11_layout(const WCHAR* text, int n, int em8)
{
    DWORD hash = 2166136261u ^ (DWORD)em8 * 40503u;

    for (int k = 0; k < n; k++)
        hash = (hash ^ text[k]) * 16777619u;

    LAYOUT* c = &g_layouts[hash & (LAYOUT_SLOTS - 1)];

    if (c->g && c->hash == hash && c->em8 == em8 && c->n == n && !memcmp(c->text, text, n * sizeof(WCHAR)))
        return c;

    c->clear();

    int max = 2 * n + 8;

    if (c->text.alloc(n) && c->g.alloc(max) && c->cx.alloc(n + 1) &&
        (c->glyphs = poqhd_dw_layout(text, n, em8 / 8.0f, c->g, max, c->cx)) >= 0)
    {
        memcpy(c->text, text, n * sizeof(WCHAR));
        c->hash = hash;
        c->em8 = em8;
        c->n = n;
        return c;
    }

    c->clear();
    return NULL;
}

static void d3d11_layouts_free()
{
    for (LAYOUT& l : g_layouts)
        l.clear();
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

/* draws the records gathered so far in one draw (in the cover pass: their depth) */
static void d3d11_batch_flush(int* n)
{
    if (!*n)
        return;

    D3D11CONSTANTS c = {};

    d3d11_batch_constants(&c);

    if (d3d11_write(g_d3d11.recs, g_d3d11.rec_data, (size_t)*n * 64))
    {
        if (d3d11_write(g_d3d11.cb, &c, sizeof(c)))
        {
            ID3D11ShaderResourceView* none = NULL;

            g_d3d11.ctx->VSSetShader(g_d3d11.vs_rec, NULL, 0);
            g_d3d11.ctx->VSSetShaderResources(8, 1, g_d3d11.recs_srv.addr());
            g_d3d11.ctx->PSSetShader(g_d3d11.cover_pass ? g_d3d11.ps_cover : g_d3d11.ps_batch, NULL, 0);
            g_d3d11.ctx->PSSetShaderResources(7, 1, g_d3d11.atlas_srv.addr());
            g_d3d11.ctx->PSSetSamplers(0, 1, g_d3d11.linear.addr());
            g_d3d11.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

            if (g_d3d11.depth_on)
                g_d3d11.ctx->OMSetDepthStencilState(g_d3d11.ds_test, 0);

            g_d3d11.ctx->Draw(*n * 6, 0);

            if (g_d3d11.depth_on)
                g_d3d11.ctx->OMSetDepthStencilState(g_d3d11.ds_off, 0);
            g_d3d11.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            g_d3d11.ctx->VSSetShaderResources(8, 1, &none);
            g_d3d11.ctx->VSSetShader(g_d3d11.vs, NULL, 0);
        }
    }

    *n = 0;
}

/* a lit record's own light for the shaders (kind * 16384 + value), 0: none known */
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
            if (!g_d3d11.cover_pass)
            {
                g_batch_parts++;
                g_batch_area += (q[2] - q[0]) * (q[3] - q[1]);
            }
#endif
            sx = ex;
        }
    }
}

/*
 * The cover depth: each record drawn without anything showing through
 * (keyed and opaque pictures at full opacity, fills) leaves its number as the
 * depth of its pixels, in order, so the depth left is the last such record,
 * the one everything before it is covered by; the records then drawn with
 * the depth test skip what is covered. Leaving one out only draws more (what
 * is below is drawn and painted over again); one with nothing before it
 * where it is (the world's twin, first) is left out. FALSE: drawn without.
 */
static BOOL d3d11_depth_cover()
{
    const POQHD_ART_LIST* l = g_view.l;

    if (!g_d3d11.ps_cover || !g_d3d11.ds_write || !g_d3d11.ds_test || !g_d3d11.ds_off || !g_d3d11.blend_none)
        return FALSE;

    if (g_d3d11.depth_w != g_d3d11.bb_w || g_d3d11.depth_h != g_d3d11.bb_h)
    {
        g_d3d11.dsv.reset();
        g_d3d11.depth_tex.reset();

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

        if (FAILED(g_d3d11.device->CreateTexture2D(&desc, NULL, g_d3d11.depth_tex.put())) ||
            FAILED(g_d3d11.device->CreateDepthStencilView(g_d3d11.depth_tex, NULL, g_d3d11.dsv.put())))
        {
            g_d3d11.depth_tex.reset();
            g_d3d11.ps_cover = NULL;    /* not again */
            return FALSE;
        }

        g_d3d11.depth_w = g_d3d11.bb_w;
        g_d3d11.depth_h = g_d3d11.bb_h;
    }

    g_d3d11.ctx->ClearDepthStencilView(g_d3d11.dsv, D3D11_CLEAR_DEPTH, 0.0f, 0);
    g_d3d11.ctx->OMSetRenderTargets(1, g_d3d11.rtv.addr(), g_d3d11.dsv);
    g_d3d11.ctx->OMSetBlendState(g_d3d11.blend_none, NULL, 0xFFFFFFFF);
    g_d3d11.ctx->OMSetDepthStencilState(g_d3d11.ds_write, 0);    /* in order: the last stays */
    g_d3d11.cover_pass = TRUE;

    int n = 0;
    RECT before = { 0, 0, 0, 0 };    /* around the records before */

    for (int i = 0; i < l->n; i++)
    {
        const POQHD_ART_REC* r = &l->r[i];
        int base = r->mode & ~POQHD_REC_LIT;
        int x0 = max(r->x0, 0), y0 = max(r->y0, 0), x1 = min(r->x1, g_view.W), y1 = min(r->y1, g_view.H);
        POQHD_ART* a = poqhd_rec_art(r);
        ATLAS_LOC loc = { 0 };
        BOOL twin = base == POQHD_REC_TWIN && d3d11_twin_usable(l);
        RECT me = { x0, y0, x1, y1 }, under;
        BOOL over = IntersectRect(&under, &me, &before);

        UnionRect(&before, &before, &me);    /* (an empty one adds nothing) */

        if (!over || (base != POQHD_REC_FILL && base != POQHD_REC_KEYED && base != POQHD_REC_OPAQUE && !twin) ||
            d3d11_own_outline(r, a) || (base != POQHD_REC_FILL && !twin && (!a || !d3d11_atlas_get(r->art, a, &loc))))
            continue;

        float rec[16] = { 0 };

        if (a)
        {
            rec[4] = r->dx; rec[5] = r->dy; rec[6] = (float)a->w; rec[7] = (float)a->h;
            rec[8] = loc.x; rec[9] = loc.y; rec[10] = 1; rec[11] = loc.page;
        }

        rec[13] = (base == POQHD_REC_FILL ? 2 : base == POQHD_REC_OPAQUE || twin ? 1 : 0) + (a ? r->flip * 64 : 0);
        rec[14] = (float)i;    /* its depth, as the records drawn after have it */
        d3d11_batch_put(i, rec, (float)x0, (float)y0, (float)x1, (float)y1, NULL, NULL, 0, 0, &n);
    }

    d3d11_batch_flush(&n);
    g_d3d11.cover_pass = FALSE;
    g_d3d11.ctx->OMSetBlendState(g_d3d11.blend, NULL, 0xFFFFFFFF);
    g_d3d11.ctx->OMSetDepthStencilState(g_d3d11.ds_off, 0);    /* the records drawn alone */
    return TRUE;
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

/* a record drawn with its pack picture's redrawn version: the world's pack not where drawn whole (ground tiles are redrawn as assembled ground), the UI's also there */
static BOOL d3d11_rec_wants_hd(const POQHD_ART_REC* r, const POQHD_ART* a)
{
    int base = r->mode & ~POQHD_REC_LIT;

    return a && a->pak && base != POQHD_REC_ALPHA && (base != POQHD_REC_OPAQUE || a->pak_opaque);
}

/*
 * The records of the view, at the screen's resolution, in its squares drawn
 * from them: in one draw from the atlas; a redrawn picture of its own file
 * and what does not fit the atlas on its own, in order.
 */
static void d3d11_draw_records()
{
    float vx = g_view.vx, vy = g_view.vy, kx = g_view.kx, ky = g_view.ky;
    float tint = g_poqhd.gpu_draw == 2 ? 16.0f : 0.0f;
    const POQHD_ART_LIST* l = g_view.l;
    BOOL batch = d3d11_batch_init();
    int n = 0;
    BOOL retried = FALSE;

    g_d3d11.ctx->OMSetBlendState(g_d3d11.blend, NULL, 0xFFFFFFFF);
    g_d3d11.ctx->PSSetShaderResources(6, 1, &g_view.mask);

    /* the light grid of the view for the records that carry their light (classify took it) */
    g_d3d11.ctx->PSSetConstantBuffers(1, 1, g_d3d11.cb_k.addr());
    g_d3d11.grid_on = g_view.grid != NULL;

    if (g_d3d11.grid_on)
        g_d3d11.ctx->PSSetShaderResources(11, 1, &g_view.grid);

    /* the font's glyphs (by their size on screen); when it filled up it starts over */
    BOOL text = d3d11_text_ready();

    if (text)
        g_d3d11.ctx->PSSetShaderResources(12, 1, g_d3d11.glyph_tex.srv.addr());

    /* the world's twin, where the records show it */
    BOOL twin = d3d11_twin_usable(l);

    if (twin)
        g_d3d11.ctx->PSSetShaderResources(9, 1, g_d3d11.twin_srv.addr());

#ifdef POQHD_DEV
    LARGE_INTEGER c0, c1, cf;
    QueryPerformanceCounter(&c0);
#endif
    g_d3d11.depth_on = batch && !g_view.offscreen && d3d11_depth_cover();
#ifdef POQHD_DEV
    QueryPerformanceCounter(&c1);
    QueryPerformanceFrequency(&cf);
    g_cover_ms += (double)(c1.QuadPart - c0.QuadPart) * 1000.0 / cf.QuadPart;
#endif
    /* the scene's only: a window's records are drawn after the scene's "records" mark */
    if (!g_view.layer && !g_view.offscreen)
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
            if (text)
                d3d11_text_draw(i, r, tint, &n);

            continue;
        }

        /* the world's twin, opaque */
        if (base == POQHD_REC_TWIN)
        {
            if (batch && twin)
            {
                float rec[16] = { 0, 0, 0, 0, (float)r->dx, (float)r->dy, (float)g_d3d11.twin_w, (float)g_d3d11.twin_h,
                    0, 0, (float)g_d3d11.twin_k, 0, 1, 1 + lit + tint + 1024, (float)i, d3d11_rec_light(r) };

                d3d11_batch_put(i, rec, fx0, fy0, fx1, fy1, NULL, NULL, 0, 0, &n);
            }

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
            ATLAS_LOC loc = { 0 }, hl;
            float hs = 1;
            BOOL want_hd = d3d11_rec_wants_hd(r, a);
            BOOL orig;
            int got;

            for (;;)
            {
                orig = !a || d3d11_atlas_get(r->art, a, &loc);
                got = orig && want_hd ? d3d11_atlas_get_hd(r->art, a, &hl, &hs) : 0;

                if ((orig && got >= 0) || retried)
                    break;

                /* the atlas is full: what is gathered is drawn, the atlas starts over (once a frame) */
                d3d11_batch_flush(&n);
                d3d11_atlas_reset();
                retried = TRUE;
#ifdef POQHD_DEV
                g_atlas_resets++;
#endif
            }

            if (!orig)
                goto alone;

            float rec[16];
            BOOL redrawn = got > 0;

#ifdef POQHD_DEV
            g_prof_hd += redrawn;
            g_prof_pak += a && a->pak;
#endif

            if (redrawn)
            {
                rec[4] = r->dx; rec[5] = r->dy; rec[6] = (float)a->w; rec[7] = (float)a->h;
                rec[8] = hl.x; rec[9] = hl.y; rec[10] = hs; rec[11] = hl.page;
                rec[13] = lit + tint + r->flip * 64 + (a->pak_outline ? 512 : 0);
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
            const BYTE* occ = a && base != POQHD_REC_OPAQUE && !r->flip ? d3d11_art_occ(r->art, a) : NULL;

            d3d11_batch_put(i, rec, fx0, fy0, fx1, fy1, occ, a, r->dx, r->dy, &n);
            continue;
        }

    alone:
        d3d11_batch_flush(&n);
        d3d11_quad_view(g_view.kx, g_view.ky, g_view.vx, g_view.vy);
        g_d3d11.qp3[0] = d3d11_rec_light(r);

        if (!a)
        {
            float p0[4] = { ((r->color >> 11) & 31) / 31.0f, ((r->color >> 5) & 63) / 63.0f, (r->color & 31) / 31.0f, 0 };
            float p1[4] = { 0, 0, 1, 2 + tint + lit };

            d3d11_quad(g_view.mask, g_d3d11.ps_rec, g_d3d11.linear,
                vx + fx0 * kx, vy + fy0 * ky, vx + fx1 * kx, vy + fy1 * ky, 0, 0, 1, 1, p0, p1);
            continue;
        }

        D3D11TEX* t = NULL;
        float kind = (base == POQHD_REC_OPAQUE ? 1 : 0) + lit;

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
        }
        else
        {
            t = d3d11_art_rgba(r->art, a);

            if (!t)
                continue;

            kind += 8;
        }

        float p0[4] = { (float)r->dx, (float)r->dy, (float)a->w, (float)a->h };
        float p1[4] = { 0, 0, alpha, kind + tint + r->flip * 64 };

        g_d3d11.qp2[0] = (float)t->w;
        g_d3d11.qp2[1] = (float)t->h;
        d3d11_quad(t->srv, g_d3d11.ps_rec, g_d3d11.linear,
            vx + fx0 * kx, vy + fy0 * ky, vx + fx1 * kx, vy + fy1 * ky, 0, 0, 1, 1, p0, p1);
    }

    d3d11_batch_flush(&n);

    ID3D11ShaderResourceView* none = NULL;
    g_d3d11.ctx->PSSetShaderResources(7, 1, &none);
    g_d3d11.ctx->PSSetShaderResources(9, 1, &none);
    g_d3d11.ctx->PSSetShaderResources(11, 1, &none);
    g_d3d11.ctx->PSSetShaderResources(12, 1, &none);
    g_d3d11.ctx->OMSetBlendState(NULL, NULL, 0xFFFFFFFF);

    if (g_d3d11.depth_on)
    {
        g_d3d11.ctx->OMSetRenderTargets(1, g_d3d11.rtv.addr(), NULL);
        g_d3d11.ctx->OMSetDepthStencilState(NULL, 0);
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
 * ---- the world's twin (poqhd.h) ----
 *
 * Its strokes drawn as they come: records as the frame's are (all its
 * squares drawn from them, no cover depth), twin_k times the buffer's size;
 * a part moved through twin_copy; pixels scaled up. Its scale is the redrawn
 * pictures' (hdart_pak_scale): the screen's pixels per game pixel, rounded
 * up, 2 to 4; when that changes it is scaled to it.
 */
static int d3d11_twin_scale(int w)
{
    float k = w ? (float)g_ddraw.render.viewport.width / w : 2.0f;
    int s = (int)ceilf(k - 0.05f);

    return s < 2 ? 2 : s > 4 ? 4 : s;
}

/* drawn into: the twin */
static void d3d11_twin_target()
{
    d3d11_target(g_d3d11.twin_rtv, g_d3d11.twin_w * g_d3d11.twin_k, g_d3d11.twin_h * g_d3d11.twin_k);
    d3d11_quad_state();
}

/* a twin of a w x h buffer, black, or the one there scaled to it (keep) */
static BOOL d3d11_twin_make(int w, int h, BOOL keep)
{
    int k = d3d11_twin_scale(w), tw = GPU_SQUARES(w), th = GPU_SQUARES(h);
    com_ptr<ID3D11Texture2D> tex, copy;
    com_ptr<ID3D11RenderTargetView> rtv;
    com_ptr<ID3D11ShaderResourceView> srv;
    D3D11_TEXTURE2D_DESC desc;

    memset(&desc, 0, sizeof(desc));
    desc.Width = w * k;
    desc.Height = h * k;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(g_d3d11.device->CreateTexture2D(&desc, NULL, tex.put())) ||
        FAILED(g_d3d11.device->CreateRenderTargetView(tex, NULL, rtv.put())) ||
        FAILED(g_d3d11.device->CreateShaderResourceView(tex, NULL, srv.put())))
    {
        poqhd_log("d3d11: the world's twin (%dx%d) could not be made\n", w * k, h * k);
        return FALSE;
    }

    desc.BindFlags = 0;

    if (FAILED(g_d3d11.device->CreateTexture2D(&desc, NULL, copy.put())) ||
        !g_d3d11.twin_tile.alloc((size_t)tw * th) || !g_d3d11.twin_low.alloc_zero((size_t)tw * th) ||
        !d3d11_tex_alloc(&g_d3d11.twin_mask, tw, th, DXGI_FORMAT_R8_UNORM, TRUE))
    {
        return FALSE;
    }

    memset(g_d3d11.twin_tile, 255, (size_t)tw * th);

    if (!d3d11_write_rows(g_d3d11.twin_mask.tex, g_d3d11.twin_tile, tw, tw, th))
        return FALSE;

    static const float black[4] = { 0, 0, 0, 1 };
    com_ptr<ID3D11ShaderResourceView> old = keep && g_d3d11.twin_ok ? std::move(g_d3d11.twin_srv) : com_ptr<ID3D11ShaderResourceView>();

    g_d3d11.ctx->ClearRenderTargetView(rtv, black);
    g_d3d11.twin = std::move(tex);
    g_d3d11.twin_copy = std::move(copy);
    g_d3d11.twin_rtv = std::move(rtv);
    g_d3d11.twin_srv = std::move(srv);
    g_d3d11.twin_w = w;
    g_d3d11.twin_h = h;
    g_d3d11.twin_k = k;

    if (old)
    {
        d3d11_twin_target();
        d3d11_quad(old, g_d3d11.ps_copy, g_d3d11.linear, 0, 0, (float)(w * k), (float)(h * k), 0, 0, 1, 1, NULL, NULL);
    }

#ifdef POQHD_DEV
    if (!keep && (!g_d3d11.twin_px.alloc((size_t)w * h) || !g_d3d11.twin_st.alloc((size_t)w * h) || !g_d3d11.twin_owner.alloc((size_t)w * h)))
        g_d3d11.twin_px.reset();
#endif
    poqhd_log("d3d11: the world's twin %dx%d (%dx)%s\n", w * k, h * k, k, old ? ", scaled" : "");
    return TRUE;
}

/*
 * The redrawn pictures a stroke's records draw, read: the stroke waits for
 * them (they were asked for when painted), at most TWIN_WAIT_MS; one still
 * not read is drawn as the original.
 */
#define TWIN_WAIT_MS 3000

#ifdef POQHD_DEV
static DWORD g_twin_waits, g_twin_wait_ms, g_twin_wait_max;    /* strokes that waited, how long in all, the longest */
#endif

/* the redrawn pictures l draws not read yet (asked for again if dropped since) */
static int d3d11_twin_unread(const POQHD_ART_LIST* l)
{
    int n = 0;

    for (int i = 0; i < l->n; i++)
    {
        const POQHD_ART_REC* r = &l->r[i];
        POQHD_ART* a = poqhd_rec_art(r);

        if (!d3d11_rec_wants_hd(r, a) || g_atlas.loc_hd[r->art].gen == g_atlas.gen)
            continue;

        if (a->state == POQHD_ART_STREAM)
            poqhd_art_hd_want(r->art);

        n += a->state == POQHD_ART_STREAM || a->state == POQHD_ART_LOADING;
    }

    return n;
}

static void d3d11_twin_wait(const POQHD_ART_LIST* l)
{
    DWORD start = GetTickCount(), ms = 0;
    int unread = d3d11_twin_unread(l);

    if (!unread)
        return;

    while (unread && (ms = GetTickCount() - start) <= TWIN_WAIT_MS)
    {
        Sleep(1);
        unread = d3d11_twin_unread(l);
    }

    if (unread)
        poqhd_log("d3d11: the world's twin drawn with %d pictures not read in %d ms\n", unread, TWIN_WAIT_MS);

#ifdef POQHD_DEV
    g_twin_waits++;
    g_twin_wait_ms += ms;
    g_twin_wait_max = max(g_twin_wait_max, ms);
#endif
}

/* the part r of the buffer from its part r moved by -dx, -dy, both within w x h; FALSE: none */
static BOOL d3d11_twin_move(RECT* r, int dx, int dy, int w, int h)
{
    r->left = max(r->left, max(dx, 0));
    r->top = max(r->top, max(dy, 0));
    r->right = min(r->right, min(w + dx, w));
    r->bottom = min(r->bottom, min(h + dy, h));
    return r->right > r->left && r->bottom > r->top;
}

static void d3d11_twin_stroke(const POQHD_TWIN_STROKE* s)
{
    int k = g_d3d11.twin_k;
    RECT r = s->r;

    switch (s->kind)
    {
    case POQHD_STROKE_RECORDS:
        d3d11_twin_wait(s->recs);
        d3d11_twin_target();
        d3d11_view_set(s->recs, g_d3d11.twin_w, g_d3d11.twin_h, g_d3d11.twin_tile, g_d3d11.twin_low, g_d3d11.twin_mask.srv,
            (float)k, (float)k, 0, 0);
        g_view.offscreen = TRUE;
        d3d11_draw_records();
        break;

    case POQHD_STROKE_COPY:
        if (d3d11_twin_move(&r, s->dx, s->dy, g_d3d11.twin_w, g_d3d11.twin_h))
        {
            D3D11_BOX b = { (UINT)((r.left - s->dx) * k), (UINT)((r.top - s->dy) * k), 0,
                (UINT)((r.right - s->dx) * k), (UINT)((r.bottom - s->dy) * k), 1 };

            /* through a texture of its own: a copy onto itself is undefined where it overlaps */
            g_d3d11.ctx->CopySubresourceRegion(g_d3d11.twin_copy, 0, b.left, b.top, 0, g_d3d11.twin, 0, &b);
            g_d3d11.ctx->CopySubresourceRegion(g_d3d11.twin, 0, r.left * k, r.top * k, 0, g_d3d11.twin_copy, 0, &b);
        }

        break;

    case POQHD_STROKE_PIXELS:
    {
        int w = r.right - r.left, h = r.bottom - r.top;
        DWORD* bgra = d3d11_scratch((size_t)w * h);

        if (!bgra || !d3d11_tex_alloc(&g_d3d11.twin_pixels, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE))
            break;

        for (int i = 0; i < w * h; i++)
            bgra[i] = 0xFF000000 | rgb565_to_xrgb(s->px[i]);

        d3d11_upload(&g_d3d11.twin_pixels, bgra, w * 4);
        d3d11_twin_target();
        d3d11_quad(g_d3d11.twin_pixels.srv, g_d3d11.ps_copy, g_d3d11.linear, (float)(r.left * k), (float)(r.top * k),
            (float)(r.right * k), (float)(r.bottom * k), 0, 0, 1, 1, NULL, NULL);
        break;
    }
    }
}

#ifdef POQHD_DEV
/*
 * The check (development build): the strokes redone on the CPU at the
 * buffer's size, as the frame's check redoes records, and compared with the
 * buffer as the game drew it (POQHD_STROKE_CHECK).
 */
static void d3d11_twin_compare(const POQHD_TWIN_STROKE* s)
{
    static DWORD last_log;
    static int checks, differing, dumped;
    int W = g_d3d11.twin_w, H = g_d3d11.twin_h, known = 0, differ = 0, first = -1;
    const WORD* px = g_d3d11.twin_px;
    const BYTE* st = g_d3d11.twin_st;

    for (int p = 0; p < W * H; p++)
    {
        if ((st[p] & 15) != 1)
            continue;

        known++;

        if (px[p] != s->px[p] && !((st[p] & 16) && gpu_near(px[p], s->px[p])))
        {
            differ++;
            first = first < 0 ? p : first;
        }
    }

    checks++;
    differing += differ > 0;

    if (differ)
    {
        GAMEPIX g = { (const BYTE*)s->px, W * 2, TRUE };

        gpu_dump_difference("poqhd_twin_diff", &dumped, &g, px, st, W, H, first % W, first / W);
    }

    if (GetTickCount() - last_log > 5000 || (differ && differing == 1))
    {
        char at[64] = "";

        if (first >= 0)
            _snprintf(at, sizeof(at) - 1, " (first at %d,%d: the buffer %04X, redone %04X)", first % W, first / W, s->px[first], px[first]);

        last_log = GetTickCount();
        poqhd_log("twin: %d checks, %d unlike the buffer; now %d of %d pixels redone, %d differ%s; %lu strokes waited for pictures, "
            "%lu ms in all, %lu at most\n", checks, differing, known, W * H, differ, at, g_twin_waits, g_twin_wait_ms, g_twin_wait_max);
    }
}

static void d3d11_twin_redo(const POQHD_TWIN_STROKE* s)
{
    int W = g_d3d11.twin_w, H = g_d3d11.twin_h;
    WORD* px = g_d3d11.twin_px;
    BYTE* st = g_d3d11.twin_st;
    RECT r = s->r;

    if (!px)
        return;

    switch (s->kind)
    {
    case POQHD_STROKE_START:
        memset(px, 0, (size_t)W * H * 2);
        memset(st, 1, (size_t)W * H);
        break;

    case POQHD_STROKE_RECORDS:
    {
        GPUJOB j = { NULL, s->recs, FALSE, W, H, GPU_SQUARES(W), NULL, { 0 }, { 0 }, -1, px, st, g_d3d11.twin_owner, TRUE, FALSE };

        core_parallel_for(H, gpu_redo_rows, &j);
        break;
    }

    case POQHD_STROKE_COPY:
        if (d3d11_twin_move(&r, s->dx, s->dy, W, H))
        {
            int w = r.right - r.left, h = r.bottom - r.top;

            /* rows moved down: from the last */
            for (int n = 0; n < h; n++)
            {
                int y = s->dy > 0 ? r.bottom - 1 - n : r.top + n;

                memmove(px + (size_t)y * W + r.left, px + (size_t)(y - s->dy) * W + r.left - s->dx, (size_t)w * 2);
                memmove(st + (size_t)y * W + r.left, st + (size_t)(y - s->dy) * W + r.left - s->dx, w);
            }
        }

        break;

    case POQHD_STROKE_PIXELS:
        for (int y = r.top; y < r.bottom; y++)
        {
            memcpy(px + (size_t)y * W + r.left, s->px + (size_t)(y - r.top) * (r.right - r.left), (size_t)(r.right - r.left) * 2);
            memset(st + (size_t)y * W + r.left, 1, r.right - r.left);
        }

        break;

    case POQHD_STROKE_CHECK:
        d3d11_twin_compare(s);
        break;
    }
}
#endif

/*
 * The twin as the strokes up to seq make it (none drawn after: the frames
 * come in order). Strokes for a twin there is none of (the device was lost,
 * it could not be made): one is asked for, made anew from the buffer.
 */
static void d3d11_twin_apply(LONG seq)
{
    BOOL rescale = g_d3d11.twin_ok && d3d11_twin_scale(g_d3d11.twin_w) != g_d3d11.twin_k;
    POQHD_TWIN_STROKE* s = seq > g_d3d11.twin_seq ? poqhd_twin_take(seq) : NULL;

    if (!s && !rescale)
        return;

    int bb_w = g_d3d11.bb_w, bb_h = g_d3d11.bb_h;

    if (rescale)
        g_d3d11.twin_ok = d3d11_twin_make(g_d3d11.twin_w, g_d3d11.twin_h, TRUE);    /* could not be: made anew (asked for) */

    while (s)
    {
        POQHD_TWIN_STROKE* next = s->next;

        if (s->kind == POQHD_STROKE_START)
        {
            g_d3d11.twin_ok = d3d11_twin_make(s->w, s->h, FALSE);
            g_d3d11.twin_asked = !g_d3d11.twin_ok;    /* could not be made: not asked for again */
        }
        else if (g_d3d11.twin_ok)
            d3d11_twin_stroke(s);
        else if (!g_d3d11.twin_asked)
        {
            poqhd_twin_lost();
            g_d3d11.twin_asked = TRUE;
        }

#ifdef POQHD_DEV
        if (g_d3d11.twin_ok)
            d3d11_twin_redo(s);
#endif
        g_d3d11.twin_seq = s->seq;
        poqhd_twin_free(s);
        s = next;
    }

    /* the back buffer drawn into again */
    d3d11_target(g_d3d11.rtv, bb_w, bb_h);
    memset(&g_view, 0, sizeof(g_view));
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

    poqhd_log("ui: a %dx%d %s, %d of %d squares drawn from its %d records\n", w, h, key ? "window" : "cursor", drawn, squares,
        recs ? recs->n : 0);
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

    int tw = GPU_SQUARES(w), th = GPU_SQUARES(h);
#ifdef POQHD_DEV
    /* the window's pictures with no redrawn version, for the UI pack */
    for (int i = 0; i < recs->n; i++)
    {
        POQHD_ART* qa = poqhd_rec_art(&recs->r[i]);

        if (qa && qa->state == POQHD_ART_ORIG && !qa->pak && qa->orig)
            poqhd_dev_save_seen(qa->hash, qa->orig, qa->w, qa->h);
    }
#endif

    if (g_d3d11.ui_squares < tw * th)
    {
        g_d3d11.ui_squares = g_d3d11.ui_tile.alloc((size_t)tw * th) && g_d3d11.ui_min.alloc((size_t)tw * th) ? tw * th : 0;

        if (!g_d3d11.ui_squares)
            return 0;
    }

    D3D11TEX* mask = &g_d3d11.ui_mask[slot];

    if (!d3d11_tex_alloc(mask, tw, th, DXGI_FORMAT_R8_UNORM, TRUE))
        return 0;

    d3d11_view_set(recs, w, h, g_d3d11.ui_tile, g_d3d11.ui_min, mask->srv, (x1 - x0) / w, (y1 - y0) / h, x0, y0);
    g_view.layer = TRUE;
    g_view.grid = d3d11_grid_upload(1, recs->grid);

    int drawn = d3d11_gpu_classify();

#ifdef POQHD_DEV
    if (!drawn)
        d3d11_ui_note(key, recs, w, h, 0, tw * th);
#endif

    if (!drawn || !d3d11_write_rows(mask->tex, g_view.tile, tw, tw, th))
        return 0;

#ifdef POQHD_DEV
    d3d11_ui_note(key, recs, w, h, drawn, tw * th);
#endif

    d3d11_draw_records();

    /* the window's picture goes where the records do not (its squares stay bound) */
    g_d3d11.ctx->OMSetBlendState(g_d3d11.blend, NULL, 0xFFFFFFFF);
    return drawn == tw * th ? 2 : 1;
}

/* copies the primary surface into the frame texture */
static void d3d11_upload_frame(const FRAMESRC* f)
{
    {
        d3d11_mapped m(g_d3d11.frame.tex);

        if (!m)
            return;

        for (int y = 0; y < f->height; y++)
            memcpy(m.data() + y * m.pitch(), f->bits + y * f->pitch, (size_t)f->width * (f->bpp / 8));
    }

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
        d3d11_write_rows(g_d3d11.gl.tex, f->gl, (size_t)f->width * 4, (size_t)f->width * 4, f->height))
    {
        g_d3d11.gl_on = TRUE;

#ifdef POQHD_DEV
        static DWORD last_log;

        if (GetTickCount() - last_log > 30000)
        {
            int lit = 0, n = 0;

            for (int i = 0; i < f->width * f->height; i += 7, n++)
                lit += (f->gl[i] >> 16) != LIGHT_NONE;

            poqhd_log("d3d11: GPU light active, %d%% of the frame\n", n ? lit * 100 / n : 0);
            last_log = GetTickCount();
        }
#endif
    }
}

/* lights the frame on the GPU when there is light input; returns the texture the world passes read */
static ID3D11ShaderResourceView* d3d11_light_pass(BOOL k_ok)
{
    if (!g_d3d11.gl_on || !g_d3d11.lit_rtv || !k_ok)
        return g_d3d11.frame.srv;

    D3D11_VIEWPORT lit_vp = { 0, 0, (float)g_ddraw.width, (float)g_ddraw.height, 0, 1 };
    D3D11_VIEWPORT bb_vp = { 0, 0, (float)g_d3d11.bb_w, (float)g_d3d11.bb_h, 0, 1 };
    ID3D11ShaderResourceView* none = NULL;

    g_d3d11.ctx->OMSetRenderTargets(1, g_d3d11.lit_rtv.addr(), NULL);
    g_d3d11.ctx->RSSetViewports(1, &lit_vp);
    g_d3d11.ctx->PSSetConstantBuffers(1, 1, g_d3d11.cb_k.addr());
    g_d3d11.ctx->PSSetShaderResources(1, 1, g_d3d11.gl.srv.addr());

    d3d11_quad(g_d3d11.frame.srv, g_d3d11.ps_light, g_d3d11.point,
        0, 0, (float)g_d3d11.bb_w, (float)g_d3d11.bb_h, 0, 0, 1, 1, NULL, NULL);

    g_d3d11.ctx->PSSetShaderResources(1, 1, &none);
    g_d3d11.ctx->OMSetRenderTargets(1, g_d3d11.rtv.addr(), NULL);
    g_d3d11.ctx->RSSetViewports(1, &bb_vp);

    return g_d3d11.lit_srv;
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
            g_d3d11.ctx->OMSetBlendState(g_d3d11.blend, NULL, 0xFFFFFFFF);
            blended = TRUE;
        }

        /* frame area of the quad: the painted part */
        float fx0 = r->x0, fy0 = r->y0, fx1 = r->x1, fy1 = r->y1;
        float p0[4] = { (float)r->dx, (float)r->dy, (float)a->w, (float)a->h };
        float p1[4] = { 0, 0, 0, g_d3d11.gpu_on ? 1.0f : 0.0f };
        ID3D11ShaderResourceView* views[2] = { o->srv, h->srv };

        g_d3d11.ctx->PSSetShaderResources(3, 2, views);
        d3d11_quad_view(kx, ky, vx, vy);
        d3d11_quad(g_d3d11.frame.srv, g_d3d11.ps_hdart, g_d3d11.linear,
            vx + fx0 * kx, vy + fy0 * ky, vx + fx1 * kx, vy + fy1 * ky, 0, 0, 1, 1, p0, p1);
    }

    if (blended)
    {
        ID3D11ShaderResourceView* none[2] = { NULL, NULL };
        g_d3d11.ctx->PSSetShaderResources(3, 2, none);
        g_d3d11.ctx->OMSetBlendState(NULL, NULL, 0xFFFFFFFF);
    }
}

static void d3d11_draw_frame(ID3D11ShaderResourceView* src)
{
    float x0 = (float)g_ddraw.render.viewport.x;
    float y0 = (float)g_ddraw.render.viewport.y;
    float x1 = x0 + g_ddraw.render.viewport.width;
    float y1 = y0 + g_ddraw.render.viewport.height;

    BOOL scaled = g_ddraw.render.viewport.width != g_ddraw.width || g_ddraw.render.viewport.height != g_ddraw.height;

    float filter = scaled ? (float)g_config.filter : FILTER_NEAREST;    /* ps_world's filter is FILTER_* */

    /* the deband radius (outer ring) is given for a 1080p frame and scales with it */
    float deband = g_poqhd.deband > 0 ? g_poqhd.deband * g_ddraw.height / 1080.0f : 0.0f;

    BOOL gpu = g_d3d11.gpu_on && g_d3d11.gpu_mask.srv;
    float p0[4] = { filter, deband, g_d3d11.frame_no, gpu ? 1.0f : 0.0f };
    float p1[4] = { (float)g_ddraw.width, (float)g_ddraw.height, 1.0f / g_ddraw.width, 1.0f / g_ddraw.height };

    if (gpu)
    {
        g_d3d11.ctx->PSSetShaderResources(6, 1, g_d3d11.gpu_mask.srv.addr());
        d3d11_quad_view((x1 - x0) / g_d3d11.gpu_w, (y1 - y0) / g_d3d11.gpu_h, x0, y0);
    }

    d3d11_quad(src, g_d3d11.ps_world, g_d3d11.linear, x0, y0, x1, y1, 0, 0, 1, 1, p0, p1);
}

/* rain and snow of the frame on screen, over the world (poqhd_weather.c) */
static void d3d11_draw_weather()
{
    if (!g_d3d11.vs_particle || !g_d3d11.ps_particle || !g_poqhd.weather_hd)
        return;

    if (!g_d3d11.particle_copy)
        g_d3d11.particle_copy.alloc(POQHD_MAX_PARTICLES);

    int n = g_d3d11.particle_copy ? poqhd_weather_particles(g_d3d11.particle_copy, POQHD_MAX_PARTICLES) : 0;

    if (n <= 0)
        return;

    if (!g_d3d11.particles)
    {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = POQHD_MAX_PARTICLES * sizeof(POQHD_PARTICLE);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        D3D11_SHADER_RESOURCE_VIEW_DESC sd;
        memset(&sd, 0, sizeof(sd));
        sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.FirstElement = 0;
        sd.Buffer.NumElements = POQHD_MAX_PARTICLES * 3;

        if (FAILED(g_d3d11.device->CreateBuffer(&bd, NULL, g_d3d11.particles.put())) ||
            FAILED(g_d3d11.device->CreateShaderResourceView(g_d3d11.particles, &sd, g_d3d11.particles_srv.put())))
        {
            poqhd_log("d3d11: particle buffer failed\n");
            g_d3d11.particles.reset();
            g_d3d11.vs_particle.reset();
            return;
        }
    }

    /* logical game pixels -> backbuffer pixels, as the world frame is placed */
    D3D11CONSTANTS c = {};

    c.dst[0] = (float)g_ddraw.render.viewport.width / g_ddraw.width;
    c.dst[1] = (float)g_ddraw.render.viewport.height / g_ddraw.height;
    c.dst[2] = (float)g_ddraw.render.viewport.x;
    c.dst[3] = (float)g_ddraw.render.viewport.y;
    c.p0[0] = (float)g_d3d11.bb_w;
    c.p0[1] = (float)g_d3d11.bb_h;

    if (!d3d11_write(g_d3d11.particles, g_d3d11.particle_copy, n * sizeof(POQHD_PARTICLE)) ||
        !d3d11_write(g_d3d11.cb, &c, sizeof(c)))
    {
        return;
    }

    ID3D11ShaderResourceView* none = NULL;

    g_d3d11.ctx->OMSetBlendState(g_d3d11.blend, NULL, 0xFFFFFFFF);
    g_d3d11.ctx->VSSetShader(g_d3d11.vs_particle, NULL, 0);
    g_d3d11.ctx->VSSetShaderResources(2, 1, g_d3d11.particles_srv.addr());
    g_d3d11.ctx->PSSetShader(g_d3d11.ps_particle, NULL, 0);
    g_d3d11.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    g_d3d11.ctx->Draw(n * 6, 0);

    g_d3d11.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_d3d11.ctx->VSSetShaderResources(2, 1, &none);
    g_d3d11.ctx->VSSetShader(g_d3d11.vs, NULL, 0);
    g_d3d11.ctx->OMSetBlendState(NULL, NULL, 0xFFFFFFFF);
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

    if (serial != g_d3d11.video_serial)
    {
        d3d11_mapped m(g_d3d11.video.tex);

        if (m)
        {
            poqhd_mf_frame_lock();

            /* the frame may have been replaced by one of another size meanwhile */
            if (poqhd_mf_frame(&pixels, &w, &h, &serial) && w == g_d3d11.video.w && h == g_d3d11.video.h)
            {
                for (int y = 0; y < h; y++)
                    memcpy(m.row(y), pixels + (size_t)y * w, (size_t)w * 4);

                g_d3d11.video_serial = serial;
                *new_frame = TRUE;
            }

            poqhd_mf_frame_unlock();
        }
    }

    /* fit the display, keeping the aspect ratio */
    float k = min((float)g_d3d11.bb_w / w, (float)g_d3d11.bb_h / h);
    float dw = w * k, dh = h * k;
    float x0 = (g_d3d11.bb_w - dw) / 2, y0 = (g_d3d11.bb_h - dh) / 2;

    float p0[4] = { (float)g_config.filter, 0, g_d3d11.frame_no, 0 };
    float p1[4] = { (float)w, (float)h, 1.0f / w, 1.0f / h };

    /* black bars around the picture, like a film */
    d3d11_quad(g_d3d11.video.srv, g_d3d11.ps_world, g_d3d11.linear, x0, y0, x0 + dw, y0 + dh, 0, 0, 1, 1, p0, p1);
    return TRUE;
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
        dst[i] = l->pixels[i] == 0xF81F ? 0 : 0xFF000000 | rgb565_to_xrgb(l->pixels[i]);

    d3d11_upload(t, dst, l->w * 4);
    g_d3d11.ui_key[slot] = l->key;
    g_d3d11.ui_serial[slot] = l->serial;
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

    g_d3d11.ctx->OMSetBlendState(g_d3d11.blend, NULL, 0xFFFFFFFF);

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

            g_d3d11.ctx->OMSetBlendState(g_d3d11.blend_mul, NULL, 0xFFFFFFFF);

            for (int k = 0; k < l->dim_count; k++)
            {
                RECT* r = &l->dims[k];
                d3d11_quad(NULL, g_d3d11.ps_solid, g_d3d11.point,
                    x0 + r->left * kx, y0 + r->top * ky, x0 + r->right * kx, y0 + r->bottom * ky, 0, 0, 1, 1, p0, NULL);
            }

            g_d3d11.ctx->OMSetBlendState(g_d3d11.blend, NULL, 0xFFFFFFFF);
        }

        /* from its records where they make it; its picture (and the text taken out of it) elsewhere */
        int recs = d3d11_draw_view_records(i, l->key, l->recs, l->w, l->h, x0, y0, x1, y1);
        ID3D11PixelShader* ps = recs ? g_d3d11.ps_layer : g_d3d11.ps_copy;

        if (recs < 2)
        {
            d3d11_quad_view((x1 - x0) / l->w, (y1 - y0) / l->h, x0, y0);
            d3d11_quad(g_d3d11.ui[i].srv, ps, g_d3d11.linear, x0, y0, x1, y1, 0, 0, 1, 1, NULL, NULL);
        }
    }

    ID3D11ShaderResourceView* no_mask = NULL;
    g_d3d11.ctx->PSSetShaderResources(6, 1, &no_mask);

    /* the game cursor, at the real mouse position and UI scale */
    if (c && d3d11_tex_alloc(&g_d3d11.cursor, c->w, c->h, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE))
    {
        if (g_d3d11.cursor_serial != c->serial)
        {
            d3d11_upload(&g_d3d11.cursor, c->pixels, c->w * 4);
            g_d3d11.cursor_serial = c->serial;
        }

        POINT pt;

        if (GetCursorPos(&pt) && ScreenToClient(g_ddraw.hwnd, &pt))    /* the real ones: ddraw's own calls are not hooked */
        {
            float k = sx * poqhd_ui_scale_now();
            float x0 = pt.x + c->ox * k, y0 = pt.y + c->oy * k;
            float x1 = x0 + c->w * k, y1 = y0 + c->h * k;

            /* from its records where they make it, its picture elsewhere */
            int recs = d3d11_draw_view_records(MAX_LAYERS, NULL, c->recs, c->w, c->h, x0, y0, x1, y1);

            if (recs < 2)
            {
                d3d11_quad_view(k, k, x0, y0);
                d3d11_quad(g_d3d11.cursor.srv, recs ? g_d3d11.ps_layer : g_d3d11.ps_copy, g_d3d11.linear,
                    x0, y0, x1, y1, 0, 0, 1, 1, NULL, NULL);
            }
        }
    }

    poqhd_ui_unlock();

    g_d3d11.ctx->PSSetShaderResources(6, 1, &no_mask);
    g_d3d11.ctx->OMSetBlendState(NULL, NULL, 0xFFFFFFFF);
}

/* an overlay image at its pixel size; serial tells when it has to be uploaded again */
static void d3d11_draw_image(D3D11TEX* t, DWORD* serial, POQHD_IMAGE* img, float x, float y)
{
    BOOL fresh = img && (!t->tex || t->w != img->w || t->h != img->h);

    if (!img || !d3d11_tex_alloc(t, img->w, img->h, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE))
        return;

    if (fresh || *serial != img->serial)
    {
        d3d11_upload(t, img->pixels, img->w * 4);
        *serial = img->serial;
    }

    g_d3d11.ctx->OMSetBlendState(g_d3d11.blend, NULL, 0xFFFFFFFF);
    d3d11_quad(t->srv, g_d3d11.ps_copy, g_d3d11.point, x, y, x + img->w, y + img->h, 0, 0, 1, 1, NULL, NULL);
    g_d3d11.ctx->OMSetBlendState(NULL, NULL, 0xFFFFFFFF);
}

typedef struct
{
    DWORD* pixels;      /* RGBA */
    int w, h;
} D3D11SHOT;

static DWORD WINAPI d3d11_screenshot_save(LPVOID param)
{
    D3D11SHOT* s = (D3D11SHOT*)param;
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

        if (GetFileAttributesA(filename) == INVALID_FILE_ATTRIBUTES)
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
    com_ptr<ID3D11Texture2D> bb, staging;

    if (FAILED(g_d3d11.swapchain->GetBuffer(0, IID_ID3D11Texture2D, bb.put_void())))
        return;

    D3D11_TEXTURE2D_DESC desc;
    bb->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    if (FAILED(g_d3d11.device->CreateTexture2D(&desc, NULL, staging.put())))
        return;

    g_d3d11.ctx->CopyResource(staging, bb);

    heap_array<D3D11SHOT> s;
    heap_array<DWORD> px;

    if (!s.alloc_zero(1) || !px.alloc((size_t)desc.Width * desc.Height))
        return;

    {
        d3d11_mapped m(staging, D3D11_MAP_READ);

        if (!m)
            return;

        for (UINT y = 0; y < desc.Height; y++)
        {
            const DWORD* src = m.row<DWORD>(y);
            DWORD* dst = px + y * desc.Width;

            for (UINT x = 0; x < desc.Width; x++)
                dst[x] = 0xFF000000 | (src[x] & 0x00FF00) | ((src[x] >> 16) & 0xFF) | ((src[x] & 0xFF) << 16);
        }
    }

    s->pixels = px;
    s->w = desc.Width;
    s->h = desc.Height;

    /* the thread saves it and frees both */
    win_handle thread(CreateThread(NULL, 0, d3d11_screenshot_save, s, 0, NULL));

    if (thread)
    {
        px.release();
        s.release();
    }
}

void d3d11_screenshot()
{
    InterlockedExchange(&g_d3d11.screenshot, TRUE);
    ReleaseSemaphore(g_ddraw.render.sem, 1, NULL);
}

/*
 * A buffer to draw from its records (d3d11_records_capture): one at a time,
 * kept apart from the renderer's state, which is made anew.
 */
static struct
{
    volatile LONG want;
    POQHD_ART_LIST* recs;
    WORD* pixels;
    int w, h, k;
    RECT r;
    D3D11DRAWNPROC done;
    void* ctx;
} g_offscreen;

void d3d11_records_capture(POQHD_ART_LIST* recs, WORD* pixels, int w, int h, const RECT* r, int k,
    D3D11DRAWNPROC done, void* ctx)
{
    if (InterlockedCompareExchange(&g_offscreen.want, 2, 0) != 0)
    {
        /* one is being drawn */
        free(recs);
        free(pixels);
        done(NULL, 0, 0, ctx);
        return;
    }

    g_offscreen.recs = recs;
    g_offscreen.pixels = pixels;
    g_offscreen.w = w;
    g_offscreen.h = h;
    g_offscreen.k = k;
    g_offscreen.r = *r;
    g_offscreen.done = done;
    g_offscreen.ctx = ctx;
    InterlockedExchange(&g_offscreen.want, 1);
    ReleaseSemaphore(g_ddraw.render.sem, 1, NULL);
}

/*
 * Drawn as the frame is: its pixels (scaled up) where the records do not make
 * it, its records in their squares, at k times its size. NULL: not drawn.
 */
static BYTE* d3d11_offscreen_draw(int* out_w, int* out_h)
{
    const RECT* r = &g_offscreen.r;
    int W = g_offscreen.w, H = g_offscreen.h, k = g_offscreen.k;
    int ow = (r->right - r->left) * k, oh = (r->bottom - r->top) * k;
    const POQHD_ART_LIST* l = g_offscreen.recs;

    if (!l || !g_offscreen.pixels || W <= 0 || H <= 0 || ow <= 0 || oh <= 0 || ow > 8192 || oh > 8192 || !g_d3d11.ps_rec)
        return NULL;

    /* the world's twin as its records show it (none since: the game was saving) */
    d3d11_twin_apply(l->twin);

    /* its pixels, 565 -> BGRA */
    D3D11TEX pic = {};
    DWORD* bgra = d3d11_scratch((size_t)W * H);

    if (!bgra || !d3d11_tex_alloc(&pic, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE))
        return NULL;

    for (int i = 0; i < W * H; i++)
        bgra[i] = 0xFF000000 | rgb565_to_xrgb(g_offscreen.pixels[i]);

    d3d11_upload(&pic, bgra, W * 4);

    /* where it is drawn into */
    com_ptr<ID3D11Texture2D> tex, staging;
    com_ptr<ID3D11RenderTargetView> rtv;
    D3D11_TEXTURE2D_DESC desc;

    memset(&desc, 0, sizeof(desc));
    desc.Width = ow;
    desc.Height = oh;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;

    if (FAILED(g_d3d11.device->CreateTexture2D(&desc, NULL, tex.put())) ||
        FAILED(g_d3d11.device->CreateRenderTargetView(tex, NULL, rtv.put())))
    {
        return NULL;
    }

    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    if (FAILED(g_d3d11.device->CreateTexture2D(&desc, NULL, staging.put())))
        return NULL;

    /* its squares drawn from the records */
    int tw = GPU_SQUARES(W), th = GPU_SQUARES(H);
    heap_array<BYTE> tile;
    heap_array<short> low;
    D3D11TEX mask = {};

    if (!tile.alloc((size_t)tw * th) || !low.alloc((size_t)tw * th) || !d3d11_tex_alloc(&mask, tw, th, DXGI_FORMAT_R8_UNORM, TRUE))
        return NULL;

    /* the back buffer's size stands for the target's while it is drawn */
    int bb_w = g_d3d11.bb_w, bb_h = g_d3d11.bb_h;
    static const float black[4] = { 0, 0, 0, 1 };

    d3d11_target(rtv, ow, oh);
    g_d3d11.ctx->ClearRenderTargetView(rtv, black);

    float x0 = (float)-r->left * k, y0 = (float)-r->top * k;

    d3d11_quad(pic.srv, g_d3d11.ps_copy, g_d3d11.linear, x0, y0, x0 + W * k, y0 + H * k, 0, 0, 1, 1, NULL, NULL);

    d3d11_view_set(l, W, H, tile, low, mask.srv, (float)k, (float)k, x0, y0);
    g_view.offscreen = TRUE;
    g_view.grid = d3d11_grid_upload(1, l->grid);

    int drawn = d3d11_gpu_classify();

    if (drawn && d3d11_write_rows(mask.tex, tile, tw, tw, th))
        d3d11_draw_records();

    ID3D11ShaderResourceView* none = NULL;

    g_d3d11.ctx->PSSetShaderResources(6, 1, &none);
    d3d11_target(g_d3d11.rtv, bb_w, bb_h);
    memset(&g_view, 0, sizeof(g_view));

    poqhd_log("offscreen: %dx%d from %d records, %d of %d squares\n", ow, oh, l->n, drawn, tw * th);

    /* read back */
    g_d3d11.ctx->CopyResource(staging, tex);

    heap_array<BYTE> px;
    d3d11_mapped m(staging, D3D11_MAP_READ);

    if (!m || !px.alloc((size_t)ow * oh * 4))
        return NULL;

    for (int y = 0; y < oh; y++)
    {
        BYTE* d = px + (size_t)y * ow * 4;

        memcpy(d, m.row(y), (size_t)ow * 4);

        for (int x = 0; x < ow; x++)
            d[x * 4 + 3] = 255;
    }

    *out_w = ow;
    *out_h = oh;
    return px.release();
}

static void d3d11_offscreen()
{
    int w = 0, h = 0;
    BYTE* rgba = d3d11_offscreen_draw(&w, &h);
    D3D11DRAWNPROC done = g_offscreen.done;
    void* ctx = g_offscreen.ctx;

    free(g_offscreen.recs);
    free(g_offscreen.pixels);
    g_offscreen.recs = NULL;
    g_offscreen.pixels = NULL;
    InterlockedExchange(&g_offscreen.want, 0);
    done(rgba, w, h, ctx);
}

static void d3d11_device_lost(HRESULT hr)
{
    poqhd_log("d3d11: device lost %08X (reason %08X), recreating\n", (unsigned)hr,
        g_d3d11.device ? (unsigned)g_d3d11.device->GetDeviceRemovedReason() : 0);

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

DWORD WINAPI d3d11_render_main(LPVOID unused)
{
    Sleep(250);

    /*
     * Wait until the swap chain can take a frame first, then for the game's next
     * frame: Present never blocks and always shows the newest game frame. The
     * swap chain's wait is taken once per frame presented.
     */
    BOOL chain_wait = TRUE;

    while (g_ddraw.render.run &&
        (!g_d3d11.frame_wait || !chain_wait || WaitForSingleObject(g_d3d11.frame_wait, 100) != WAIT_FAILED) &&
        WaitForSingleObject(g_ddraw.render.sem, INFINITE) != WAIT_FAILED &&
        g_ddraw.render.run)
    {
        BOOL game_frame = FALSE;

        chain_wait = FALSE;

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
                    FRAMESRC f = { p->surface, p->pitch, p->bpp, p->gl, p->gl_valid, p->width, p->height, p->slot_hd[p->slot_latest] };
                    LeaveCriticalSection(&g_ddraw.cs);

                    d3d11_upload_frame(&f);

                    /*
                     * Also when the primary was released meanwhile: its Release
                     * waits for this before it frees the slots.
                     */
                    EnterCriticalSection(&g_ddraw.cs);
                    p->slot_reading = -1;
                }
                else
                {
                    FRAMESRC f = { p->surface, p->pitch, p->bpp, p->gl, p->gl_valid, p->width, p->height, p->hd };
                    d3d11_upload_frame(&f);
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

        d3d11_art_forget();
        prof_begin();
        prof_mark(0, "start");

        static const float black[4] = { 0, 0, 0, 1 };
        D3D11_VIEWPORT vp = { 0, 0, (float)g_d3d11.bb_w, (float)g_d3d11.bb_h, 0, 1 };

        g_d3d11.ctx->OMSetRenderTargets(1, g_d3d11.rtv.addr(), NULL);
        g_d3d11.ctx->ClearRenderTargetView(g_d3d11.rtv, black);
        g_d3d11.ctx->RSSetViewports(1, &vp);
        d3d11_quad_state();
        prof_mark(1, "clear");

        BOOL video_frame = FALSE;

        if (d3d11_draw_video(&video_frame))
        {
            /* a video plays: nothing of the game is shown, the counter shows the video's frame rate */
            game_frame = video_frame;
        }
        else if (g_d3d11.frame.srv)
        {
            /* every square drawn from the records: the game's own frame is not shown, nor lit */
            BOOL k_ok = d3d11_light_k();
            BOOL records_only = g_d3d11.gpu_on && g_d3d11.gpu_all;
            ID3D11ShaderResourceView* world = records_only ? NULL : d3d11_light_pass(k_ok);
            prof_mark(2, "light");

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
            d3d11_draw_ui();
            prof_mark(9, "ui");
        }

        float k = g_d3d11.bb_h / 1080.0f;

        d3d11_draw_image(&g_d3d11.fps, &g_d3d11.fps_serial, poqhd_fps_image(game_frame, k), 16 * k, 16 * k);

        if (InterlockedExchange(&g_d3d11.screenshot, FALSE))
            d3d11_capture();

        /* a buffer to draw from its records (a save's thumbnail), the frame drawn */
        if (g_offscreen.want == 1)
            d3d11_offscreen();

        prof_mark(10, "overlays");
        prof_end();

        g_d3d11.frame_no = (float)(((int)g_d3d11.frame_no + 1) & 1023);

        /*
         * frame_pacing: 1 = present at once and let a variable refresh display follow,
         * 2 (locked) = on vblank, each game frame stays up for the same number of refreshes.
         */
        HRESULT hr;

        if (g_poqhd.frame_pacing == 1 && g_d3d11.tearing && !g_config.vsync)
            hr = g_d3d11.swapchain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
        else
            hr = g_d3d11.swapchain->Present(g_config.vsync || poqhd_pacing_locked() ? 1 : 0, 0);

        chain_wait = TRUE;

        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            d3d11_device_lost(hr);
        else if (hr == DXGI_STATUS_OCCLUDED)
            Sleep(10);
    }

    return 0;
}
