#ifndef RENDER_D3D11_H
#define RENDER_D3D11_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

BOOL d3d11_is_available();
DWORD WINAPI d3d11_render_main(void);
BOOL d3d11_create();
BOOL d3d11_release();
void d3d11_screenshot();

/*
 * A buffer of the game drawn by the GPU from its records, at the next frame:
 * the part r of it at k times its size, its own pixels (565, w x h) where the
 * records do not make it. Handed to done on the render thread (RGBA, NULL if
 * it could not be drawn; done frees it with free). recs and pixels are taken
 * over (freed with free).
 */
struct POQHD_ART_LIST;
typedef void (*D3D11DRAWNPROC)(BYTE* rgba, int w, int h, void* ctx);
void d3d11_records_capture(struct POQHD_ART_LIST* recs, WORD* pixels, int w, int h, const RECT* r, int k,
    D3D11DRAWNPROC done, void* ctx);

#ifdef __cplusplus
}
#endif

#endif
