// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 ssrecomp / FullDex / PS Vita port contributors.
// ssrecomp: the widescreen view's polygons drawn by OpenGL (GPU3D_WideGpu.h): on a PC, to test
// the graphics chip's version of the picture against GPU3D_Wide.cpp's own rasteriser, and for
// WORLD ON GPU in the PC all-games program (high WORLD DETAIL, 4K, without the processor's cost).
// Its context is made by the frontend's hook (GLThreadRenderer::CreateContext). In the headless
// tests it is made on the thread that draws and stays current there (everything runs on one
// thread). In play (WideGpuGLThreaded) it lives on a thread of its own (WideGpuGLWorker), which
// draws each picture and copies it out while the emulation goes on: the frames are drawn by the
// 3D render thread and waited for on the main one, where SDL may draw with OpenGL too, and a
// context can be current on one thread at a time.
#ifdef OGLRENDERER_ENABLED
#include "GPU3D_WideGpu.h"

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include "OpenGLSupport.h"
#ifdef __ANDROID__
#include <sched.h>
#include <unistd.h>
#endif
#include "GPU3D_GLThread.h"

#include "wide_gpu/wide_vsh_text.h"
#include "wide_gpu/wide_fsh_text.h"
#include "wide_gpu/final_vsh_text.h"
#include "wide_gpu/final_fsh_text.h"

namespace melonDS
{
void* (*WideGpuGLGetProc)(const char* name) = nullptr;
bool WideGpuGLThreaded = false;
void (*WideGpuGLRelease)() = nullptr;

namespace
{
typedef void (*ClipControlFn)(GLenum origin, GLenum depth);
constexpr GLenum LowerLeft = 0x8CA1, ZeroToOne = 0x935F; // GL_LOWER_LEFT, GL_ZERO_TO_ONE

// OpenGL ES (a phone: Android), where a few things are spelled differently: see Source, Texture,
// Fetch and the final pass. Set by Init from the context's version.
bool IsES = false;
// What OpenGL ES needs done differently and desktop OpenGL can do too (vertices as attributes,
// no noperspective, red and blue swapped for the read-back): on with OpenGL ES, and on a PC with
// SSR_WIDEGPU_ES=1, so that the headless tests can compare those paths' pictures with the others.
bool EsPaths = false;

// The shaders are written for deko3D's compiler (GLSL 4.60); OpenGL 4.3 takes them as 4.30,
// OpenGL ES 3.2 as 3.20 es with its precisions named and WIDE_ES defined (wide_vsh.glsl).
std::string Source(const unsigned char* text, size_t size)
{
    std::string s(reinterpret_cast<const char*>(text), size);
    const size_t at = s.find("#version 460");
    if (at != std::string::npos)
        s.replace(at, 12, IsES ? "#version 320 es\n#define WIDE_ES 1\nprecision highp float;\nprecision highp int;\n"
                                 "precision highp sampler2D;\nprecision highp usampler2D;\nprecision highp usamplerBuffer;"
                               : EsPaths ? "#version 430 core\n#define WIDE_ES 1" : "#version 430 core");
    return s;
}

// The same with a #define after the #version line (a variant: see wide_fsh.glsl).
std::string Variant(std::string s, const char* define)
{
    const size_t eol = s.find('\n');
    s.insert(eol + 1, std::string("#define ") + define + " 1\n");
    return s;
}

class WideGpuGL : public WideGpuBackend
{
public:
    const char* Name() const override { return "OpenGL"; }

    bool Init(std::string& info)
    {
        // (SSR_WIDEGPU_SHADER=texbuf: the Switch's variant, the texture memory read as buffer
        // textures, to check its pictures here.)
        const char* glVersion = (const char*)glGetString(GL_VERSION);
        IsES = glVersion && strstr(glVersion, "OpenGL ES");
        EsPaths = IsES || getenv("SSR_WIDEGPU_ES") != nullptr;
        if (EsPaths && !IsES) fprintf(stderr, "[widegpu] OpenGL: the OpenGL ES paths (SSR_WIDEGPU_ES)\n");
        if (IsES)
        {
            // (What the shaders need of it: storage buffers in both stages.)
            GLint vs = 0, fs = 0;
            glGetIntegerv(0x90D6 /* GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS */, &vs);
            glGetIntegerv(0x90DA /* GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS */, &fs);
            fprintf(stderr, "[widegpu] %s: storage buffers a vertex shader %d, a fragment shader %d\n", glVersion, (int)vs, (int)fs);
            // (The vertex shader takes its vertices as attributes there: phones' graphics chips
            // give it none, Mali 0.)
            if (fs < 3)
            {
                info = "this graphics chip gives the shaders too few storage buffers";
                return false;
            }
        }
        const char* variant = getenv("SSR_WIDEGPU_SHADER");
        TexBuf = variant && !strcmp(variant, "texbuf");
        std::string fsh = Source(wide_fsh_text, sizeof(wide_fsh_text));
        if (TexBuf)
        {
            fsh = Variant(fsh, "WIDE_TEXBUF");
            fprintf(stderr, "[widegpu] OpenGL: the buffer-texture fragment shader\n");
        }
        if (!OpenGL::CompileVertexFragmentProgram(MainProgram, Source(wide_vsh_text, sizeof(wide_vsh_text)),
                fsh, "WideMain", {}, {}) ||
            !OpenGL::CompileVertexFragmentProgram(EarlyProgram, Source(wide_vsh_text, sizeof(wide_vsh_text)),
                Variant(fsh, "WIDE_EARLY"), "WideEarly", {}, {}) ||
            !OpenGL::CompileVertexFragmentProgram(FinalProgram, Source(final_vsh_text, sizeof(final_vsh_text)),
                EsPaths ? Variant(Source(final_fsh_text, sizeof(final_fsh_text)), "WIDE_SWAP_RB") : Source(final_fsh_text, sizeof(final_fsh_text)),
                "WideFinal", {}, {}))
        {
            info = "the shaders did not compile (see the log)";
            return false;
        }
        if (EsPaths)
        {
            // (What each draw is told, as a plain uniform there: see wide_vsh.glsl.)
            DrawLoc[0] = glGetUniformLocation(MainProgram, "uDraw");
            DrawLoc[1] = glGetUniformLocation(EarlyProgram, "uDraw");
        }
        glGenBuffers(1, &FrameUBO);
        glGenBuffers(1, &DrawUBO);
        glGenBuffers(4, SSBO);
        glGenBuffers(1, &ReadPBO);
        glGenVertexArrays(1, &EmptyVAO);
        if (EsPaths)
        {
            // The vertices as attributes, from the buffer the desktop's shader reads as storage.
            glGenVertexArrays(1, &VertexVAO);
            glBindVertexArray(VertexVAO);
            glBindBuffer(GL_ARRAY_BUFFER, SSBO[0]);
            const GLsizei stride = (GLsizei)sizeof(WideGpuVertex);
            for (GLuint i = 0; i < 4; i++) glEnableVertexAttribArray(i);
            glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, (const void*)0);
            glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, (const void*)16);
            glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, stride, (const void*)32);
            glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, stride, (const void*)36);
            glBindVertexArray(0);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, SSBO[2]);
        glBufferData(GL_SHADER_STORAGE_BUFFER, 512 * 1024, nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, SSBO[3]);
        glBufferData(GL_SHADER_STORAGE_BUFFER, 128 * 1024, nullptr, GL_DYNAMIC_DRAW);
        glGenTextures(4, BufTex);
        glGenBuffers(1, &AtlasBuf);
        glBindBuffer(GL_TEXTURE_BUFFER, AtlasBuf);
        glBufferData(GL_TEXTURE_BUFFER, WideGpuAtlas::Capacity * 4, nullptr, GL_DYNAMIC_DRAW);
        const GLenum formats[4] = { GL_R8UI, GL_R16UI, GL_R16UI, GL_R32UI };
        for (int i = 0; i < 4 && (TexBuf || !IsES); i++)
        {
            glBindTexture(GL_TEXTURE_BUFFER, BufTex[i]);
            glTexBuffer(GL_TEXTURE_BUFFER, formats[i], i == 3 ? AtlasBuf : SSBO[i < 2 ? 2 : 3]);
        }
        glBindTexture(GL_TEXTURE_BUFFER, 0);
        glBindBuffer(GL_UNIFORM_BUFFER, FrameUBO);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(WideGpuFrameConstants), nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, DrawUBO);
        glBufferData(GL_UNIFORM_BUFFER, 16, nullptr, GL_DYNAMIC_DRAW);
        if (WideGpuGLGetProc) ClipControl = (ClipControlFn)WideGpuGLGetProc(IsES ? "glClipControlEXT" : "glClipControl");
        if (IsES)
        {
            // (Only where the extension is really there: a name alone may be answered with a stub.)
            const char* ext = (const char*)glGetString(GL_EXTENSIONS);
            if (!ext || !strstr(ext, "GL_EXT_clip_control")) ClipControl = nullptr;
            fprintf(stderr, "[widegpu] depth from 0 to 1 (glClipControl): %s\n", ClipControl ? "yes" : "no");
        }
        return glGetError() == GL_NO_ERROR;
    }

    ~WideGpuGL() override
    {
        glDeleteProgram(MainProgram);
        glDeleteProgram(EarlyProgram);
        glDeleteProgram(FinalProgram);
        glDeleteBuffers(1, &FrameUBO);
        glDeleteBuffers(1, &DrawUBO);
        glDeleteTextures(4, BufTex);
        glDeleteBuffers(1, &AtlasBuf);
        glDeleteBuffers(4, SSBO);
        glDeleteBuffers(1, &ReadPBO);
        glDeleteVertexArrays(1, &EmptyVAO);
        if (VertexVAO) glDeleteVertexArrays(1, &VertexVAO);
        FreeTargets();
    }

    // (Drawn at once, so always finished; SSR_WIDE_GL_LATE=1 says it is not, to test what
    // GPU3D_Wide.cpp does with a picture the graphics chip is late with.)
    bool TakesAtlas() const override
    {
        static const bool off = getenv("SSR_WIDEGPU_ATLAS") && !strcmp(getenv("SSR_WIDEGPU_ATLAS"), "0");
        return TexBuf && !off;
    }

    bool Done(int /*slot*/) override
    {
        static const bool late = getenv("SSR_WIDE_GL_LATE") != nullptr;
        return !late;
    }

    u32* Target(int slot, int w, int h) override
    {
        Slots[slot].resize((size_t)w * h);
        return Slots[slot].data();
    }

    bool Submit(WideGpuFrame& f, int slot) override
    {
        if (f.W != W || f.H != H) MakeTargets(f.W, f.H);
        // Rows from the bottom of the view are the first in memory (see wide_vsh.glsl).
        f.Constants.Scale[2] = -1.0f;
        // Depth from 0 to 1 where glClipControl is there (OpenGL 4.5), otherwise -1 to 1 (which
        // loses W-buffering's 1/W: its values are tiny).
        f.Constants.Scale[3] = ClipControl ? 0.0f : 1.0f;
        if (ClipControl) ClipControl(LowerLeft, ZeroToOne);

        glBindBuffer(GL_UNIFORM_BUFFER, FrameUBO);
        glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(f.Constants), &f.Constants);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, FrameUBO);
        glBindBufferBase(GL_UNIFORM_BUFFER, 1, DrawUBO);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, SSBO[0]);
        glBufferData(GL_SHADER_STORAGE_BUFFER, std::max<size_t>(16, f.Vertices.size() * sizeof(WideGpuVertex)), f.Vertices.data(), GL_STREAM_DRAW);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, SSBO[1]);
        glBufferData(GL_SHADER_STORAGE_BUFFER, std::max<size_t>(16, f.Polygons.size() * sizeof(WideGpuPolygon)), f.Polygons.data(), GL_STREAM_DRAW);
        if (!f.TexVersion || f.TexVersion != TexVersion)
        {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, SSBO[2]);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 512 * 1024, f.TexMem);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, SSBO[3]);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 128 * 1024, f.PalMem);
            TexVersion = f.TexVersion;
        }
        for (int i = 0; i < 4; i++) glBindBufferBase(GL_SHADER_STORAGE_BUFFER, i, SSBO[i]);
        if (f.AtlasOn)
        {
            const WideGpuAtlas& a = f.Atlas;
            glBindBuffer(GL_TEXTURE_BUFFER, AtlasBuf);
            if (!AtlasSynced)
            {
                glBufferSubData(GL_TEXTURE_BUFFER, 0, (GLsizeiptr)a.Used * 4, a.Texels.data());
                AtlasSynced = true;
            }
            else
                for (const auto& [first, n] : a.Uploads)
                    glBufferSubData(GL_TEXTURE_BUFFER, (GLintptr)first * 4, (GLsizeiptr)n * 4, a.Texels.data() + first);
        }
        if (TexBuf)
            for (int i = 0; i < 4; i++)
            {
                glActiveTexture(GL_TEXTURE0 + i);
                glBindTexture(GL_TEXTURE_BUFFER, BufTex[i]);
            }
        glActiveTexture(GL_TEXTURE0);

        glBindFramebuffer(GL_FRAMEBUFFER, MainFBO);
        const GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
        glDrawBuffers(2, bufs);
        glViewport(0, 0, W, H);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_CULL_FACE);
        glDisablei(GL_BLEND, 0);
        glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glColorMaski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        glStencilMask(0xFF);
        glClearBufferfv(GL_COLOR, 0, f.ClearColor);
        const GLuint attr[4] = { f.ClearDepth, f.ClearFog, 0, 0 };
        glClearBufferuiv(GL_COLOR, 1, attr);
        glClearBufferfi(GL_DEPTH_STENCIL, 0, f.ClearDepthValue, f.ClearStencil);

        glUseProgram(MainProgram);
        glBindVertexArray(EsPaths ? VertexVAO : EmptyVAO);
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_STENCIL_TEST);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE);
        glBlendEquationSeparate(GL_FUNC_ADD, GL_MAX);
        bool earlyBound = false;
        for (const WideGpuDraw& d : f.Draws)
        {
            if (d.Early != earlyBound)
            {
                glUseProgram(d.Early ? EarlyProgram : MainProgram);
                earlyBound = d.Early;
            }
            const u32 params[4] = { d.First, d.Pixels, (u32)d.DepthBias, f.WDepth ? 1u : 0u };
            if (EsPaths) glUniform4ui(DrawLoc[earlyBound ? 1 : 0], params[0], params[1], params[2], params[3]);
            else
            {
                glBindBuffer(GL_UNIFORM_BUFFER, DrawUBO);
                glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(params), params);
            }
            glDepthFunc(f.WDepth ? (d.DepthLequal ? GL_GEQUAL : GL_GREATER) : (d.DepthLequal ? GL_LEQUAL : GL_LESS));
            glDepthMask(d.DepthWrite ? GL_TRUE : GL_FALSE);
            const GLenum func = d.StencilTest == WideGpuStencil::Always ? GL_ALWAYS :
                d.StencilTest == WideGpuStencil::Equal ? GL_EQUAL : GL_NOTEQUAL;
            glStencilFunc(func, d.StencilRef, d.StencilMask);
            glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
            glStencilMask(0xFF);
            if (d.Blend) glEnablei(GL_BLEND, 0);
            else glDisablei(GL_BLEND, 0);
            glColorMaski(1, d.WriteDepthAttr, d.WriteFogAttr, GL_FALSE, GL_FALSE);
            glDrawArrays(GL_TRIANGLES, EsPaths ? (GLint)d.First : 0, d.Count);
        }

        // The final pass, and the picture read back.
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisablei(GL_BLEND, 0);
        if (ClipControl) ClipControl(LowerLeft, 0x935E); // GL_NEGATIVE_ONE_TO_ONE again
        glBindFramebuffer(GL_FRAMEBUFFER, FinalFBO);
        glDrawBuffers(1, bufs);
        glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(FinalProgram);
        glBindVertexArray(EmptyVAO);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, ColorTex);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, AttrTex);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, FinalFBO);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, ReadPBO);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        // (OpenGL ES reads back RGBA only: there the final pass has swapped red and blue.)
        glReadPixels(0, 0, W, H, EsPaths ? GL_RGBA : GL_BGRA, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glFlush();
        const GLenum err = glGetError();
        if (err != GL_NO_ERROR)
        {
            static int reported = 0;
            if (reported++ < 5) fprintf(stderr, "[widegpu] OpenGL error 0x%x\n", err);
        }
        return true;
    }

    void Fetch(int slot) override
    {
        u32* out = Slots[slot].data();
        glBindBuffer(GL_PIXEL_PACK_BUFFER, ReadPBO);
        const void* p = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)W * H * 4, GL_MAP_READ_BIT);
        if (p) memcpy(out, p, (size_t)W * H * 4);
        else memset(out, 0, (size_t)W * H * 4);
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }

private:
    void FreeTargets()
    {
        if (MainFBO) glDeleteFramebuffers(1, &MainFBO);
        if (FinalFBO) glDeleteFramebuffers(1, &FinalFBO);
        const GLuint tex[3] = { ColorTex, AttrTex, FinalTex };
        glDeleteTextures(3, tex);
        if (DepthRB) glDeleteRenderbuffers(1, &DepthRB);
        MainFBO = FinalFBO = ColorTex = AttrTex = FinalTex = DepthRB = 0;
    }

    static GLuint Texture(GLenum format, int w, int h)
    {
        GLuint t;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        // (glTexImage2D: glTexStorage2D is OpenGL 4.2, which the loader does not fetch for OpenGL ES.)
        if (format == GL_RG32UI) glTexImage2D(GL_TEXTURE_2D, 0, GL_RG32UI, w, h, 0, GL_RG_INTEGER, GL_UNSIGNED_INT, nullptr);
        else glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return t;
    }

    void MakeTargets(int w, int h)
    {
        FreeTargets();
        W = w;
        H = h;
        ColorTex = Texture(GL_RGBA8, w, h);
        AttrTex = Texture(GL_RG32UI, w, h);
        FinalTex = Texture(GL_RGBA8, w, h);
        glGenRenderbuffers(1, &DepthRB);
        glBindRenderbuffer(GL_RENDERBUFFER, DepthRB);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH32F_STENCIL8, w, h);
        glGenFramebuffers(1, &MainFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, MainFBO);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ColorTex, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, AttrTex, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, DepthRB);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fprintf(stderr, "[widegpu] main framebuffer incomplete\n");
        glGenFramebuffers(1, &FinalFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, FinalFBO);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, FinalTex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fprintf(stderr, "[widegpu] final framebuffer incomplete\n");
        glBindBuffer(GL_PIXEL_PACK_BUFFER, ReadPBO);
        glBufferData(GL_PIXEL_PACK_BUFFER, (size_t)w * h * 4, nullptr, GL_STREAM_READ);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }

    GLuint MainProgram = 0, EarlyProgram = 0, FinalProgram = 0;
    GLint DrawLoc[2] { -1, -1 };
    GLuint FrameUBO = 0, DrawUBO = 0, SSBO[4] {}, ReadPBO = 0, EmptyVAO = 0, VertexVAO = 0;
    GLuint BufTex[4] {};   // the texture memory as bytes and 16-bit texels, the palette memory, the atlas (WIDE_TEXBUF)
    GLuint AtlasBuf = 0;
    bool TexBuf = false, AtlasSynced = false;
    GLuint MainFBO = 0, FinalFBO = 0, ColorTex = 0, AttrTex = 0, FinalTex = 0, DepthRB = 0;
    int W = 0, H = 0;
    ClipControlFn ClipControl = nullptr;
    std::vector<u32> Slots[3];
    u64 TexVersion = 0;
};
}

namespace
{
#ifdef __ANDROID__
// A phone's processor has small cores beside its fast ones, and the system likes to put a thread
// that mostly waits on a small one at a low clock. This thread's work is short but the emulation
// waits for it (the picture's draw calls and its copy out of the graphics chip: now and then 6 to
// 11 ms instead of 2, a frame shown late). So it is kept off the smallest cores: those whose top
// clock is the lowest of all, when the cores differ. SSR_WIDEGPU_ANYCORE=1 leaves it alone.
void KeepOffSmallCores()
{
    if (getenv("SSR_WIDEGPU_ANYCORE")) return;
    long top[64] {}, lowest = 0, highest = 0;
    int n = 0;
    for (; n < 64; n++)
    {
        char path[96];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", n);
        FILE* f = fopen(path, "r");
        if (!f) break;
        if (fscanf(f, "%ld", &top[n]) != 1) top[n] = 0;
        fclose(f);
        if (!n || top[n] < lowest) lowest = top[n];
        if (top[n] > highest) highest = top[n];
    }
    if (n < 2 || lowest == highest || lowest <= 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    int kept = 0;
    for (int i = 0; i < n; i++)
        if (top[i] > lowest)
        {
            CPU_SET(i, &set);
            kept++;
        }
    if (kept && sched_setaffinity(0, sizeof(set), &set) == 0)
        fprintf(stderr, "[widegpu] its thread keeps to the %d faster cores of %d\n", kept, n);
}
#endif

// WideGpuGL on a thread of its own, its context current there for as long as it runs. Submit
// copies the frame (and the texture memory it is drawn from) and hands it over; the thread draws
// it and copies the picture into Target's memory; Fetch waits for that.
class WideGpuGLWorker : public WideGpuBackend
{
public:
    const char* Name() const override { return "OpenGL"; }

    bool Start(std::string& info)
    {
        Thread = std::thread([this] { Run(); });
        std::unique_lock<std::mutex> lock(Mutex);
        Changed.wait(lock, [this] { return Ready || Failed; });
        info = Info;
        return Ready;
    }

    ~WideGpuGLWorker() override
    {
        {
            std::lock_guard<std::mutex> lock(Mutex);
            Quit = true;
        }
        Changed.notify_all();
        if (Thread.joinable()) Thread.join();
    }

    u32* Target(int slot, int w, int h) override
    {
        // (No OpenGL here: the memory is the processor's. The slot asked for is never the one
        // the thread is writing, which Fetch has waited for before a new one is prepared.)
        return Inner ? Inner->Target(slot, w, h) : nullptr;
    }

    bool Submit(WideGpuFrame& f, int slot) override
    {
        Fetch(PendingSlot); // (one picture at a time)
        Frame.W = f.W;
        Frame.H = f.H;
        Frame.Constants = f.Constants;
        Frame.Vertices = f.Vertices;
        Frame.Polygons = f.Polygons;
        Frame.Draws = f.Draws;
        memcpy(Frame.ClearColor, f.ClearColor, sizeof(Frame.ClearColor));
        Frame.ClearDepth = f.ClearDepth;
        Frame.WDepth = f.WDepth;
        Frame.ClearDepthValue = f.ClearDepthValue;
        Frame.ClearFog = f.ClearFog;
        Frame.ClearStencil = f.ClearStencil;
        Frame.TexVersion = f.TexVersion;
        if (!f.TexVersion || f.TexVersion != CopiedTexVersion)
        {
            memcpy(Tex.data(), f.TexMem, Tex.size());
            memcpy(Pal.data(), f.PalMem, Pal.size());
            CopiedTexVersion = f.TexVersion;
        }
        Frame.TexMem = Tex.data();
        Frame.PalMem = Pal.data();
        Frame.AtlasOn = false; // (WideGpuGL takes no atlas unless asked for its test variant)
        {
            std::lock_guard<std::mutex> lock(Mutex);
            WorkSlot = slot;
            Work = true;
            Finished = false;
        }
        PendingSlot = slot;
        Changed.notify_all();
        // The direction of y the backend draws in, as WideGpuGL's Submit sets it.
        f.Constants.Scale[2] = -1.0f;
        return true;
    }

    void Fetch(int /*slot*/) override
    {
        std::unique_lock<std::mutex> lock(Mutex);
        Changed.wait(lock, [this] { return !Work || Finished || Failed; });
    }

    bool Done(int /*slot*/) override
    {
        std::lock_guard<std::mutex> lock(Mutex);
        return !Work || Finished;
    }

private:
    void Run()
    {
#ifdef __ANDROID__
        KeepOffSmallCores();
#endif
        std::string info;
        bool ok = GLThreadRenderer::CreateContext && GLThreadRenderer::CreateContext(info);
        if (ok)
        {
            Inner.reset(new WideGpuGL());
            ok = Inner->Init(info);
            if (!ok) Inner.reset();
        }
        else if (!GLThreadRenderer::CreateContext)
            info = "no OpenGL context in this build";
        {
            std::lock_guard<std::mutex> lock(Mutex);
            Info = info;
            Ready = ok;
            Failed = !ok;
        }
        Changed.notify_all();
        while (ok)
        {
            int slot;
            {
                std::unique_lock<std::mutex> lock(Mutex);
                Changed.wait(lock, [this] { return Quit || (Work && !Finished); });
                if (Quit) break;
                slot = WorkSlot;
            }
            Inner->Submit(Frame, slot);
            Inner->Fetch(slot);
            {
                std::lock_guard<std::mutex> lock(Mutex);
                Finished = true;
            }
            Changed.notify_all();
        }
        // (Its OpenGL objects belong to this thread's context, which is then let go of, so that
        // another thread can make a new one.)
        Inner.reset();
        if (WideGpuGLRelease) WideGpuGLRelease();
    }

    std::thread Thread;
    std::mutex Mutex;
    std::condition_variable Changed;
    bool Ready = false, Failed = false, Quit = false, Work = false, Finished = false;
    int WorkSlot = 0, PendingSlot = 0;
    std::string Info;
    std::unique_ptr<WideGpuGL> Inner;
    WideGpuFrame Frame;
    std::vector<u8> Tex = std::vector<u8>(512 * 1024), Pal = std::vector<u8>(128 * 1024);
    u64 CopiedTexVersion = 0;
};
}

std::unique_ptr<WideGpuBackend> WideGpuMakeGL(std::string& info)
{
    if (!GLThreadRenderer::CreateContext)
    {
        info = "no OpenGL context in this build";
        return nullptr;
    }
    if (WideGpuGLThreaded)
    {
        std::unique_ptr<WideGpuGLWorker> w(new WideGpuGLWorker());
        if (!w->Start(info)) return nullptr;
        return w;
    }
    // One context for every renderer (it stays current on this thread).
    static bool haveContext = false;
    if (!haveContext && !GLThreadRenderer::CreateContext(info)) return nullptr;
    haveContext = true;
    std::unique_ptr<WideGpuGL> r(new WideGpuGL());
    if (!r->Init(info)) return nullptr;
    return r;
}

#ifdef __ANDROID__
// The same for the software renderer's 3D thread (GPU3D_Soft.cpp). While fast forwarding it draws
// one picture in several frames, mostly waits, and was put on a small core: 12 ms a picture
// instead of 4, with the emulation waiting for it.
void SsrKeepThreadOffSmallCores() { KeepOffSmallCores(); }
#endif
}
#endif
