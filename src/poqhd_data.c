/*
 * PoqHD data fixes: mistakes in the original's data tables, mended when the
 * game reads them. The files are left as they are.
 *
 * EasyRPG.dll reads the tables (Data\*.txt, XOR 0x78, GBK, tab separated)
 * with fopen, POQ.exe a few itself (music) with its own. Both imports are
 * redirected: a table with fixes is read, decoded,
 * mended, encoded again and given to it as a copy in %TEMP%. Each fix names
 * the row (by a cell) and the cell it changes together with the cell's
 * original value; a fix whose row or value is not found as expected is left
 * out and logged, so a changed table is never mended blindly.
 *
 * The fixes (found by checking the tables against each other):
 *  - attribT: the fire attack +40% affix rows (Tmap4min%_40, Tmap4max%_40)
 *    are named _30, the same as the +30% rows after them, so the +40% fire
 *    attack property (Umap4%_40) points at nothing. Their values are the
 *    other four elements' _40 values.
 *  - attribT: 糖葫芦's effect Tfoodhp100 (100 life) is not defined (150 and
 *    up are); added, as the others.
 *  - item_51: 十全大补丸 lies on the ground as a bronze halberd (picture
 *    2131); the pill picture (2011) as the other medicines.
 *  - npc_jr, npc_zhs: 超级朱厌 and the summoned 朱厌 have 朱厌_攻击 and
 *    朱厌_血舞狂风, skills that exist only by element (金 / 土): neither
 *    could attack. Given the element of their magic attack (土 5 / 金 1), as
 *    朱厌 A (土) and B (金) whose looks and other skills they share.
 *  - item_26: 金丝锁子甲 (level 38, 2430) is of grade 7 and 连环锁子甲 (31,
 *    1344) of grade 8, the only grades against the level order in all the
 *    item tables; their unique rows (8b / 7a) are by the right grades.
 *    Swapped. attribT's notes of Unique26_6b / 7a / 8a (札甲, 连环锁子甲,
 *    鱼鳞甲, as the items using them) were one off.
 *  - item_22, item_8: 普通短戈's Tcon_50 and 龙鳞刀's Tmpmax_150 have no
 *    chance (empty: 0), so they never came. 20 as 巴蜀柳叶刀's Tcon_50; 龙鳞刀
 *    alone has Tmpmax_150: 8, as the second affix of the blades next to it
 *    (吴越金钩, 百炼刀 8; 烈焰锯 10).
 *  - npc_jr: 宋季's life is 210 with the factor 140; everywhere else the
 *    factor is 0.35 (or 0.25) of the life, 140 always of 400. 400.
 *  - npc_jr, npc_bxw: the column 移动速度 is a move speed bonus (POQ.exe:
 *    speed x (100 + v*150/(v+150)) / 100); 391 fighters have 6 (+5%). The
 *    bosses, the story people and five monsters have planning notes there
 *    instead (lv35, 秦法师, team...), read as 0: 5% slower than their kind.
 *    6, as all the others.
 *  - music: 赵高府邸's three levels (zgfd_level1..3) come twice; the first
 *    rows (its own music, fights 1 / 2 / 4) are the ones read, the later
 *    ones (no music, fight 1) a leftover that only misleads: left out.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core.h"
#include "poqhd.h"

typedef FILE*(__cdecl* FOPENPROC)(const char* name, const char* mode);
static FOPENPROC g_fopen;          /* EasyRPG's, before ours */
static FOPENPROC g_poq_fopen;      /* POQ.exe's (its music table) */

typedef enum
{
    FIX_CELL,       /* row whose cell `key_col` is `key`: cell `col` from `from` to `to` */
    FIX_ID,         /* the first row whose first cell is `from`: named `to` (when `to` is not a row yet) */
    FIX_ROW,        /* a row as the row whose first cell is `key`, named `to`, its cells `from` made `value` */
    FIX_DROP,       /* a later row whose first cell is `key` again, its cell `col` `from`: left out (the first is the one read) */
    FIX_TEXT        /* cells of column `col` (below the header, `key_col` rows) that are text, not a number: made `to` */
} FIX_KIND;

typedef struct
{
    const char* table;      /* file name */
    FIX_KIND kind;
    int key_col;
    const char* key;        /* UTF-8 */
    int col;
    const char* from;
    const char* to;
    const char* value;
} FIX;

static const FIX g_fixes[] = {
    { "attribT.txt", FIX_ID, 0, NULL, 0, "Tmap4min%_30", "Tmap4min%_40", NULL },
    { "attribT.txt", FIX_ID, 0, NULL, 0, "Tmap4max%_30", "Tmap4max%_40", NULL },
    { "attribT.txt", FIX_ROW, 0, "Tfoodhp300", 0, "300", "Tfoodhp100", "100" },
    { "item_51.txt", FIX_CELL, 2, "dabuwan", 32, "2131", "2011", NULL },
    { "npc_jr.txt", FIX_CELL, 2, "zhuyan_super", 51, "朱厌_攻击", "朱厌_攻击土", NULL },
    { "npc_jr.txt", FIX_CELL, 2, "zhuyan_super", 52, "朱厌_血舞狂风", "朱厌_血舞狂风土", NULL },
    { "npc_zhs.txt", FIX_CELL, 2, "zhuyan", 51, "朱厌_攻击", "朱厌_攻击金", NULL },
    { "npc_zhs.txt", FIX_CELL, 2, "zhuyan", 52, "朱厌_血舞狂风", "朱厌_血舞狂风金", NULL },
    { "item_26.txt", FIX_CELL, 2, "lianhuansuozijia", 0, "8", "7", NULL },
    { "item_26.txt", FIX_CELL, 2, "jinsisuozijia", 0, "7", "8", NULL },
    { "attribT.txt", FIX_CELL, 0, "Unique26_6b", 4, "连环锁子甲", "札甲", NULL },
    { "attribT.txt", FIX_CELL, 0, "Unique26_7a", 4, "鱼鳞甲", "连环锁子甲", NULL },
    { "attribT.txt", FIX_CELL, 0, "Unique26_8a", 4, "札甲", "鱼鳞甲", NULL },
    { "item_22.txt", FIX_CELL, 2, "putongduange", 24, "", "20", NULL },
    { "item_8.txt", FIX_CELL, 2, "longlindao", 24, "", "8", NULL },
    { "npc_jr.txt", FIX_CELL, 2, "songji", 5, "210", "400", NULL },
    { "npc_jr.txt", FIX_TEXT, 4, NULL, 3, NULL, "6", NULL },
    { "npc_bxw.txt", FIX_TEXT, 4, NULL, 3, NULL, "6", NULL },
    { "music.txt", FIX_DROP, 0, "zgfd_level1", 2, "fight1", NULL, NULL },
    { "music.txt", FIX_DROP, 0, "zgfd_level2", 2, "fight1", NULL, NULL },
    { "music.txt", FIX_DROP, 0, "zgfd_level3", 2, "fight1", NULL, NULL },
};
#define FIXES ((int)(sizeof(g_fixes) / sizeof(g_fixes[0])))

/* the tables as text: rows of cells (pointers into one buffer, cut at tabs and line ends) */
typedef struct
{
    char* text;
    char*** rows;       /* rows[r][c], NULL ended */
    int* cells;         /* cells per row */
    int n;
} TABLE;

/* UTF-8 to the tables' GBK (static buffers, a few at a time) */
static const char* data_gbk(const char* s)
{
    static char buf[8][128];
    static int next;
    WCHAR w[128];
    char* out = buf[next++ & 7];

    if (!s || !MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 128) || !WideCharToMultiByte(936, 0, w, -1, out, 128, NULL, NULL))
        return s;

    return out;
}

static void table_free(TABLE* t)
{
    for (int r = 0; r < t->n; r++)
        free(t->rows[r]);

    free(t->rows);
    free(t->cells);
    free(t->text);
    memset(t, 0, sizeof(*t));
}

/* splits the decoded text in place into rows of cells; empty lines are rows without cells */
static BOOL table_split(TABLE* t)
{
    int lines = 1;

    for (char* p = t->text; *p; p++)
        lines += *p == '\n';

    t->rows = calloc(lines, sizeof(char**));
    t->cells = calloc(lines, sizeof(int));

    if (!t->rows || !t->cells)
        return FALSE;

    char* p = t->text;

    while (*p && t->n < lines)
    {
        char* end = strchr(p, '\n');
        char* next = end ? end + 1 : p + strlen(p);

        if (end)
            *end = 0;

        if (end && end > p && end[-1] == '\r')
            end[-1] = 0;

        int n = 1;

        for (char* q = p; *q; q++)
            n += *q == '\t';

        char** row = malloc((n + 1) * sizeof(char*));

        if (!row)
            return FALSE;

        int c = 0;
        row[c++] = p;

        for (char* q = p; *q; q++)
        {
            if (*q == '\t')
            {
                *q = 0;
                row[c++] = q + 1;
            }
        }

        row[c] = NULL;
        t->rows[t->n] = row;
        t->cells[t->n] = *p || c > 1 ? c : 0;
        t->n++;
        p = next;
    }

    return TRUE;
}

static int table_find(const TABLE* t, int col, const char* key)
{
    for (int r = 0; r < t->n; r++)
        if (col < t->cells[r] && strcmp(t->rows[r][col], key) == 0)
            return r;

    return -1;
}

/* applies the fixes for one table; the changed cells point at static strings, an added row is a new row */
static int table_mend(TABLE* t, const char* table, int* skipped)
{
    int done = 0;

    for (int i = 0; i < FIXES; i++)
    {
        const FIX* f = &g_fixes[i];

        if (_stricmp(f->table, table) != 0)
            continue;

        /* each converted once: data_gbk's buffers are reused */
        const char* from = data_gbk(f->from);
        const char* to = data_gbk(f->to);
        const char* value = data_gbk(f->value);
        const char* key = data_gbk(f->key);
        BOOL ok = FALSE;

        if (f->kind == FIX_CELL)
        {
            int r = table_find(t, f->key_col, key);

            if (r >= 0 && f->col < t->cells[r] && strcmp(t->rows[r][f->col], from) == 0)
            {
                char* d = _strdup(to);

                if (d)
                    t->rows[r][f->col] = d;

                ok = d != NULL;
            }
        }
        else if (f->kind == FIX_ID)
        {
            int r = table_find(t, 0, from);

            /* only while the name is taken twice and the right one missing */
            if (r >= 0 && table_find(t, 0, to) < 0)
            {
                int again = -1;

                for (int k = r + 1; k < t->n && again < 0; k++)
                    if (t->cells[k] > 0 && strcmp(t->rows[k][0], from) == 0)
                        again = k;

                if (again >= 0)
                {
                    char* d = _strdup(to);

                    if (d)
                        t->rows[r][0] = d;

                    ok = d != NULL;
                }
            }
        }
        else if (f->kind == FIX_ROW)
        {
            int r = table_find(t, 0, key);

            if (r >= 0 && table_find(t, 0, to) < 0)
            {
                char*** rows = realloc(t->rows, (t->n + 1) * sizeof(char**));
                int* cells = realloc(t->cells, (t->n + 1) * sizeof(int));
                char** row = malloc((t->cells[r] + 1) * sizeof(char*));

                if (rows)
                    t->rows = rows;

                if (cells)
                    t->cells = cells;

                if (rows && cells && row)
                {
                    /* after the row it is made from; the cells it shares are its own */
                    for (int c = 0; c < t->cells[r]; c++)
                        row[c] = c == 0 ? _strdup(to) : strcmp(t->rows[r][c], from) == 0 ? _strdup(value) : t->rows[r][c];

                    row[t->cells[r]] = NULL;

                    memmove(t->rows + r + 2, t->rows + r + 1, (t->n - r - 1) * sizeof(char**));
                    memmove(t->cells + r + 2, t->cells + r + 1, (t->n - r - 1) * sizeof(int));
                    t->rows[r + 1] = row;
                    t->cells[r + 1] = t->cells[r];
                    t->n++;
                    ok = TRUE;
                }
                else
                    free(row);
            }
        }
        else if (f->kind == FIX_DROP)
        {
            int first = table_find(t, 0, key), r = -1;

            for (int k = first + 1; first >= 0 && k < t->n && r < 0; k++)
                if (t->cells[k] > 0 && strcmp(t->rows[k][0], key) == 0)
                    r = k;

            if (r > 0 && f->col < t->cells[r] && strcmp(t->rows[r][f->col], from) == 0)
            {
                /* with the empty line after it: the rows stay one line apart */
                int n = r + 1 < t->n && t->cells[r + 1] == 0 ? 2 : 1;

                for (int k = r; k < r + n; k++)
                    free(t->rows[k]);

                memmove(t->rows + r, t->rows + r + n, (t->n - r - n) * sizeof(char**));
                memmove(t->cells + r, t->cells + r + n, (t->n - r - n) * sizeof(int));
                t->n -= n;
                ok = TRUE;
            }
        }
        else if (f->kind == FIX_TEXT)
        {
            int made = 0;

            for (int r = f->key_col; r < t->n; r++)
            {
                const char* s = f->col < t->cells[r] ? t->rows[r][f->col] : "";
                char* end;

                strtod(s, &end);

                char* d = *s && *end ? _strdup(to) : NULL;

                if (d)
                {
                    t->rows[r][f->col] = d;
                    made++;
                }
            }

            poqhd_log("data: %s column %d: %d notes made %s\n", table, f->col, made, f->to);
            ok = made > 0;
        }

        if (ok)
            done++;
        else
        {
            (*skipped)++;
            poqhd_log("data: %s fix %d (%s) not made: the table is not as expected\n", table, i, f->to ? f->to : f->key);
        }
    }

    return done;
}

/* the mended copy's path, or "" when the table needs no fix or cannot be mended */
static void data_mend(FOPENPROC open, const char* name, char* path, size_t size)
{
    const char* base = name;

    for (const char* p = name; *p; p++)
        if (*p == '\\' || *p == '/')
            base = p + 1;

    path[0] = 0;

    BOOL wanted = FALSE;

    for (int i = 0; i < FIXES && !wanted; i++)
        wanted = _stricmp(g_fixes[i].table, base) == 0;

    if (!wanted)
        return;

    /* the copy is made again at the table's first read in a process (the game may have been updated), then reused */
    static char made[FIXES][MAX_PATH];
    char dir[MAX_PATH];

    if (!GetTempPathA(sizeof(dir), dir))
        return;

    _snprintf(path, size, "%sPoqHD_%s", dir, base);

    for (int i = 0; i < FIXES; i++)
    {
        if (_stricmp(made[i], path) == 0)
            return;

        if (!made[i][0])
        {
            strncpy(made[i], path, MAX_PATH - 1);
            break;
        }
    }

    FILE* in = open(name, "rb");
    TABLE t = { 0 };
    long n = -1;

    if (in && fseek(in, 0, SEEK_END) == 0 && (n = ftell(in)) > 0 && fseek(in, 0, SEEK_SET) == 0 && (t.text = malloc(n + 1)) &&
        fread(t.text, 1, n, in) == (size_t)n)
    {
        for (long i = 0; i < n; i++)
            t.text[i] ^= 0x78;

        t.text[n] = 0;
    }
    else
        n = -1;

    if (in)
        fclose(in);

    int skipped = 0, done = n > 0 && table_split(&t) ? table_mend(&t, base, &skipped) : 0;
    FILE* out = done ? open(path, "wb") : NULL;
    BOOL written = out != NULL;

    for (int r = 0; out && r < t.n; r++)
    {
        for (int c = 0; c < t.cells[r]; c++)
        {
            const char* s = t.rows[r][c];

            for (const char* q = s; *q; q++)
                written &= fputc(*q ^ 0x78, out) != EOF;

            if (c + 1 < t.cells[r])
                written &= fputc('\t' ^ 0x78, out) != EOF;
        }

        if (r + 1 < t.n || (n > 0 && t.text[n - 1] == 0))
        {
            written &= fputc('\r' ^ 0x78, out) != EOF;
            written &= fputc('\n' ^ 0x78, out) != EOF;
        }
    }

    if (out)
        fclose(out);

    table_free(&t);

    if (!written)
    {
        if (out)
            DeleteFileA(path);

        path[0] = 0;
    }

    poqhd_log("data: %s %s (%d fixes%s)\n", base, written ? "mended" : "as it is", done, skipped ? ", some not made" : "");
}

/* a table with fixes is given as its mended copy */
static FILE* data_open(FOPENPROC open, const char* name, const char* mode)
{
    if (name && mode && mode[0] == 'r')
    {
        char path[MAX_PATH];
        data_mend(open, name, path, sizeof(path));

        if (path[0])
        {
            FILE* f = open(path, mode);

            if (f)
                return f;
        }
    }

    return open(name, mode);
}

static FILE* __cdecl data_fopen(const char* name, const char* mode)
{
    return data_open(g_fopen, name, mode);
}

static FILE* __cdecl data_poq_fopen(const char* name, const char* mode)
{
    return data_open(g_poq_fopen, name, mode);
}
#ifdef POQHD_DEV
/* the engine's own error messages, in the log */
static void WINAPI data_debug_string(const char* s)
{
    WCHAR w[512];
    char u[1024];

    if (s && MultiByteToWideChar(936, 0, s, -1, w, 512) && WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof(u), NULL, NULL))
        poqhd_log("easyrpg: %s%s", u, strchr(u, '\n') ? "" : "\n");
}
#endif

void poqhd_data_init()
{
    /* POQ.exe reads a few tables itself (music); after the menus: its fopen goes on to theirs */
    g_poq_fopen = (FOPENPROC)poqhd_patch_import(GetModuleHandleA(NULL), "api-ms-win-crt-stdio-l1-1-0.dll", "fopen", (void*)data_poq_fopen);

    HMODULE rpg = GetModuleHandleA("EasyRPG.dll");

    if (!rpg)
    {
        poqhd_log("data: EasyRPG.dll not loaded, tables as they are\n");
        return;
    }

    g_fopen = (FOPENPROC)poqhd_patch_import(rpg, "api-ms-win-crt-stdio-l1-1-0.dll", "fopen", (void*)data_fopen);

#ifdef POQHD_DEV
    poqhd_patch_import(rpg, "KERNEL32.dll", "OutputDebugStringA", (void*)data_debug_string);
#endif

    poqhd_log("data: %s%s\n", g_fopen ? "table fixes on" : "EasyRPG's fopen import not found, its tables as they are", g_poq_fopen ? "" : "; POQ's fopen import not found, its tables as they are");
}
