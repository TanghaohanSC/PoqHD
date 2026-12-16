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

#ifdef __cplusplus
}
#endif

#endif
