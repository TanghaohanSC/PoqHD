/*
 * PoqHD menus at 16:9.
 *
 * The original shows its menus (every screen outside a game: the main menu,
 * its pages, loading) in an 800x600 display mode; PoqHD showed that
 * letterboxed, with a blurred fill at the sides. Here they are a 1280x720
 * page: the original's pictures, drawn 1:1, cover the same part of the
 * screen as the UI does in a game at UI size 100, and the GPU draws them
 * (their redrawn versions where there are) and the text at the screen's
 * resolution. A screen of another shape shows the page in the middle.
 *
 * - The mode switch's default case (every mode that is not one of the
 *   in-game sizes) sets 1280x720 instead of 800x600. Which mode the game is
 *   in is followed at the switch (g_poqhd.menu).
 * - The pages (the full screen dialogs of ini\DialogInfo.ini, which the game
 *   reads once at start) are laid out for 16:9: the game opens a version of
 *   the file made from it, in which a page is 1280x720 and its controls are
 *   where the page's layout puts them (g_layouts). The other dialogs (and a
 *   page without a layout yet) the game centres, as it centres dialogs.
 * - A page's background is replaced, when the game creates it, by the one
 *   made for the layout (PoqHD\hdart\<hash>_page.png, poqhd_hdart.c).
 */#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core.h"
#include "poqhd.h"

/* Poq.exe build 8087562, RVAs */
#define RVA_MODE_SET        0x48D20     /* screen mode switch, thiscall (mode, force), ret 8: initial set */
#define RVA_MODE_CHANGE     0x4A7A0     /* the same, mode change */
#define MODE_CURRENT        0x04        /* this + 4: the mode set */

/* the default case's size: mov dword ptr [ebx+22Ch], 600 / mov dword ptr [ebx+228h], 800 */
static const DWORD g_menu_sites[4] = { 0x48EA2, 0x48EAC, 0x4A8E0, 0x4A8EA };

typedef int(__fastcall* MODEPROC)(BYTE* self, void* edx, int mode, int force);
typedef FILE*(__cdecl* FOPENPROC)(const char* name, const char* mode);

static int g_menu_w, g_menu_h;
static MODEPROC g_mode_tramp[2];
static FOPENPROC g_fopen;
static char g_layout_path[MAX_PATH];
static BOOL g_layout_tried;
static BOOL g_laid_out;

void poqhd_menus_size(int* w, int* h)
{
    *w = g_menu_w;
    *h = g_menu_h;
}

/* ---- the mode ---- */

/* the in-game modes are 6..8 (显示模式 + 6); 3 changes nothing */
static void menus_mode_set(BYTE* self)
{
    int mode = *(int*)(self + MODE_CURRENT);
    int menu = mode < 6 || mode > 8;

    if (menu != g_poqhd.menu)
        poqhd_log("menus: mode %d, %s\n", mode, menu ? "menus" : "in game");

    g_poqhd.menu = menu;
}

static int __fastcall menus_mode_set_hook(BYTE* self, void* edx, int mode, int force)
{
    int r = g_mode_tramp[0](self, edx, mode, force);
    menus_mode_set(self);
    return r;
}

static int __fastcall menus_mode_change_hook(BYTE* self, void* edx, int mode, int force)
{
    int r = g_mode_tramp[1](self, edx, mode, force);
    menus_mode_set(self);
    return r;
}

/* jmp to hook at fn (push ebp; mov ebp, esp; push -1), the trampoline runs those and goes on */
static void* menus_hook(BYTE* fn, void* hook)
{
    static const BYTE prologue[5] = { 0x55, 0x8B, 0xEC, 0x6A, 0xFF };
    DWORD old_protect;

    if (memcmp(fn, prologue, 5) != 0)
        return NULL;

    BYTE* tramp = VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

    if (!tramp)
        return NULL;

    memcpy(tramp, prologue, 5);
    tramp[5] = 0xE9;
    *(int*)(tramp + 6) = (int)((fn + 5) - (tramp + 10));

    VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &old_protect);
    fn[0] = 0xE9;
    *(int*)(fn + 1) = (int)((BYTE*)hook - (fn + 5));
    VirtualProtect(fn, 5, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), fn, 5);
    return tramp;
}

static BOOL menus_patch_size(BYTE* base)
{
    static const BYTE h22c[6] = { 0xC7, 0x83, 0x2C, 0x02, 0x00, 0x00 };
    static const BYTE w228[6] = { 0xC7, 0x83, 0x28, 0x02, 0x00, 0x00 };

    for (int i = 0; i < 4; i++)
    {
        BYTE* ins = base + g_menu_sites[i];

        if (memcmp(ins, (i % 2) ? w228 : h22c, 6) != 0 || *(DWORD*)(ins + 6) != ((i % 2) ? 800u : 600u))
            return FALSE;
    }

    for (int i = 0; i < 4; i++)
    {
        BYTE* ins = base + g_menu_sites[i];
        DWORD old_protect;

        VirtualProtect(ins + 6, 4, PAGE_EXECUTE_READWRITE, &old_protect);
        *(DWORD*)(ins + 6) = (i % 2) ? (DWORD)g_menu_w : (DWORD)g_menu_h;
        VirtualProtect(ins + 6, 4, old_protect, &old_protect);
    }

    return TRUE;
}

/*
 * A dialog of DialogInfo.ini being made: the pictures it loads are looked at
 * by poqhd_hdart.c (its background may be laid out again) even in the game,
 * where the world's pictures are not.
 */
#define RVA_DIALOG_CREATE   0xFE7A0     /* cdecl (name, CDialogBox** out, parent, ?, show) */
typedef int(__cdecl* DIALOGCREATEPROC)(const char* name, void** out, void* parent, int a, int b);
static DIALOGCREATEPROC g_dialog_create;
static DWORD g_creating_thread;
static int g_creating;

static int __cdecl menus_dialog_create(const char* name, void** out, void* parent, int a, int b)
{
#ifdef POQHD_DEV
    poqhd_log("menus: dialog %s\n", name ? name : "?");
#endif
    DWORD thread = g_creating_thread;

    g_creating_thread = GetCurrentThreadId();
    g_creating++;

    int r = g_dialog_create(name, out, parent, a, b);

    g_creating--;
    g_creating_thread = thread;
    return r;
}

BOOL poqhd_menus_creating_dialog()
{
    return g_creating > 0 && g_creating_thread == GetCurrentThreadId();
}
/* ---- the layout ---- */

/*
 * A page laid out for 16:9: its 800x600 picture cut into blocks (around the
 * controls, each with what is painted under it), each moved to its place on
 * the 1280x720 page. A control goes with the block its top left is in. The
 * page's background is made the same way (hdart\relayout.py reads these
 * tables): the picture's blocks as they are, its bands repeated across the
 * page, the rest painted (also under controls that cover what is under them).
 */
#define BLOCK_PICTURE   0   /* a part of the picture */
#define BLOCK_BAND      1   /* a band across the page: its picture repeated */
#define BLOCK_CONTROLS  2   /* only controls: what is under them is painted */

typedef struct
{
    short x0, y0, x1, y1;   /* in the 800x600 page */
    short dx, dy;           /* moved by */
    short kind;             /* BLOCK_* */
} BLOCK;

/* the main menu: three rows of three, spread over the page as the original spreads them over 800 */
static const BLOCK g_main_blocks[] =
{
    /* x0   y0   x1   y1   dx   dy  kind */
    {   0,   0, 800,  55,   0,   0, BLOCK_BAND },      /* top band */
    {   0,  55, 340, 245,   0,   0, BLOCK_PICTURE },   /* 单人游戏, 火, upper left gem */
    { 340,  55, 480, 245, 240,   0, BLOCK_PICTURE },   /* 龙 */
    { 480,  55, 800, 245, 480,   0, BLOCK_PICTURE },   /* 多人游戏, 木, upper right gem */
    {   0, 245, 236, 375,   0,  60, BLOCK_PICTURE },   /* 武 */
    { 236, 245, 577, 375, 240,  60, BLOCK_PICTURE },   /* 功能设定, 土 */
    { 577, 245, 800, 375, 480,  60, BLOCK_PICTURE },   /* 雀 */
    {   0, 375, 325, 545,   0, 120, BLOCK_PICTURE },   /* 制作群, 金, lower left gem */
    { 325, 375, 488, 545, 240, 120, BLOCK_PICTURE },   /* 虎 */
    { 488, 375, 800, 545, 480, 120, BLOCK_PICTURE },   /* 退出, 水, lower right gem */
    {   0, 545, 400, 600,   0, 120, BLOCK_BAND },      /* bottom band */
    { 400, 545, 800, 600, 480, 120, BLOCK_BAND },      /* (its right half: the version) */
};

typedef struct
{
    const char* page;
    const BLOCK* blocks;
    int n;
    BOOL panel;             /* a panel made larger (its size from its background), not a page */
} PAGE_LAYOUT;

/*
 * The pages framed by two dragons or two phoenixes: the frame's halves
 * apart, the buttons (framed pictures that cover what is under them) and
 * their animations in the middle, on stone.
 */
static const BLOCK g_frame_blocks[] =
{
    /* x0   y0   x1   y1   dx   dy  kind */
    { 205,  63, 600, 537, 240,  60, BLOCK_CONTROLS },  /* the middle: buttons, their animations, edits (before the halves: a control goes with the first block it is in) */
    {   0,   0, 800,  63,   0,   0, BLOCK_BAND },      /* top band (key pattern, marble, carved moulding) */
    {   0,  63, 400, 537,   0,  60, BLOCK_PICTURE },   /* left half */
    { 400,  63, 800, 537, 480,  60, BLOCK_PICTURE },   /* right half */
    {   0, 537, 400, 600,   0, 120, BLOCK_BAND },      /* bottom band */
    { 400, 537, 800, 600, 480, 120, BLOCK_BAND },
};

/* the title page (JM011): the logo on black between the bands */
static const BLOCK g_logo_blocks[] =
{
    /*  x0   y0   x1   y1   dx   dy  kind */
    {    0,   0, 800,  61,   0,   0, BLOCK_BAND },      /* (its edge reaches into row 60 at 499..563) */
    {    0,  61, 800, 541, 240,  60, BLOCK_PICTURE },
    {    0, 541, 800, 600,   0, 120, BLOCK_BAND },
};

/* the credits (JM33): a painted room on black between the bands (each with the black strip next to it), the credits on it */
static const BLOCK g_scene_blocks[] =
{
    {    0,   0, 800,  64,   0,   0, BLOCK_BAND },
    {    0,  64, 800, 538, 240,  60, BLOCK_PICTURE },
    {    0, 538, 800, 600,   0, 120, BLOCK_BAND },
};

/* the settings panel (JM31, 568x373): PoqHD's section added above its bottom band with the buttons (poqhd_settings.c) */
static const BLOCK g_settings_blocks[] =
{
    {    0,   0, 568, POQHD_SETTINGS_Y0, 0, 0, BLOCK_PICTURE },
    {    0, POQHD_SETTINGS_Y0, 568, 373, 0, POQHD_SETTINGS_ADD, BLOCK_PICTURE },
};

#define LAYOUT(page, blocks) { page, blocks, sizeof(blocks) / sizeof(blocks[0]), FALSE }
#define PANEL(page, blocks) { page, blocks, sizeof(blocks) / sizeof(blocks[0]), TRUE }

static const PAGE_LAYOUT g_layouts[] =
{
    LAYOUT("JM01_", g_main_blocks),     /* main menu */
    LAYOUT("JM02_", g_frame_blocks),    /* single player: dragons */
    LAYOUT("JM30_", g_frame_blocks),    /* options: phoenixes */
    LAYOUT("JM011_", g_logo_blocks),    /* title page */
    LAYOUT("JM33_", g_scene_blocks),    /* credits */
    PANEL("JM31_", g_settings_blocks),  /* settings panel */
};

static const PAGE_LAYOUT* menus_layout(const char* section)
{
    for (int i = 0; i < (int)(sizeof(g_layouts) / sizeof(g_layouts[0])); i++)
    {
        if (strncmp(section, g_layouts[i].page, strlen(g_layouts[i].page)) == 0)
            return &g_layouts[i];
    }

    return NULL;
}

/* the block a point of a page is in, NULL: the page has no layout or the point is in none */
static const BLOCK* menus_block(const char* section, int x, int y)
{
    for (int i = 0; i < (int)(sizeof(g_layouts) / sizeof(g_layouts[0])); i++)
    {
        const PAGE_LAYOUT* l = &g_layouts[i];

        if (strncmp(section, l->page, strlen(l->page)) != 0)
            continue;

        for (int k = 0; k < l->n; k++)
        {
            const BLOCK* b = &l->blocks[k];

            if (x >= b->x0 && x < b->x1 && y >= b->y0 && y < b->y1)
                return b;
        }
    }

    return NULL;
}

typedef struct
{
    char* p;
    size_t n, cap;
} OUTBUF;

static void out_put(OUTBUF* o, const char* s, size_t n)
{
    if (o->n + n > o->cap)
    {
        size_t cap = max(o->cap * 2, o->n + n + 4096);
        char* p = realloc(o->p, cap);

        if (!p)
            return;

        o->p = p;
        o->cap = cap;
    }

    memcpy(o->p + o->n, s, n);
    o->n += n;
}

/*
 * One line of a page's section: key=type,x,y,w,h,... The page's own line
 * (Dialog) gets the page's size, the background stays at the top left, the
 * other controls are placed.
 */
static void menus_line(OUTBUF* o, const char* section, const char* line, size_t n)
{
    const char* eq = memchr(line, '=', n);
    char head[16];
    int f[5] = { 0 }, pos[6] = { 0 }, k = 0;

    if (!eq)
    {
        out_put(o, line, n);
        return;
    }

    /* the first five fields and where they end */
    const char* s = eq + 1;
    const char* end = line + n;

    pos[0] = (int)(s - line);

    while (k < 5 && s < end)
    {
        f[k] = atoi(s);

        while (s < end && *s != ',' && *s != '\r' && *s != '\n')
            s++;

        pos[++k] = (int)(s - line);

        if (s < end && *s == ',')
            s++;
    }

    if (k < 5)
    {
        out_put(o, line, n);
        return;
    }

    int key_n = (int)(eq - line);
    int x = f[1], y = f[2], w = f[3], h = f[4];
    const PAGE_LAYOUT* l = menus_layout(section);

    if (key_n == 6 && strncmp(line, "Dialog", 6) == 0)
    {
        /* a page: the page's size; a panel's size is its background's */
        if (!l->panel)
        {
            w = g_menu_w;
            h = g_menu_h;
        }
    }
    else if (f[0] == 1 && x == 0 && y == 0 && key_n == 13 && strncmp(line, "m_pBackGround", 13) == 0)
    {
        /* the background */
    }
    else
    {
        const BLOCK* b = menus_block(section, x, y);

        if (b)
        {
            x += b->dx;
            y += b->dy;
        }
        else if (!l->panel)
        {
            /* in no block: where the game would have put it, the page centred */
            x += (g_menu_w - 800) / 2;
            y += (g_menu_h - 600) / 2;
        }
    }

    out_put(o, line, pos[0]);
    _snprintf(head, sizeof(head), "%d,", f[0]);
    out_put(o, head, strlen(head));

    char nums[48];
    int len = _snprintf(nums, sizeof(nums), "%d,%d,%d,%d", x, y, w, h);
    out_put(o, nums, len);
    out_put(o, line + pos[5], n - pos[5]);
}

/* a line written in UTF-8, given to the game in GBK */
static void out_line(OUTBUF* o, const char* utf8)
{
    WCHAR wide[512];
    char gbk[512];
    int wn = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, 512);
    int gn = wn > 0 ? WideCharToMultiByte(936, 0, wide, -1, gbk, sizeof(gbk), NULL, NULL) : 0;

    if (gn > 1)
    {
        out_put(o, gbk, gn - 1);
        out_put(o, "\r\n", 2);
    }
}

/* controls of our own added to a dialog (poqhd_settings.c) */
static void menus_extra(OUTBUF* o, const char* section)
{
    static char lines[16384];
    int n = poqhd_settings_lines(section, lines, sizeof(lines));

    for (char* s = lines; s < lines + n;)
    {
        char* e = memchr(s, '\n', lines + n - s);

        if (!e)
            break;

        *e = 0;
        out_line(o, s);
        s = e + 1;
    }
}
/* the file the game reads, laid out for the pages; FALSE: the original is read */
static BOOL menus_make_layout(const char* orig)
{
    FILE* in = g_fopen(orig, "rb");

    if (!in)
        return FALSE;

    fseek(in, 0, SEEK_END);
    long size = ftell(in);
    fseek(in, 0, SEEK_SET);

    char* text = size > 0 ? malloc(size) : NULL;
    BOOL read = text && fread(text, 1, size, in) == (size_t)size;
    fclose(in);

    if (!read)
    {
        free(text);
        return FALSE;
    }

    /* the file is XOR 0x78 */
    for (long i = 0; i < size; i++)
        text[i] ^= 0x78;

    OUTBUF o = { 0 };
    char section[64] = "";
    BOOL page = FALSE;
    int pages = 0;

    for (long i = 0; i < size;)
    {
        long j = i;

        while (j < size && text[j] != '\n')
            j++;

        if (j < size)
            j++;

        const char* line = text + i;
        size_t n = j - i;
        size_t b = 0;

        /* the file starts with a stray byte (0x80 decoded) before its first section */
        while (b < n && b < 4 && (unsigned char)line[b] >= 0x80)
            b++;

        if (b < n && line[b] == '[')
        {
            size_t k = b + 1;

            while (k < n && k - b - 1 < sizeof(section) - 1 && line[k] != ']')
                k++;

            memcpy(section, line + b + 1, k - b - 1);
            section[k - b - 1] = 0;
            page = FALSE;
            out_put(&o, line, n);
        }
        else if (n > 7 && strncmp(line, "Dialog=", 7) == 0)
        {
            char* s = (char*)line + 7;
            int type = strtol(s, &s, 10), x = strtol(s + 1, &s, 10), y = strtol(s + 1, &s, 10);
            int w = strtol(s + 1, &s, 10), h = strtol(s + 1, &s, 10);

            page = menus_layout(section) && type == 0 && x == 0 && y == 0 && w == 800 && h == 600;
            pages += page;

            if (page)
                menus_line(&o, section, line, n);
            else
                out_put(&o, line, n);
        }
        else if (page)
        {
            /* a control of the game's replaced (poqhd_settings.c), placed as the others */
            const char* eq = memchr(line, '=', n);
            const char* repl = eq ? poqhd_settings_replace(section, line, (int)(eq - line)) : NULL;

            if (repl)
            {
                OUTBUF r = { 0 };
                out_line(&r, repl);

                if (r.p)
                {
                    menus_line(&o, section, r.p, r.n);
                    free(r.p);
                }
            }
            else
                menus_line(&o, section, line, n);
        }
        else
            out_put(&o, line, n);

        /* our own controls, after the section's background */
        if (n > 14 && strncmp(line, "m_pBackGround=", 14) == 0)
            menus_extra(&o, section);

        i = j;
    }

    free(text);

    if (!o.p)
        return FALSE;

    for (size_t i = 0; i < o.n; i++)
        o.p[i] ^= 0x78;

    char dir[MAX_PATH];
    DWORD dn = GetTempPathA(sizeof(dir), dir);
    BOOL ok = FALSE;

    if (dn && dn < sizeof(dir) - 32)
    {
        _snprintf(g_layout_path, sizeof(g_layout_path), "%sPoqHD_DialogInfo.ini", dir);
        FILE* out = g_fopen(g_layout_path, "wb");

        if (out)
        {
            ok = fwrite(o.p, 1, o.n, out) == o.n;
            ok = fclose(out) == 0 && ok;
        }
    }

    free(o.p);
    poqhd_log("menus: %d pages laid out for %dx%d%s\n", pages, g_menu_w, g_menu_h, ok ? "" : ", can not be written");

    if (!ok)
        g_layout_path[0] = 0;

    return ok;
}

/*
 * The credits (JM33) scroll their text in a rectangle of the page's own
 * coordinates (POQ.exe data, used only by the credits): over the room's right
 * side. It moves with the room.
 */
#define RVA_CREDITS_RECT    0x246030

static void menus_move_credits(BYTE* base)
{
    RECT* r = (RECT*)(base + RVA_CREDITS_RECT);
    const BLOCK* b = menus_block("JM33_", 515, 64);
    DWORD old_protect;

    if (r->left != 515 || r->top != 64 || r->right != 719 || r->bottom != 538 || !b)
    {
        poqhd_log("menus: credits text area not as expected, not moved\n");
        return;
    }

    VirtualProtect(r, sizeof(*r), PAGE_READWRITE, &old_protect);
    OffsetRect(r, b->dx, b->dy);
    VirtualProtect(r, sizeof(*r), old_protect, &old_protect);
}

static FILE* __cdecl menus_fopen(const char* name, const char* mode)
{
    size_t n = name ? strlen(name) : 0;

    if (n >= 14 && _stricmp(name + n - 14, "DialogInfo.ini") == 0 && mode && mode[0] == 'r')
    {
        if (!g_layout_tried)
        {
            g_layout_tried = TRUE;
            menus_make_layout(name);
        }

        if (g_layout_path[0])
        {
            FILE* f = g_fopen(g_layout_path, mode);

            if (f)
            {
                if (!g_laid_out)
                {
                    g_laid_out = TRUE;
                    menus_move_credits((BYTE*)GetModuleHandleA(NULL));
                }

                return f;
            }
        }
    }

    return g_fopen(name, mode);
}

/* the game reads our layout (the pages' and panels' backgrounds laid out again go with it) */
BOOL poqhd_menus_laid_out()
{
    return g_laid_out;
}

void poqhd_menus_init()
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);

    g_menu_w = POQHD_MENU_WIDTH;
    g_menu_h = POQHD_MENU_HEIGHT;
    g_poqhd.menu = TRUE;

    g_mode_tramp[0] = (MODEPROC)menus_hook(base + RVA_MODE_SET, (void*)menus_mode_set_hook);
    g_mode_tramp[1] = (MODEPROC)menus_hook(base + RVA_MODE_CHANGE, (void*)menus_mode_change_hook);
    g_dialog_create = (DIALOGCREATEPROC)menus_hook(base + RVA_DIALOG_CREATE, (void*)menus_dialog_create);
    poqhd_settings_init();

    if (!menus_patch_size(base))
    {
        poqhd_log("menus: signature mismatch, the menus stay 800x600\n");
        g_menu_w = 800;
        g_menu_h = 600;
        return;
    }

    g_fopen = (FOPENPROC)poqhd_patch_import((HMODULE)base, "api-ms-win-crt-stdio-l1-1-0.dll", "fopen", (void*)menus_fopen);


    poqhd_log("menus: %dx%d, mode followed %s, layout %s\n", g_menu_w, g_menu_h,
        g_mode_tramp[0] && g_mode_tramp[1] ? "yes" : "NO", g_fopen ? "made at start" : "fopen import not found, original");
}
