/*
 * vk_bootstrap.c -- temporary renderer entry point.
 *
 * Drives the Vulkan back end (window, device, swapchain, frames in flight)
 * and clears the screen. Every other refexport_t entry is a no-op stub.
 * It goes away once the forked front end (tr_init.c and friends) is built;
 * the cvars and mode table here mirror tr_init.c so nothing changes for
 * players when that happens.
 */

#include "vk_imp.h"

refimport_t ri;
glconfig_t  glConfig;
float       displayAspect;

cvar_t* r_mode;
cvar_t* r_fullscreen;
cvar_t* r_noborder;
cvar_t* r_displayRefresh;
cvar_t* r_ignorehwgamma;

static cvar_t* r_customwidth;
static cvar_t* r_customheight;
static cvar_t* r_customPixelAspect;
static cvar_t* r_swapInterval;
static cvar_t* r_framesInFlight;
static cvar_t* r_clear;

static qboolean s_deviceReady;  // survives RE_Shutdown(qfalse) on map changes



// --- Mode table: a copy of tr_init.c's ---

typedef struct vidmode_s {
    const char* description;
    int         width, height;
    float       pixelAspect;  // pixel width / height
} vidmode_t;

static const vidmode_t r_vidModes[] = {
    // [QL] mode table from quakelive_steam.exe binary
    {"Mode  0: 320x240", 320, 240, 1},
    {"Mode  1: 400x300", 400, 300, 1},
    {"Mode  2: 512x384", 512, 384, 1},
    {"Mode  3: 640x360", 640, 360, 1},
    {"Mode  4: 640x400", 640, 400, 1},
    {"Mode  5: 640x480", 640, 480, 1},
    {"Mode  6: 800x450", 800, 450, 1},
    {"Mode  7: 852x480", 852, 480, 1},
    {"Mode  8: 800x500", 800, 500, 1},
    {"Mode  9: 800x600", 800, 600, 1},
    {"Mode 10: 1024x640", 1024, 640, 1},
    {"Mode 11: 1024x576", 1024, 576, 1},
    {"Mode 12: 1024x768", 1024, 768, 1},
    {"Mode 13: 1152x864", 1152, 864, 1},
    {"Mode 14: 1280x720", 1280, 720, 1},
    {"Mode 15: 1280x768", 1280, 768, 1},
    {"Mode 16: 1280x800", 1280, 800, 1},
    {"Mode 17: 1280x1024", 1280, 1024, 1},
    {"Mode 18: 1440x900", 1440, 900, 1},
    {"Mode 19: 1600x900", 1600, 900, 1},
    {"Mode 20: 1600x1000", 1600, 1000, 1},
    {"Mode 21: 1680x1050", 1680, 1050, 1},
    {"Mode 22: 1600x1200", 1600, 1200, 1},
    {"Mode 23: 1920x1080", 1920, 1080, 1},
    {"Mode 24: 1920x1200", 1920, 1200, 1},
    {"Mode 25: 1920x1440", 1920, 1440, 1},
    {"Mode 26: 2048x1536", 2048, 1536, 1},
    {"Mode 27: 2560x1600", 2560, 1600, 1},
};



qboolean R_GetModeInfo(int* width, int* height, float* windowAspect, int mode) {
    float pixelAspect;

    if (mode < -1 || mode >= (int)ARRAY_LEN(r_vidModes)) {
        return qfalse;
    }

    if (mode == -1) {
        *width      = r_customwidth->integer;
        *height     = r_customheight->integer;
        pixelAspect = r_customPixelAspect->value;
    } else {
        *width      = r_vidModes[mode].width;
        *height     = r_vidModes[mode].height;
        pixelAspect = r_vidModes[mode].pixelAspect;
    }

    *windowAspect = (float)*width / (*height * pixelAspect);

    return qtrue;
}



/* Names, defaults and flags as in tr_init.c's R_Register. */
static void R_Register(void) {
    r_mode              = ri.Cvar_Get("r_mode", "-2", CVAR_ARCHIVE | CVAR_LATCH);
    r_fullscreen        = ri.Cvar_Get("r_fullscreen", "0", CVAR_ARCHIVE);
    r_noborder          = ri.Cvar_Get("r_noborder", "0", CVAR_ARCHIVE | CVAR_LATCH);
    r_customwidth       = ri.Cvar_Get("r_customwidth", "1920", CVAR_ARCHIVE | CVAR_LATCH);
    r_customheight      = ri.Cvar_Get("r_customheight", "1080", CVAR_ARCHIVE | CVAR_LATCH);
    r_customPixelAspect = ri.Cvar_Get("r_customPixelAspect", "1", CVAR_ARCHIVE | CVAR_LATCH);
    r_ignorehwgamma     = ri.Cvar_Get("r_ignorehwgamma", "0", CVAR_ARCHIVE | CVAR_LATCH);
    r_displayRefresh    = ri.Cvar_Get("r_displayRefresh", "0", CVAR_LATCH);
    r_swapInterval      = ri.Cvar_Get("r_swapInterval", "0", CVAR_ARCHIVE | CVAR_LATCH);
    r_clear             = ri.Cvar_Get("r_clear", "0", CVAR_CHEAT);
    ri.Cvar_CheckRange(r_displayRefresh, 0, 200, qtrue);

    r_framesInFlight = ri.Cvar_Get("r_framesInFlight", "2", CVAR_ARCHIVE);
    ri.Cvar_CheckRange(r_framesInFlight, 1, VK_MAX_FRAMES_IN_FLIGHT, qtrue);
    ri.Cvar_SetDescription(r_framesInFlight, "Frames the CPU may queue ahead of the GPU. 1 is lowest latency, higher smooths uneven frame times. Takes effect immediately.");
}



static void RE_BeginRegistration(glconfig_t* out_config) {
    int width, height;

    if (!s_deviceReady) {
        R_Register();
        VKimp_Init();

        VKimp_GetDrawableSize(&width, &height);
        vk_create_swapchain(width, height, r_swapInterval->integer != 0);
        vk_create_frames(r_framesInFlight->integer);
        r_framesInFlight->modified = qfalse;

        s_deviceReady = qtrue;
    }

    *out_config = glConfig;
}



/* Map changes pass qfalse and keep the window, device and swapchain. */
static void RE_Shutdown(qboolean destroyWindow) {
    if (!s_deviceReady) {
        return;
    }

    // an error can longjmp out mid-frame; finish that frame before anything is freed
    vk_discard_frame();

    if (!destroyWindow) {
        return;
    }

    vkDeviceWaitIdle(vk.device);
    vk_destroy_frames();
    vk_destroy_swapchain();
    vk_destroy_device();
    vk_destroy_instance();
    VKimp_Shutdown();
    vk_unload_library();

    Com_Memset(&vk, 0, sizeof(vk));
    Com_Memset(&glConfig, 0, sizeof(glConfig));
    s_deviceReady = qfalse;
}



static void RE_BeginFrame(stereoFrame_t stereoFrame) {
    static const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    static const float pink[4]  = {1.0f, 0.0f, 0.5f, 1.0f};  // r_clear, as in tr_backend.c
    int                width, height;

    if (r_framesInFlight->modified) {
        vkDeviceWaitIdle(vk.device);
        vk_destroy_frames();
        vk_create_frames(r_framesInFlight->integer);
        r_framesInFlight->modified = qfalse;
    }

    if (vk.swapchainStale) {
        VKimp_GetDrawableSize(&width, &height);
        vkDeviceWaitIdle(vk.device);
        vk_create_swapchain(width, height, r_swapInterval->integer != 0);
    }

    if (r_clear->integer) {
        vk_begin_frame(pink);
    } else {
        vk_begin_frame(black);
    }
}



static void RE_EndFrame(int* frontEndMsec, int* backEndMsec) {
    vk_end_frame();
    VKimp_EndFrame();

    if (frontEndMsec) {
        *frontEndMsec = 0;
    }
    if (backEndMsec) {
        *backEndMsec = 0;
    }
}



// --- Stubs until the front end is ported ---

static qhandle_t RE_RegisterStub(const char* name) { return 0; }
static void RE_LoadWorldStub(const char* name) {}
static void RE_SetWorldVisDataStub(const byte* vis) {}
static void RE_EndRegistrationStub(void) {}
static void RE_ClearSceneStub(void) {}
static void RE_AddRefEntityToSceneStub(const refEntity_t* re) {}
static void RE_AddPolyToSceneStub(qhandle_t hShader, int numVerts, const polyVert_t* verts, int num) {}
static int RE_LightForPointStub(vec3_t point, vec3_t ambientLight, vec3_t directedLight, vec3_t lightDir) { return qfalse; }
static void RE_AddLightToSceneStub(const vec3_t org, float intensity, float r, float g, float b) {}
static void RE_RenderSceneStub(const refdef_t* fd) {}
static void RE_SetColorStub(const float* rgba) {}
static void RE_StretchPicStub(float x, float y, float w, float h, float s1, float t1, float s2, float t2, qhandle_t hShader) {}
static void RE_StretchRawStub(int x, int y, int w, int h, int cols, int rows, const byte* data, int client, qboolean dirty) {}
static void RE_UploadCinematicStub(int w, int h, int cols, int rows, const byte* data, int client, qboolean dirty) {}
static int RE_MarkFragmentsStub(int numPoints, const vec3_t* points, const vec3_t projection, int maxPoints, vec3_t pointBuffer, int maxFragments, markFragment_t* fragmentBuffer) { return 0; }
static void RE_RemapShaderStub(const char* oldShader, const char* newShader, const char* offsetTime) {}
static qboolean RE_inPVSStub(const vec3_t p1, const vec3_t p2) { return qtrue; }
static void RE_TakeVideoFrameStub(int h, int w, byte* captureBuffer, byte* encodeBuffer, qboolean motionJpeg) {}
static void RE_SetCompositionFontStub(int fontIndex, float scale) {}

static int RE_LerpTagStub(orientation_t* tag, qhandle_t model, int startFrame, int endFrame, float frac, const char* tagName) {
    AxisClear(tag->axis);
    VectorClear(tag->origin);
    return qfalse;
}

static void RE_ModelBoundsStub(qhandle_t model, vec3_t mins, vec3_t maxs) {
    VectorClear(mins);
    VectorClear(maxs);
}

static void RE_RegisterFontStub(const char* fontName, int pointSize, fontInfo_t* font) {
    if (font) {
        Com_Memset(font, 0, sizeof(*font));
    }
}

static void RE_Font_DrawStringStub(int x, int y, const char* text, int fontIndex, float scale, int limit, float* maxX, int flags) {
    if (maxX) {
        *maxX = x;
    }
}

// callers pass NULL for the outputs they don't want, as tr_font_gl.c allows
static void RE_TextBoundsStub(const char* text, int start, int limit, float scale, int fontIndex, int* outX, int* outY, int* outW, int* outH) {
    if (outX) {
        *outX = 0;
    }
    if (outY) {
        *outY = 0;
    }
    if (outW) {
        *outW = 0;
    }
    if (outH) {
        *outH = 0;
    }
}

static void RE_GetGlyphInfoStub(int fontIndex, int charValue, glyphInfo_t* glyph) {
    if (glyph) {
        Com_Memset(glyph, 0, sizeof(*glyph));
    }
}

static qboolean RE_GetEntityTokenStub(char* buffer, int size) {
    if (size > 0) {
        buffer[0] = 0;
    }
    return qfalse;
}

static void RE_Get_AdvertisementsStub(int* num, float* verts, char shaders[][MAX_QPATH]) {
    if (num) {
        *num = 0;
    }
}



/*
 * Returns NULL, with the reason already printed, when this machine can't
 * run Vulkan 1.3; the engine then loads the OpenGL renderer instead. Must
 * not register commands before the probe passes: on failure this library
 * is unloaded straight away.
 */
#ifdef USE_RENDERER_DLOPEN
Q_EXPORT refexport_t* QDECL GetRefAPI(int apiVersion, refimport_t* rimp) {
#else
refexport_t* GetRefAPI(int apiVersion, refimport_t* rimp) {
#endif
    static refexport_t re;

    ri = *rimp;
    Com_Memset(&re, 0, sizeof(re));

    if (apiVersion != REF_API_VERSION) {
        ri.Printf(PRINT_ALL, "Mismatched REF_API_VERSION: expected %i, got %i\n", REF_API_VERSION, apiVersion);
        return NULL;
    }

    ri.Cvar_Get("r_vkSimulateNoDevice", "0", CVAR_TEMP);
    if (!vk_probe()) {
        return NULL;
    }

    re.Shutdown            = RE_Shutdown;
    re.BeginRegistration   = RE_BeginRegistration;
    re.RegisterModel       = RE_RegisterStub;
    re.RegisterSkin        = RE_RegisterStub;
    re.RegisterShader      = RE_RegisterStub;
    re.RegisterShaderNoMip = RE_RegisterStub;
    re.LoadWorld           = RE_LoadWorldStub;
    re.SetWorldVisData     = RE_SetWorldVisDataStub;
    re.EndRegistration     = RE_EndRegistrationStub;

    re.BeginFrame = RE_BeginFrame;
    re.EndFrame   = RE_EndFrame;

    re.MarkFragments = RE_MarkFragmentsStub;
    re.LerpTag       = RE_LerpTagStub;
    re.ModelBounds   = RE_ModelBoundsStub;

    re.ClearScene              = RE_ClearSceneStub;
    re.AddRefEntityToScene     = RE_AddRefEntityToSceneStub;
    re.AddPolyToScene          = RE_AddPolyToSceneStub;
    re.LightForPoint           = RE_LightForPointStub;
    re.AddLightToScene         = RE_AddLightToSceneStub;
    re.AddAdditiveLightToScene = RE_AddLightToSceneStub;
    re.RenderScene             = RE_RenderSceneStub;

    re.SetColor           = RE_SetColorStub;
    re.DrawStretchPic     = RE_StretchPicStub;
    re.DrawStretchRaw     = RE_StretchRawStub;
    re.UploadCinematic    = RE_UploadCinematicStub;
    re.Get_Advertisements = RE_Get_AdvertisementsStub;

    re.RegisterFont       = RE_RegisterFontStub;
    re.Font_DrawString    = RE_Font_DrawStringStub;
    re.TextBounds         = RE_TextBoundsStub;
    re.GetGlyphInfo       = RE_GetGlyphInfoStub;
    re.SetCompositionFont = RE_SetCompositionFontStub;
    re.RemapShader        = RE_RemapShaderStub;
    re.GetEntityToken     = RE_GetEntityTokenStub;
    re.inPVS              = RE_inPVSStub;

    re.TakeVideoFrame = RE_TakeVideoFrameStub;

    return &re;
}
