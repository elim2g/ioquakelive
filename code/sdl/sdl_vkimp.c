/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
/*
 * sdl_vkimp.c -- window creation and video modes for the Vulkan renderer.
 *
 * Derived from sdl_glimp.c: the same window, mode, fullscreen and fallback
 * behaviour, with the GL context replaced by a Vulkan instance, surface and
 * device. The swapchain is the renderer's business, not this file's.
 */

#include "../renderervk/vk_imp.h"

#ifdef USE_LOCAL_HEADERS
#include "SDL.h"
#include "SDL_vulkan.h"
#else
#include <SDL.h>
#include <SDL_vulkan.h>
#endif

#ifdef _WIN32
#include <windows.h>
#endif

#include "../sys/sys_local.h"
#include "sdl_icon.h"

#define R_MODE_FALLBACK 5  // 640x480 in the QL mode table

SDL_Window* SDL_window = NULL;

static cvar_t* r_allowResize;
static cvar_t* r_centerWindow;
static cvar_t* r_sdlDriver;

static qboolean s_sdlVulkanLoaded;



void VKimp_Minimize(void) {
    SDL_MinimizeWindow(SDL_window);
}



static Uint16   s_originalRamp[3][256];  // the display ramp when the window was made
static qboolean s_haveOriginalRamp;



/* A monotonic microsecond clock, for r_vkStats. */
unsigned long long VKimp_Microseconds(void) {
    static Uint64 frequency;
    Uint64        counter = SDL_GetPerformanceCounter();

    if (!frequency) {
        frequency = SDL_GetPerformanceFrequency();
    }
    return (unsigned long long)(counter / frequency) * 1000000ull + (unsigned long long)(counter % frequency) * 1000000ull / frequency;
}



/* 0x0 while minimised: SDL on Windows keeps reporting the last size then. */
void VKimp_GetDrawableSize(int* out_width, int* out_height) {
    if (SDL_GetWindowFlags(SDL_window) & SDL_WINDOW_MINIMIZED) {
        *out_width  = 0;
        *out_height = 0;
        return;
    }
    SDL_Vulkan_GetDrawableSize(SDL_window, out_width, out_height);
}



static int VKimp_CompareModes(const void* a, const void* b) {
    const float ASPECT_EPSILON = 0.001f;
    SDL_Rect*   modeA = (SDL_Rect*)a;
    SDL_Rect*   modeB = (SDL_Rect*)b;
    float       aspectDiffA = fabs((float)modeA->w / (float)modeA->h - displayAspect);
    float       aspectDiffB = fabs((float)modeB->w / (float)modeB->h - displayAspect);
    float       aspectDiffsDiff = aspectDiffA - aspectDiffB;

    if (aspectDiffsDiff > ASPECT_EPSILON) {
        return 1;
    }
    if (aspectDiffsDiff < -ASPECT_EPSILON) {
        return -1;
    }

    return modeA->w * modeA->h - modeB->w * modeB->h;
}



/* Lists the display's resolutions in r_availableModes, as sdl_glimp.c does. */
static void VKimp_DetectAvailableModes(void) {
    char            buf[MAX_STRING_CHARS] = {0};
    SDL_DisplayMode windowMode;
    SDL_Rect*       modes;
    int             numSDLModes;
    int             numModes = 0;
    int             display;
    int             i, j;

    display = SDL_GetWindowDisplayIndex(SDL_window);
    if (display < 0) {
        ri.Printf(PRINT_WARNING, "Couldn't get window display index, no resolutions detected: %s\n", SDL_GetError());
        return;
    }

    numSDLModes = SDL_GetNumDisplayModes(display);
    if (SDL_GetWindowDisplayMode(SDL_window, &windowMode) < 0 || numSDLModes <= 0) {
        ri.Printf(PRINT_WARNING, "Couldn't get window display mode, no resolutions detected: %s\n", SDL_GetError());
        return;
    }

    modes = SDL_calloc((size_t)numSDLModes, sizeof(SDL_Rect));
    if (!modes) {
        ri.Error(ERR_FATAL, "Out of memory");
    }

    for (i = 0; i < numSDLModes; i++) {
        SDL_DisplayMode mode;

        if (SDL_GetDisplayMode(display, i, &mode) < 0) {
            continue;
        }

        if (!mode.w || !mode.h) {
            ri.Printf(PRINT_ALL, "Display supports any resolution\n");
            SDL_free(modes);
            return;
        }

        if (windowMode.format != mode.format) {
            continue;
        }

        // SDL lists a resolution once per refresh rate
        for (j = 0; j < numModes; j++) {
            if (mode.w == modes[j].w && mode.h == modes[j].h) {
                break;
            }
        }
        if (j != numModes) {
            continue;
        }

        modes[numModes].w = mode.w;
        modes[numModes].h = mode.h;
        numModes++;
    }

    if (numModes > 1) {
        qsort(modes, numModes, sizeof(SDL_Rect), VKimp_CompareModes);
    }

    for (i = 0; i < numModes; i++) {
        const char* newModeString = va("%ux%u ", modes[i].w, modes[i].h);

        if (strlen(newModeString) < (int)sizeof(buf) - strlen(buf)) {
            Q_strcat(buf, sizeof(buf), newModeString);
        } else {
            ri.Printf(PRINT_WARNING, "Skipping mode %ux%u, buffer too small\n", modes[i].w, modes[i].h);
        }
    }

    if (*buf) {
        buf[strlen(buf) - 1] = 0;
        ri.Printf(PRINT_ALL, "Available modes: '%s'\n", buf);
        ri.Cvar_Set("r_availableModes", buf);
    }

    SDL_free(modes);
}



/* Creates the window for a mode. Returns qfalse, with no window, on failure. */
static qboolean VKimp_SetMode(int in_mode, qboolean in_fullscreen, qboolean in_noborder) {
    SDL_DisplayMode desktopMode;
    SDL_Surface*    icon = NULL;
    Uint32          flags = SDL_WINDOW_SHOWN | SDL_WINDOW_VULKAN;
    int             display = 0;
    int             x = SDL_WINDOWPOS_UNDEFINED;
    int             y = SDL_WINDOWPOS_UNDEFINED;

    ri.Printf(PRINT_ALL, "Initializing Vulkan display\n");

    if (r_allowResize->integer) {
        flags |= SDL_WINDOW_RESIZABLE;
    }

#ifdef USE_ICON
    icon = SDL_CreateRGBSurfaceFrom((void*)CLIENT_WINDOW_ICON.pixel_data, CLIENT_WINDOW_ICON.width, CLIENT_WINDOW_ICON.height, CLIENT_WINDOW_ICON.bytes_per_pixel * 8, CLIENT_WINDOW_ICON.bytes_per_pixel * CLIENT_WINDOW_ICON.width,
#ifdef Q3_LITTLE_ENDIAN
                                    0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000
#else
                                    0xFF000000, 0x00FF0000, 0x0000FF00, 0x000000FF
#endif
    );
#endif

    if (SDL_window != NULL) {
        display = SDL_GetWindowDisplayIndex(SDL_window);
        if (display < 0) {
            display = 0;
        }
    }

    if (SDL_GetDesktopDisplayMode(display, &desktopMode) == 0) {
        displayAspect = (float)desktopMode.w / (float)desktopMode.h;
        ri.Printf(PRINT_ALL, "Display aspect: %.3f\n", displayAspect);
    } else {
        Com_Memset(&desktopMode, 0, sizeof(desktopMode));
        ri.Printf(PRINT_ALL, "Cannot determine display aspect, assuming 1.333\n");
    }

    ri.Printf(PRINT_ALL, "...setting mode %d:", in_mode);

    if (in_mode == -2) {
        if (desktopMode.h > 0) {
            glConfig.vidWidth  = desktopMode.w;
            glConfig.vidHeight = desktopMode.h;
        } else {
            glConfig.vidWidth  = SCREEN_WIDTH;
            glConfig.vidHeight = SCREEN_HEIGHT;
            ri.Printf(PRINT_ALL, "Cannot determine display resolution, assuming %ix%i\n", SCREEN_WIDTH, SCREEN_HEIGHT);
        }
        glConfig.windowAspect = (float)glConfig.vidWidth / (float)glConfig.vidHeight;
    } else if (!R_GetModeInfo(&glConfig.vidWidth, &glConfig.vidHeight, &glConfig.windowAspect, in_mode)) {
        ri.Printf(PRINT_ALL, " invalid mode\n");
        SDL_FreeSurface(icon);
        return qfalse;
    }
    ri.Printf(PRINT_ALL, " %d %d\n", glConfig.vidWidth, glConfig.vidHeight);

    if (r_centerWindow->integer && !in_fullscreen) {
        x = (desktopMode.w / 2) - (glConfig.vidWidth / 2);
        y = (desktopMode.h / 2) - (glConfig.vidHeight / 2);
    }

    if (SDL_window != NULL) {
        SDL_GetWindowPosition(SDL_window, &x, &y);
        SDL_DestroyWindow(SDL_window);
        SDL_window = NULL;
    }

    if (in_fullscreen) {
        flags |= SDL_WINDOW_FULLSCREEN;
        glConfig.isFullscreen = qtrue;
    } else {
        if (in_noborder) {
            flags |= SDL_WINDOW_BORDERLESS;
        }
        glConfig.isFullscreen = qfalse;
    }

    SDL_window = SDL_CreateWindow(CLIENT_WINDOW_TITLE, x, y, glConfig.vidWidth, glConfig.vidHeight, flags);
    if (!SDL_window) {
        ri.Printf(PRINT_ALL, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_FreeSurface(icon);
        return qfalse;
    }

    if (in_fullscreen) {
        SDL_DisplayMode mode = {0};

        mode.format       = SDL_PIXELFORMAT_RGB24;
        mode.w            = glConfig.vidWidth;
        mode.h            = glConfig.vidHeight;
        mode.refresh_rate = glConfig.displayFrequency = ri.Cvar_VariableIntegerValue("r_displayRefresh");

        if (SDL_SetWindowDisplayMode(SDL_window, &mode) < 0) {
            ri.Printf(PRINT_ALL, "SDL_SetWindowDisplayMode failed: %s\n", SDL_GetError());
            SDL_DestroyWindow(SDL_window);
            SDL_window = NULL;
            SDL_FreeSurface(icon);
            return qfalse;
        }
    }

    SDL_SetWindowIcon(SDL_window, icon);
    SDL_FreeSurface(icon);

    VKimp_DetectAvailableModes();

    return qtrue;
}



static qboolean VKimp_StartDriverAndSetMode(int in_mode, qboolean in_fullscreen, qboolean in_noborder) {
    if (!SDL_WasInit(SDL_INIT_VIDEO)) {
        const char* driverName;

        if (SDL_Init(SDL_INIT_VIDEO) != 0) {
            ri.Printf(PRINT_ALL, "SDL_Init( SDL_INIT_VIDEO ) FAILED (%s)\n", SDL_GetError());
            return qfalse;
        }

        driverName = SDL_GetCurrentVideoDriver();
        ri.Printf(PRINT_ALL, "SDL using driver \"%s\"\n", driverName);
        ri.Cvar_Set("r_sdlDriver", driverName);
    }

    // SDL must use the library the renderer loaded; on macOS it can't find a bundled one itself
    if (!s_sdlVulkanLoaded) {
        if (SDL_Vulkan_LoadLibrary(vk_library_path()) != 0) {
            ri.Printf(PRINT_ALL, "SDL_Vulkan_LoadLibrary failed: %s\n", SDL_GetError());
            return qfalse;
        }
        s_sdlVulkanLoaded = qtrue;
    }

    if (in_fullscreen && ri.Cvar_VariableIntegerValue("in_nograb")) {
        ri.Printf(PRINT_ALL, "Fullscreen not allowed with in_nograb 1\n");
        ri.Cvar_Set("r_fullscreen", "0");
        r_fullscreen->modified = qfalse;
        in_fullscreen          = qfalse;
    }

    if (!VKimp_SetMode(in_mode, in_fullscreen, in_noborder)) {
        ri.Printf(PRINT_ALL, "...WARNING: could not set the given mode (%d)\n", in_mode);
        return qfalse;
    }

    return qtrue;
}



/* Instance and surface for the window, then the device that will draw to it. */
static void VKimp_CreateDevice(void) {
    const char* extensions[8];
    unsigned    numExtensions = ARRAY_LEN(extensions);

    if (!SDL_Vulkan_GetInstanceExtensions(SDL_window, &numExtensions, extensions)) {
        ri.Error(ERR_FATAL, "SDL_Vulkan_GetInstanceExtensions failed: %s", SDL_GetError());
    }

    vk_create_instance(extensions, numExtensions);

    if (!SDL_Vulkan_CreateSurface(SDL_window, vk.instance, &vk.surface)) {
        ri.Error(ERR_FATAL, "SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
    }

    vk_create_device();
}



/* Fills the parts of glconfig_t that cgame and UI read. */
static void VKimp_FillConfig(void) {
    const VkPhysicalDeviceProperties* props = &vk.deviceProperties;

    glConfig.driverType          = GLDRV_ICD;
    glConfig.hardwareType        = GLHW_GENERIC;
    glConfig.colorBits           = 24;
    glConfig.depthBits           = 24;
    glConfig.stencilBits         = 0;  // stencil passes (r_measureOverdraw, stencil shadows) aren't supported
    glConfig.maxTextureSize      = props->limits.maxImageDimension2D;
    glConfig.numTextureUnits     = 8;
    glConfig.textureCompression  = TC_NONE;
    glConfig.textureEnvAddAvailable = qtrue;

    Q_strncpyz(glConfig.vendor_string, "Vulkan", sizeof(glConfig.vendor_string));
    Q_strncpyz(glConfig.renderer_string, props->deviceName, sizeof(glConfig.renderer_string));
    Com_sprintf(glConfig.version_string, sizeof(glConfig.version_string), "Vulkan %u.%u.%u", VK_API_VERSION_MAJOR(props->apiVersion), VK_API_VERSION_MINOR(props->apiVersion), VK_API_VERSION_PATCH(props->apiVersion));
    glConfig.extensions_string[0] = 0;

    // probed with the ramp the display already has, read and written back unchanged: SDL's
    // read can succeed where setting can't (Wayland, X11, sdl2-compat return a made-up identity)
    s_haveOriginalRamp = qfalse;
#ifdef _WIN32
    // hardware gamma doesn't work over remote desktop
    if (GetSystemMetrics(SM_REMOTESESSION)) {
        ri.Printf(PRINT_ALL, "Detected running in Terminal Services session, disabling hardware gamma support.\n");
    } else
#endif
    if (!r_ignorehwgamma->integer) {
        s_haveOriginalRamp = SDL_GetWindowGammaRamp(SDL_window, s_originalRamp[0], s_originalRamp[1], s_originalRamp[2]) >= 0 &&
                             SDL_SetWindowGammaRamp(SDL_window, s_originalRamp[0], s_originalRamp[1], s_originalRamp[2]) >= 0;
    }
    glConfig.deviceSupportsGamma = s_haveOriginalRamp;
}



/* Puts back the display's gamma ramp as it was when the window was made. */
void VKimp_RestoreGamma(void) {
    if (s_haveOriginalRamp && SDL_window) {
        SDL_SetWindowGammaRamp(SDL_window, s_originalRamp[0], s_originalRamp[1], s_originalRamp[2]);
    }
}



/*
 * Creates the window (falling back to safer modes as sdl_glimp.c does), the
 * Vulkan instance, surface and device, then hands the window to input.
 */
void VKimp_Init(void) {
    r_sdlDriver    = ri.Cvar_Get("r_sdlDriver", "", CVAR_ROM);
    r_allowResize  = ri.Cvar_Get("r_allowResize", "0", CVAR_ARCHIVE | CVAR_LATCH);
    r_centerWindow = ri.Cvar_Get("r_centerWindow", "0", CVAR_ARCHIVE | CVAR_LATCH);
    ri.Cvar_Get("r_availableModes", "", CVAR_ROM);

    if (ri.Cvar_VariableIntegerValue("com_abnormalExit")) {
        ri.Cvar_Set("r_mode", va("%d", R_MODE_FALLBACK));
        ri.Cvar_Set("r_fullscreen", "0");
        ri.Cvar_Set("r_centerWindow", "0");
        ri.Cvar_Set("com_abnormalExit", "0");
    }

    ri.Sys_GLimpInit();

    if (!VKimp_StartDriverAndSetMode(r_mode->integer, r_fullscreen->integer, r_noborder->integer)) {
        ri.Sys_GLimpSafeInit();

        if (!VKimp_StartDriverAndSetMode(r_mode->integer, r_fullscreen->integer, qfalse)) {
            if (r_mode->integer == R_MODE_FALLBACK) {
                ri.Error(ERR_FATAL, "VKimp_Init() - could not create a window");
            }

            ri.Printf(PRINT_ALL, "Setting r_mode %d failed, falling back on r_mode %d\n", r_mode->integer, R_MODE_FALLBACK);
            if (!VKimp_StartDriverAndSetMode(R_MODE_FALLBACK, qfalse, qfalse)) {
                ri.Error(ERR_FATAL, "VKimp_Init() - could not create a window");
            }
        }
    }

    VKimp_CreateDevice();
    VKimp_FillConfig();

    // input needs SDL_INIT_VIDEO and the window
    ri.IN_Init(SDL_window);
}



/* The renderer has already destroyed everything it built on the window. */
void VKimp_Shutdown(void) {
    ri.IN_Shutdown();

    if (SDL_window) {
        SDL_DestroyWindow(SDL_window);
        SDL_window = NULL;
    }

    if (s_sdlVulkanLoaded) {
        SDL_Vulkan_UnloadLibrary();
        s_sdlVulkanLoaded = qfalse;
    }

    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}



/* Applies r_fullscreen changes; the swapchain notices the new size itself. */
void VKimp_EndFrame(void) {
    int      fullscreen;
    qboolean sdlToggled;

    if (!r_fullscreen->modified) {
        return;
    }

    fullscreen = !!(SDL_GetWindowFlags(SDL_window) & SDL_WINDOW_FULLSCREEN);

    if (r_fullscreen->integer && ri.Cvar_VariableIntegerValue("in_nograb")) {
        ri.Printf(PRINT_ALL, "Fullscreen not allowed with in_nograb 1\n");
        ri.Cvar_Set("r_fullscreen", "0");
        r_fullscreen->modified = qfalse;
    }

    if (!!r_fullscreen->integer != fullscreen) {
        sdlToggled = SDL_SetWindowFullscreen(SDL_window, r_fullscreen->integer) >= 0;
        if (!sdlToggled) {
            ri.Cmd_ExecuteText(EXEC_APPEND, "vid_restart\n");
        }
        ri.IN_Restart();
    }

    r_fullscreen->modified = qfalse;
}
