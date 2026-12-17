/*
 * hlslc: compiles the renderer's shaders when it is built (build.ps1), so the
 * DLL carries their bytecode and needs no shader compiler where it runs.
 *
 *   hlslc <file.hlsl> <out.h> entry:target ...
 *
 * Writes a C header with one array per entry, g_shader_<entry>. Uses the
 * system's D3DCompile (d3dcompiler_47.dll, part of Windows since 8.1), the
 * compiler fxc itself is a front end to.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct D3DBLOB D3DBLOB;
typedef struct
{
    HRESULT(WINAPI* QueryInterface)(D3DBLOB*, REFIID, void**);
    ULONG(WINAPI* AddRef)(D3DBLOB*);
    ULONG(WINAPI* Release)(D3DBLOB*);
    LPVOID(WINAPI* GetBufferPointer)(D3DBLOB*);
    SIZE_T(WINAPI* GetBufferSize)(D3DBLOB*);
} D3DBLOBVTBL;
struct D3DBLOB { D3DBLOBVTBL* lpVtbl; };

typedef HRESULT(WINAPI* COMPILEPROC)(
    LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, D3DBLOB**, D3DBLOB**);

#define OPTIMIZATION_LEVEL3 (1 << 15)
#define WARNINGS_ARE_ERRORS (1 << 18)

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        fprintf(stderr, "usage: hlslc file.hlsl out.h entry:target ...\n");
        return 2;
    }

    HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
    COMPILEPROC compile = dll ? (COMPILEPROC)GetProcAddress(dll, "D3DCompile") : NULL;

    if (!compile)
    {
        fprintf(stderr, "hlslc: d3dcompiler_47.dll not found\n");
        return 1;
    }

    FILE* f = fopen(argv[1], "rb");

    if (!f)
    {
        fprintf(stderr, "hlslc: can not open %s\n", argv[1]);
        return 1;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    char* text = size > 0 ? malloc(size) : NULL;

    if (!text || fread(text, 1, size, f) != (size_t)size)
    {
        fprintf(stderr, "hlslc: can not read %s\n", argv[1]);
        return 1;
    }

    fclose(f);

    FILE* out = fopen(argv[2], "wb");
    int failed = 0;

    if (!out)
    {
        fprintf(stderr, "hlslc: can not write %s\n", argv[2]);
        return 1;
    }

    fprintf(out, "/* generated from %s by hlslc: do not edit */\n", argv[1]);

    for (int a = 3; a < argc; a++)
    {
        char entry[64];
        const char* colon = strchr(argv[a], ':');

        if (!colon || colon - argv[a] >= (int)sizeof(entry))
        {
            fprintf(stderr, "hlslc: bad entry %s\n", argv[a]);
            failed = 1;
            continue;
        }

        memcpy(entry, argv[a], colon - argv[a]);
        entry[colon - argv[a]] = 0;

        D3DBLOB* code = NULL;
        D3DBLOB* errors = NULL;
        /* argv[1]: the file name in the compiler's messages, the path as given */
        HRESULT hr = compile(text, size, argv[1], NULL, NULL, entry, colon + 1,
            OPTIMIZATION_LEVEL3 | WARNINGS_ARE_ERRORS, 0, &code, &errors);

        if (errors)
        {
            fprintf(stderr, "%s", (char*)errors->lpVtbl->GetBufferPointer(errors));
            errors->lpVtbl->Release(errors);
        }

        if (FAILED(hr) || !code)
        {
            fprintf(stderr, "hlslc: %s (%s) failed %08lX\n", entry, colon + 1, (unsigned long)hr);
            failed = 1;
            continue;
        }

        const BYTE* p = code->lpVtbl->GetBufferPointer(code);
        size_t n = code->lpVtbl->GetBufferSize(code);

        fprintf(out, "\nstatic const unsigned char g_shader_%s[%u] = {", entry, (unsigned)n);

        for (size_t i = 0; i < n; i++)
            fprintf(out, "%s%u,", i % 24 ? "" : "\n    ", p[i]);

        fprintf(out, "\n};\n");
        code->lpVtbl->Release(code);
    }

    fclose(out);

    if (failed)
        DeleteFileA(argv[2]);

    return failed;
}
