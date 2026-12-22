/*
 * vk_imp.h -- what the SDL window layer (code/sdl/sdl_vkimp.c) needs from the
 * Vulkan renderer, and what it provides back. The renderervk counterpart of
 * the GLimp section of renderercommon/tr_common.h, without any GL.
 */

#ifndef VK_IMP_H
#define VK_IMP_H

#include "vk_local.h"

extern glconfig_t glConfig;
extern float      displayAspect;

extern cvar_t* r_mode;
extern cvar_t* r_fullscreen;
extern cvar_t* r_noborder;
extern cvar_t* r_displayRefresh;
extern cvar_t* r_ignorehwgamma;

qboolean R_GetModeInfo(int* width, int* height, float* windowAspect, int mode);

void VKimp_Init(void);
void VKimp_Shutdown(void);
void VKimp_EndFrame(void);
void VKimp_Minimize(void);
void VKimp_GetDrawableSize(int* out_width, int* out_height);
unsigned long long VKimp_Microseconds(void);
void VKimp_RestoreGamma(void);  // the display's gamma ramp back to how the window found it

#endif  // VK_IMP_H
