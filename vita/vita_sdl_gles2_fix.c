// Workaround for a Cg syntax bug in VitaSDK's prebuilt libSDL2.a (SDL2 2.32.8):
// SDL_shaders_gles2_cg.c defines YUV fragment shaders (indices 6..16) with
// "uniform vec4 u_modulation," (GLSL "vec4" + trailing comma) and "vec3(...)".
// Because GLES2_CreateRenderer precompiles shaders 0..16 at startup, shader 6 fails
// under sceShaccCg ("Failed to load the shader 6"), forcing SDL2 to fall back from
// "opengles2" to GLES 1.1 ("opengles") and disabling vitaGL programmable shaders.
//
// Linked with -Wl,--wrap=GLES2_GetShader: shaders 0..5 (vertex + solid + RGBA/RGB/
// ABGR/BGR) pass straight through untouched; unused YUV/OES shaders 6..17 return a
// valid Cg fragment shader so GLES2_CreateRenderer succeeds cleanly.

extern const char* __real_GLES2_GetShader(int type);

static const char kVitaCgFallbackFrag[] =
    "float4 main(uniform sampler2D u_texture, float4 v_color : COLOR, float2 v_texCoord : TEXCOORD0) : COLOR {\n"
    "  return tex2D(u_texture, v_texCoord) * v_color;\n"
    "}\n";

const char* __wrap_GLES2_GetShader(int type)
{
    if (type >= 6 && type <= 17)
        return kVitaCgFallbackFrag;
    return __real_GLES2_GetShader(type);
}

// Suppress vitaGL's built-in 3D rotating cube startup splashscreen during vglInitExtended().
// Verified against libvitaGL.a (gxm.o/splashscreen.o): is_splashscreen_active stays 0 in .bss,
// so scene_reset() and vglSwapBuffers() cleanly skip clear_splashscreen() and splash_mutex.
void __wrap_invoke_splashscreen(void)
{
}

// Raise vitaGL's OS user-RAM reservation (ram_threshold) from SDL2 2.32.8's hardcoded 12 MB
// (0xC00000) to at least 24 MB. Without extra OS headroom, worker thread stacks (2 MB emu +
// 512 KB helpers), PSVshell/overlay plugins, RetroAchievements/net sysmodules, and background
// save threads can exhaust freeUser (3-5 MB left on a clean Vita) and trigger C2-12828-1.
// vitaGL still claims all 112 MB CDRAM plus the remaining ~60-74 MB user RAM pool.
extern unsigned char __real_vglInitExtended(int legacy_pool_size, int width, int height,
                                            int ram_threshold, int msaa);

unsigned char __wrap_vglInitExtended(int legacy_pool_size, int width, int height,
                                     int ram_threshold, int msaa)
{
    const int kMinRamThreshold = 24 * 1024 * 1024;
    if (ram_threshold < kMinRamThreshold)
        ram_threshold = kMinRamThreshold;
    return __real_vglInitExtended(legacy_pool_size, width, height, ram_threshold, msaa);
}
