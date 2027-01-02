// ssrecomp frontend: boots the game on the melonDS core with an SDL2 window,
// or headless with scripted input, screenshots and state hashes for testing.
// Modified 2026 for the PS Vita single-screen port.
// Modified 2026-12-20 for DeleteSave/CheckSave/MainMenu widescreen layouts and rc_ds3d_in_frontbuf battle handoff.
// Modified 2027-01-02 to fix Pokemon Summary 30 Hz VitaGL oscillation / multi-crop flicker (Issue #17).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <fstream>
#include <memory>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <chrono>
#include <thread>
#if defined(__vita__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include "sampler.h"
#include "../gba/frontend/fast_forward_button.h"
#include "ssr_os.h"
#ifdef SSR_IOS
#include "ios_orient.h"
#endif
#include "achievements.h"
#include "exclusives.h"
#include "game_music.h"
#include "now_playing.h"
#include "save_backups.h"
#include "cloud_autosync.h"
#ifndef __vita__
#include "play_time.h"
#endif
#ifndef SSR_RA_VERSION
#define SSR_RA_VERSION "0.0.0" // (CMakeLists.txt sets it from CHANGELOG.md)
#endif
#include <vector>
#include <tuple>
#include <deque>

#ifdef __APPLE__
#include <SDL.h>
#else
#include <SDL2/SDL.h>
#endif
#if defined(__linux__) || defined(__SWITCH__) // (Android too)
#include <unistd.h>
#include <fcntl.h>
#endif
#ifndef SSR_NO_PNG
#include <png.h>
#endif
#ifdef __ANDROID__
#include <atomic>
#include <jni.h>
#endif

#include "NDS.h"
#include "NDSCart.h"
#include "Args.h"
#include "GPU.h"
#include "GPU2D_Soft.h"
#include "SPU.h"
#include "RTC.h"
#include "Savestate.h"
#include "host.h"
#include "layout.h"
#include "ui.h"
#ifdef SSR_GBA
#include "gba_glass_impl.h" // (the GBA games' pause menu, drawn by this one's Menu)
#endif
#include "companion_types.h"
#include "companion_rom.h"
#include "companion_guides.h"
#include "companion_panel.h"
#include "companion_battle.h"
#include "optional_features.h"
#include "nuzlocke_tracker.h"
#include "pokedaisy_actions.h"
#include <bitset>
#include "state_slots.h"
#include "rewind_history.h"
#include "screen_effect.h"
#include "state_preview.h"
#include "android_second_screen.h"
#include "merged.h"
#include "audiostretch.h"
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#include "vita_audio_queue.h"
#endif
#include "../gba/frontend/fast_forward_audio.h"
#include "ff_music.h"
#include "menu_drag.h"
#include "companion_tabs.h"
#include "gpucompose.h"
#include "emuthread.h"
#include "pc_launcher.h"

// WORLD ON GPU, the widescreen world drawn by the graphics chip (melonDS/src/GPU3D_WideGpu.h):
// deko3D on the Switch, OpenGL on a PC (EGL on Linux, WGL on Windows).
#if defined(SSR_DEKO3D) || (defined(SSR_GPU3D) && !defined(__SWITCH__))
#define SSR_WORLD_ON_GPU 1
#else
#define SSR_WORLD_ON_GPU 0
#endif
// 3D ON GPU, melonDS's OpenGL renderer for the whole 3D scene (GPU3D_GLThread.h): a PC test;
// not offered in the PC all-games program, which has WORLD ON GPU for the same purpose.
#if defined(SSR_GPU3D) && !defined(__SWITCH__) && !defined(SSR_PC_LAUNCHER)
#define SSR_MENU_GPU3D 1
#else
#define SSR_MENU_GPU3D 0
#endif
#ifdef SSR_GPU3D
#include "GPU3D_GLThread.h"
#include "glcontext.h"
#endif
#include "battlewide.h"
#include "platinum.h" // Pokemon Platinum: which of its screens is up
#include "belowscreen.h"
#include "recomp_rt.h"
#include "recomp_api.h"
#include "GPU3D_Wide.h"
#include "GPU3D_WideGpu.h"
#include "SsrThreads.h"
#include "SsrProf.h"
#include "switch_platform.h"
#include "vita_platform.h"
#ifdef __vita__
namespace melonDS {
struct SsrEmuSplitStats { uint64_t arm9Ns, dma9Ns, arm7Ns, gpu3dNs, sysNs, sysLcdNs, lcdHblNs, lcdVbNs, lcdV215Ns, lcdOtherNs, sysSpuNs, sysOtherNs, spuEndNs; uint32_t samples; };
extern SsrEmuSplitStats g_ssrEmuSplit;
namespace GPU2D { extern int rc_edge_unit; }
}
void rc_vita_verify_offsets(const melonDS::ARMv5* cpu);
#endif
#include "funcwatch.h"
#if __has_include("portable_images.h")
#include "portable_images.h"
#else
static unsigned PortableOverlayBase(int) { return 0; }
static unsigned PortableOverlaySize(int) { return 0; }
#endif
#include "bw1.h" // Pokemon Black and White's own layouts
#include "bw2map.h" // Black 2 and White 2: more of the map loaded beside the player
#if defined(__SWITCH__) && defined(SSR_DEKO3D)
#include "dekoprobe.h"
#endif

// Waits `seconds` and wakes on time. On Windows std::this_thread::sleep_for wakes on the system's
// timer tick, which can be up to 15.6 ms apart: a wait of 14 ms before a frame then came back
// over 10 ms late every dozen frames or so, and the frames after it were hurried to catch up
// (28, 7, 25, 7 ms instead of four frames of 16.7 on a 240 Hz screen; issue #17). A
// high-resolution waitable timer (Windows 10 1803 on) wakes within a fraction of a millisecond
// whatever that tick is. FULLDEX_COARSE_WAIT=1 keeps the old wait, for comparing.
static void SleepPrecise(double seconds)
{
    if (seconds <= 0) return;
#ifdef __vita__
    const SceUInt us = (SceUInt)(seconds * 1e6);
    if (us > 0) sceKernelDelayThread(us);
    return;
#endif
#ifdef _WIN32
    static const bool coarse = getenv("FULLDEX_COARSE_WAIT") != nullptr;
    thread_local HANDLE timer = coarse ? nullptr
        : CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (timer)
    {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(seconds * 1e7); // (in 100 ns steps, from now)
        if (due.QuadPart < 0 && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
        {
            WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
#endif
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
}

#ifdef __ANDROID__
// The app holds the player's own game, so it cannot update itself as the setup window does:
// at start it asks GitHub for the newest release, and if that is newer than this build
// (SSR_VERSION, from CHANGELOG.md) the game says so, to rebuild it on the PC.
namespace UpdateCheck {
static std::atomic<bool> g_done{false};
static std::string g_newer; // set before g_done

// The body of an HTTPS GET through Java (the NDK has no TLS of its own); empty on failure.
static std::string Get(JNIEnv* env, const char* address)
{
    std::string body;
    auto failed = [&]() {
        if (!env->ExceptionCheck()) return false;
        env->ExceptionClear();
        return true;
    };
    jclass urlClass = env->FindClass("java/net/URL");
    jclass connClass = env->FindClass("java/net/URLConnection");
    jclass streamClass = env->FindClass("java/io/InputStream");
    if (failed() || !urlClass || !connClass || !streamClass) return body;
    jobject url = env->NewObject(urlClass, env->GetMethodID(urlClass, "<init>", "(Ljava/lang/String;)V"), env->NewStringUTF(address));
    if (failed()) return body;
    jobject conn = env->CallObjectMethod(url, env->GetMethodID(urlClass, "openConnection", "()Ljava/net/URLConnection;"));
    if (failed() || !conn) return body;
    env->CallVoidMethod(conn, env->GetMethodID(connClass, "setConnectTimeout", "(I)V"), 10000);
    env->CallVoidMethod(conn, env->GetMethodID(connClass, "setReadTimeout", "(I)V"), 10000);
    env->CallVoidMethod(conn, env->GetMethodID(connClass, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V"),
        env->NewStringUTF("Accept"), env->NewStringUTF("application/vnd.github+json"));
    if (failed()) return body;
    jobject in = env->CallObjectMethod(conn, env->GetMethodID(connClass, "getInputStream", "()Ljava/io/InputStream;"));
    if (failed() || !in) return body;
    jmethodID read = env->GetMethodID(streamClass, "read", "([BII)I");
    jbyteArray buf = env->NewByteArray(4096);
    while (body.size() < (1 << 20))
    {
        jint n = env->CallIntMethod(in, read, buf, 0, 4096);
        if (failed()) { body.clear(); break; }
        if (n < 0) break;
        const size_t at = body.size();
        body.resize(at + n);
        env->GetByteArrayRegion(buf, 0, n, (jbyte*)&body[at]);
    }
    env->CallVoidMethod(in, env->GetMethodID(streamClass, "close", "()V"));
    failed();
    return body;
}

static std::vector<int> Key(const std::string& v)
{
    std::vector<int> key;
    std::stringstream ss(v);
    std::string part;
    while (std::getline(ss, part, '.'))
    {
        if (part.empty() || part.find_first_not_of("0123456789") != std::string::npos) return {};
        key.push_back(atoi(part.c_str()));
    }
    return key;
}

static void Start()
{
    const std::string current = SSR_VERSION;
    JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();
    JavaVM* vm = nullptr;
    if (current.empty() || !env || env->GetJavaVM(&vm) != JNI_OK) return;
    std::thread([vm, current]() {
        JNIEnv* env = nullptr;
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        const std::string body = Get(env, "https://api.github.com/repos/ClickingMaster/ssrecomp/releases/latest");
        vm->DetachCurrentThread();
        // "tag_name": "v1.2.3"
        std::string latest;
        size_t at = body.find("\"tag_name\"");
        if (at != std::string::npos && (at = body.find('"', body.find(':', at))) != std::string::npos)
        {
            const size_t end = body.find('"', at + 1);
            if (end != std::string::npos) latest = body.substr(at + 1, end - at - 1);
        }
        if (!latest.empty() && latest[0] == 'v') latest.erase(0, 1);
        const std::vector<int> a = Key(latest), b = Key(current);
        if (latest.empty() || a.empty())
            fprintf(stderr, "update check: no answer from GitHub\n");
        else
        {
            fprintf(stderr, "update check: this is %s, the newest release is %s\n", current.c_str(), latest.c_str());
            if (!b.empty() && a > b) g_newer = latest;
        }
        g_done = true;
    }).detach();
}
}
#endif

// With --log-sections and a shot directory, a screenshot is taken around every change of merged scene.
static std::set<uint32_t> g_sceneShots;

// The Pokedex's closed cover in HeartGold and SoulSilver (both screens), kept while it is shown:
// the wide view slides it further than the screens do, so it needs the parts the game has
// already scrolled off them (pickScene). Drawn as screens 2 and 3.
static uint32_t g_dexCover[2][256 * 192];
static bool g_dexCoverKept = false;
// Its list page as last shown (both screens), with its paper and ruling: what the cover uncovers
// as it slides away is laid out as the list page, and the screens only show the part of it that
// has come onto them. Drawn as screens 4 and 5.
static uint32_t g_dexPages[2][256 * 192];
static bool g_dexPagesKept = false;
static bool g_ptDexBtns = false; // Platinum list showing SEARCH / SWITCH / CHECK (controller taps)
static uint32_t g_dexPaper = 0xFBFBFB;
static std::vector<uint32_t> g_dexRuling;
// What of it the view shows (pickScene), for the touch screen's swipes: 1 the cover, closed and
// still, 2 the list page, 0 neither.
static int g_dexShown = 0;

// Black 2 and White 2's Pokedex list in a wide view: beside the column of both screens, their
// background continued to the view's edges. The rows that are plain across (the title bar, the
// band with the picture, the button bar) are their edge column stretched; the grid (cells of 8
// pixels, the same on both screens) is copies of an empty stretch of it, 32 pixels from the top
// screen's left edge, which the list never reaches.
static void Bw2DexSides(Scene& sc, float viewWidth)
{
    if (sc.items.size() < 2) return;
    const Element& top = sc.items[0];
    const float k = top.scale, x0 = top.dx, x1 = x0 + 256 * k, L = 128 - viewWidth / 2, R = 128 + viewWidth / 2;
    const float topY = top.dy, botY = sc.items[1].dy;
    const bool crisp = top.crisp;
    struct Band
    {
        int screen, y, h, gridY; // gridY < 0: plain rows
    };
    static const Band bands[] = {
        { 0, 0, 49, -1 }, { 0, 49, 127, 49 }, { 0, 176, 16, 176 },
        { 1, 0, 16, 176 }, { 1, 16, 80, -1 }, { 1, 96, 72, 56 }, { 1, 168, 24, -1 },
    };
    auto put = [&](Element e, float x, float y, float stretch) {
        e.dx = x;
        e.dy = y;
        e.scale = k;
        e.stretchX = stretch;
        e.crisp = crisp;
        sc.items.push_back(e);
    };
    for (const Band& b : bands)
    {
        const float y = (b.screen ? botY : topY) + b.y * k;
        if (b.gridY < 0)
        {
            put(Crop(b.screen, 0, b.y, 1, b.h), L - 1, y, (x0 - L + 1) / k);
            put(Crop(b.screen, 255, b.y, 1, b.h), x1, y, (R + 1 - x1) / k);
            continue;
        }
        const float tw = 32 * k;
        for (float x = x0 - tw; x > L - tw; x -= tw) put(Crop(0, 0, b.gridY, 32, b.h), x, y, 1);
        for (float x = x1; x < R; x += tw) put(Crop(0, 0, b.gridY, 32, b.h), x, y, 1);
    }
}

// Their Pokedex cover: only the Poke Ball on the touch screen. In a wide view it is
// scaled so the red that met the DS's left and right edges meets the view's edges
// (a little of the top and bottom is cropped). Gaps stay the grey around it, not
// the white flash that ends the opening.
static void Bw2DexCover(Scene& sc, float viewWidth, const ScreenImage* screens)
{
    sc.name = "pokedex-open";
    const float L = 128 - viewWidth / 2;
    const float k = viewWidth > 256 ? viewWidth / 256.0f : 1.0f;
    Element ball = FullScreen(1);
    ball.dx = L;
    ball.dy = 96 - 192 * k / 2;
    ball.scale = k;
    sc.items = { ball };
    if (viewWidth <= 256 || !screens || !screens[1].pixels) return;
    const uint32_t c = screens[1].pixels[1 * 256 + 1] & 0xFFFFFF;
    const int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    static uint32_t side = 0x495151;
    if (r <= 90 && g <= 100 && b <= 100) side = c;
    sc.items.insert(sc.items.begin(), FillRect(L - 1, -1, (int)std::ceil(viewWidth) + 3, 194, side));
}

// Defined in the 2D renderer: layers not to draw, per engine (see GPU2D_Soft.cpp).
extern unsigned rc_hide_layers[2];
extern bool rc_frame_hidden, rc_wide_render_skip, rc_3d_render_skip, rc_skip_sub2d, rc_wide_replaces_ds3d, rc_top_hidden_skip_3d; // melonDS/src/GPU.cpp

using namespace melonDS;

namespace Host
{
bool StopRequested = false;
int LogLevel = 2;

static std::vector<uint8_t> SaveData;
static bool SaveIsDirty = false;

#ifdef __vita__
void SaveDirty(const uint8_t* data, uint32_t len, uint32_t offset, uint32_t count)
{
    static const uint8_t* lastImage = nullptr;
    if (data != lastImage || SaveData.size() != len || offset >= len || count > len - offset)
        SaveData.assign(data, data + len);
    else if (count)
        memcpy(SaveData.data() + offset, data + offset, count);
    else
        return;
    lastImage = data;
    SaveIsDirty = true;
}
#else
void SaveDirty(const uint8_t* data, uint32_t len)
{
    SaveData.assign(data, data + len);
    SaveIsDirty = true;
}
#endif
}

enum
{
    KEY_A, KEY_B, KEY_SELECT, KEY_START, KEY_RIGHT, KEY_LEFT, KEY_UP, KEY_DOWN, KEY_R, KEY_L, KEY_X, KEY_Y,
};

struct ScriptEvent
{
    uint32_t start, end;
    uint32_t keys = 0;
    bool touch = false;
    int tx = 0, ty = 0;
    // Virtual controller input, for testing the controller paths without hardware.
    uint32_t padButtons = 0;
    float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
};

// Controller state in SDL's button order, filled from a real pad or from a test script.
enum
{
    PAD_A, PAD_B, PAD_X, PAD_Y, PAD_BACK, PAD_GUIDE, PAD_START, PAD_LS, PAD_RS, PAD_LB, PAD_RB,
    PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_COUNT
};

struct PadState
{
    bool btn[PAD_COUNT] = {};
    float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
};

#include "touchpad.h"
#include "ui_lang_sdl.h"
#include "controls.h"
#ifdef __vita__
#include "vita_dex_prompts.h"
#endif
#include "cheats.h"

static int PadButtonFromName(const std::string& n)
{
    static const char* names[PAD_COUNT] = { "a", "b", "x", "y", "back", "guide", "start", "ls", "rs", "lb", "rb",
        "up", "down", "left", "right" };
    for (int i = 0; i < PAD_COUNT; i++)
        if (n == names[i]) return i;
    return -1;
}

static int KeyFromName(const std::string& n)
{
    static const char* names[] = { "A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L", "X", "Y" };
    for (int i = 0; i < 12; i++)
        if (n == names[i]) return i;
    return -1;
}

// Script lines: "<first frame> <last frame> KEY [KEY...]" or "<first> <last> touch <x> <y>"
static std::vector<int> g_touchOnlyFuncs; // functions of screens played only by touch (see their lookup)

static std::vector<ScriptEvent> LoadScript(const std::string& path)
{
    std::vector<ScriptEvent> out;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line))
    {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        ScriptEvent ev;
        std::string tok;
        if (!(ss >> ev.start >> ev.end)) continue;
        while (ss >> tok)
        {
            if (tok == "touch")
            {
                ev.touch = true;
                ss >> ev.tx >> ev.ty;
            }
            else if (tok.rfind("pad:", 0) == 0)
            {
                // pad:a, pad:guide, ... for buttons; pad:rt, pad:lt, pad:rx+, pad:ry-, pad:lx+ ... for axes
                std::string n = tok.substr(4);
                int b = PadButtonFromName(n);
                if (b >= 0) ev.padButtons |= 1u << b;
                else if (n == "rt") ev.rt = 1;
                else if (n == "lt") ev.lt = 1;
                else if (n.size() == 3 && (n[2] == '+' || n[2] == '-'))
                {
                    float v = n[2] == '+' ? 1.0f : -1.0f;
                    if (n.compare(0, 2, "lx") == 0) ev.lx = v;
                    else if (n.compare(0, 2, "ly") == 0) ev.ly = v;
                    else if (n.compare(0, 2, "rx") == 0) ev.rx = v;
                    else if (n.compare(0, 2, "ry") == 0) ev.ry = v;
                    else fprintf(stderr, "script: unknown pad input '%s'\n", tok.c_str());
                }
                else fprintf(stderr, "script: unknown pad input '%s'\n", tok.c_str());
            }
            else
            {
                int k = KeyFromName(tok);
                if (k < 0) fprintf(stderr, "script: unknown key '%s'\n", tok.c_str());
                else ev.keys |= 1u << k;
            }
        }
        out.push_back(ev);
    }
    return out;
}

static uint32_t TopChanges = 0;
static int AudioPeak = 0;
static double AudioSumSq = 0;
static uint64_t AudioSamples = 0;

static uint64_t Fnv1a(const void* data, size_t len, uint64_t h = 0xcbf29ce484222325ull)
{
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++)
    {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static bool WritePNG(const std::string& path, const uint32_t* pixels, int w, int h)
{
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    for (int i = 0; i < w * h; i++)
    {
        rgb[i * 3 + 0] = (pixels[i] >> 16) & 0xFF;
        rgb[i * 3 + 1] = (pixels[i] >> 8) & 0xFF;
        rgb[i * 3 + 2] = pixels[i] & 0xFF;
    }
#ifdef SSR_NO_PNG
    // No libpng in this build (the Switch): a 24-bit BMP of the same name instead.
    std::string bmp = path;
    if (bmp.size() > 4 && bmp.compare(bmp.size() - 4, 4, ".png") == 0) bmp.replace(bmp.size() - 4, 4, ".bmp");
    FILE* f = fopen(bmp.c_str(), "wb");
    if (!f) return false;
    const int stride = (w * 3 + 3) & ~3;
    const uint32_t dataSize = (uint32_t)stride * h, fileSize = 54 + dataSize;
    uint8_t hdr[54] = { 'B', 'M' };
    auto put32 = [&](int at, uint32_t v) { for (int i = 0; i < 4; i++) hdr[at + i] = (uint8_t)(v >> (8 * i)); };
    put32(2, fileSize);
    put32(10, 54);
    put32(14, 40);
    put32(18, (uint32_t)w);
    put32(22, (uint32_t)h);
    hdr[26] = 1;
    hdr[28] = 24;
    put32(34, dataSize);
    // (In one write: the SD card is slow with many small ones.)
    std::vector<uint8_t> file(54 + (size_t)dataSize, 0);
    memcpy(file.data(), hdr, 54);
    for (int y = h - 1; y >= 0; y--) // bottom row first, blue green red
    {
        const uint8_t* src = &rgb[(size_t)y * w * 3];
        uint8_t* row = &file[54 + (size_t)(h - 1 - y) * stride];
        for (int x = 0; x < w; x++)
        {
            row[x * 3 + 0] = src[x * 3 + 2];
            row[x * 3 + 1] = src[x * 3 + 1];
            row[x * 3 + 2] = src[x * 3 + 0];
        }
    }
    const bool ok = fwrite(file.data(), 1, file.size(), f) == file.size();
    fclose(f);
    return ok;
#else
    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    img.width = w;
    img.height = h;
    img.format = PNG_FORMAT_RGB;
    return png_image_write_to_file(&img, path.c_str(), 0, rgb.data(), 0, nullptr) != 0;
#endif
}

static std::vector<uint8_t> ReadFile(const std::string& path)
{
    std::vector<uint8_t> data;
#ifdef __ANDROID__
    // Relative paths are files packed in the APK (the ROM); SDL reads both kinds.
    if (SDL_RWops* rw = SDL_RWFromFile(path.c_str(), "rb"))
    {
        Sint64 len = SDL_RWsize(rw);
        if (len > 0)
        {
            data.resize((size_t)len);
            if (SDL_RWread(rw, data.data(), 1, (size_t)len) != (size_t)len) data.clear();
        }
        SDL_RWclose(rw);
    }
    return data;
#endif
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return data;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return data; }
    const long len = ftell(f);
    if (len < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return data; }
    data.resize((size_t)len);
    if (fread(data.data(), 1, len, f) != (size_t)len) data.clear();
    fclose(f);
    return data;
}

#ifdef __vita__
struct VitaEarlySplash
{
    SDL_Window* win = nullptr;
    SDL_Renderer* ren = nullptr;
    SDL_Texture* bgTex = nullptr;
    SDL_Texture* statusTex = nullptr;
    Canvas cv;
    uint32_t romIcon[32 * 32] = {};
    bool hasRomIcon = false;
    std::string lastLabel;
    int lastPct = -1;
    int animTick = 0;

    static void DrawPixelTextShadow(Canvas& c, int x, int y, const std::string& text, int scale, uint32_t fg, uint32_t shadow, int off = 2)
    {
        c.TextRaw(x + off, y + off, text, scale, shadow);
        c.TextRaw(x, y, text, scale, fg);
    }

    static void DrawGen4Box(Canvas& c, int x, int y, int w, int h,
                            uint32_t outline, uint32_t frameMid, uint32_t frameHi, uint32_t frameLo,
                            uint32_t innerLine, uint32_t fill, uint32_t rivet)
    {
        // Chamfered Gen 4 DS window frame (4px stepped corners, chunky pixel bevel)
        c.Fill(x + 4, y, w - 8, h, outline);
        c.Fill(x, y + 4, w, h - 8, outline);
        c.Fill(x + 4, y + 4, w - 8, h - 8, frameMid);
        // Bevel highlights (top & left) and shade (bottom & right)
        c.Fill(x + 6, y + 4, w - 12, 3, frameHi);
        c.Fill(x + 4, y + 6, 3, h - 12, frameHi);
        c.Fill(x + 6, y + h - 7, w - 12, 3, frameLo);
        c.Fill(x + w - 7, y + 6, 3, h - 12, frameLo);
        // Inner dark border & parchment fill
        c.Fill(x + 12, y + 12, w - 24, h - 24, innerLine);
        c.Fill(x + 14, y + 14, w - 28, h - 28, fill);
        // Classic Gen 4 pixel corner rivets on the colored bezel
        const int rx[2] = { x + 6, x + w - 10 };
        const int ry[2] = { y + 6, y + h - 10 };
        for (int iy = 0; iy < 2; iy++)
            for (int ix = 0; ix < 2; ix++)
                c.Fill(rx[ix], ry[iy], 4, 4, rivet);
    }

    static void DrawPixelPokeball(Canvas& c, int ox, int oy, int scale)
    {
        // Classic 16x16 DS-style pixel Pokeball (shown at 8% before ROM banner icon loads)
        static const char* kBall[16] = {
            ".....OOOOOO.....",
            "...OORRRRRROO...",
            "..ORRRHHHHRRRO..",
            ".ORRRHHHRRRRRRO.",
            ".ORRHHRRRRRRRRO.",
            "ORRRRRRRRRRRRRRO",
            "ORRRRRROOORRRRRO",
            "OOOOOOOWWWOOOOOO",
            "OOOOOOWWWWOOOOOO",
            "OWWWWWWOOWWWWWWO",
            "OWWWWWWWWWWWWWWO",
            ".OWWWWWWWWWWWWO.",
            ".OWWWSSSSSSWWWO.",
            "..OWSSSSSSSSWO..",
            "...OOWWWWWWO....",
            ".....OOOOOO....."
        };
        for (int py = 0; py < 16; py++)
        {
            for (int px = 0; px < 16; px++)
            {
                const char ch = kBall[py][px];
                if (ch == '.') continue;
                uint32_t col = 0;
                if (ch == 'O') col = 0xFF283038u;
                else if (ch == 'R') col = 0xFFE03030u;
                else if (ch == 'H') col = 0xFFF88878u;
                else if (ch == 'W') col = 0xFFF8F8F8u;
                else if (ch == 'S') col = 0xFFD0D8E0u;
                c.Fill(ox + px * scale, oy + py * scale, scale, scale, col);
            }
        }
    }

    void LoadRomIcon(const uint8_t* romPrefix, size_t romSize)
    {
        if (!romPrefix || romSize < 0x200) return;
        const u32 bannerOff = (u32)romPrefix[0x68] | ((u32)romPrefix[0x69] << 8) |
                              ((u32)romPrefix[0x6A] << 16) | ((u32)romPrefix[0x6B] << 24);
        if (bannerOff < 0x200 || (size_t)bannerOff + 0x240 > romSize) return;
        uint8_t raw[0x220];
        const size_t prefixLen = std::min(romSize, VitaPlatform::kRomPrefixBytes);
        if ((size_t)bannerOff + 0x240 <= prefixLen)
            memcpy(raw, romPrefix + bannerOff + 0x20, sizeof(raw));
        else
            VitaPlatform::ReadRomBytes(bannerOff + 0x20, sizeof(raw), raw);

        uint32_t pal[16];
        pal[0] = 0;
        for (int i = 1; i < 16; i++)
        {
            const u16 c15 = (u16)raw[0x200 + i * 2] | ((u16)raw[0x200 + i * 2 + 1] << 8);
            const u32 r = (c15 & 0x1Fu) << 3;
            const u32 g = ((c15 >> 5) & 0x1Fu) << 3;
            const u32 b = ((c15 >> 10) & 0x1Fu) << 3;
            pal[i] = 0xFF000000u | ((r | (r >> 5)) << 16) | ((g | (g >> 5)) << 8) | (b | (b >> 5));
        }
        // Decode 32x32 4bpp tiled NDS banner icon (4x4 grid of 8x8 tiles)
        const uint8_t* p = raw;
        for (int ty = 0; ty < 4; ty++)
        {
            for (int tx = 0; tx < 4; tx++)
            {
                for (int y = 0; y < 8; y++)
                {
                    for (int x = 0; x < 8; x += 2)
                    {
                        const uint8_t b = *p++;
                        romIcon[(ty * 8 + y) * 32 + (tx * 8 + x)]     = pal[b & 0x0Fu];
                        romIcon[(ty * 8 + y) * 32 + (tx * 8 + x + 1)] = pal[b >> 4];
                    }
                }
            }
        }
        hasRomIcon = true;
        BuildBackdrop();
    }

    void BuildBackdrop()
    {
        if (!ren) return;
        const int W = VitaPlatform::kScreenWidth;
        const int H = VitaPlatform::kScreenHeight;
        Canvas bg;
        bg.Resize(W, H);
#ifdef VITA_GAME_PT
        const uint32_t kBg       = 0xFF100E16u;
        const uint32_t kGridDot  = 0xFF1E1A28u;
        const uint32_t kBand     = 0xFF6A1424u;
        const uint32_t kBandLine = 0xFF10080Cu;
        const uint32_t kTrim     = 0xFFDCE4F0u;
        const uint32_t kTrimLo   = 0xFF6A7284u;
        const uint32_t kFrameMid = 0xFF96A0B4u;
        const uint32_t kFrameHi  = 0xFFE8EEF8u;
        const uint32_t kFrameLo  = 0xFF4E5668u;
        const uint32_t kRivet    = 0xFFFF6878u;
        const uint32_t kVerCol   = 0xFFE4ECF8u;
        const uint32_t kVerShad  = 0xFF5A1020u;
        const uint32_t kSubCol   = 0xFFD0A8B4u;
        const std::string verWord = " PLATINUM";
        const std::string sub     = "SINNOH REGION  -  PS VITA 16:9";
#elif defined(VITA_GAME_SS)
        const uint32_t kBg       = 0xFF0C1526u;
        const uint32_t kGridDot  = 0xFF14223Cu;
        const uint32_t kBand     = 0xFF1A345Eu;
        const uint32_t kBandLine = 0xFF081020u;
        const uint32_t kTrim     = 0xFFC4D8F0u;
        const uint32_t kTrimLo   = 0xFF5674A0u;
        const uint32_t kFrameMid = 0xFF6082B4u;
        const uint32_t kFrameHi  = 0xFFB4D0F4u;
        const uint32_t kFrameLo  = 0xFF344C74u;
        const uint32_t kRivet    = 0xFFE4F0FFu;
        const uint32_t kVerCol   = 0xFFD0E4FFu;
        const uint32_t kVerShad  = 0xFF162848u;
        const uint32_t kSubCol   = 0xFF9AB4D6u;
        const std::string verWord = " SOULSILVER";
        const std::string sub     = "JOHTO REGION  -  PS VITA 16:9";
#elif defined(VITA_GAME_SGP)
        const uint32_t kBg       = 0xFF1A0D12u;
        const uint32_t kGridDot  = 0xFF2B161Eu;
        const uint32_t kBand     = 0xFF7A1A28u;
        const uint32_t kBandLine = 0xFF16080Au;
        const uint32_t kTrim     = 0xFFFFC840u;
        const uint32_t kTrimLo   = 0xFFA46A14u;
        const uint32_t kFrameMid = 0xFFDE9E28u;
        const uint32_t kFrameHi  = 0xFFFFE688u;
        const uint32_t kFrameLo  = 0xFF905810u;
        const uint32_t kRivet    = 0xFFFFF4C0u;
        const uint32_t kVerCol   = 0xFFFFD448u;
        const uint32_t kVerShad  = 0xFF521810u;
        const uint32_t kSubCol   = 0xFFE2C48Eu;
        const std::string verWord = " SACRED GOLD+";
        const std::string sub     = "JOHTO / KANTO  -  PS VITA 16:9";
#else
        const uint32_t kBg       = 0xFF1C0E10u;
        const uint32_t kGridDot  = 0xFF2A1618u;
        const uint32_t kBand     = 0xFF6E1A1Cu;
        const uint32_t kBandLine = 0xFF140808u;
        const uint32_t kTrim     = 0xFFF0B834u;
        const uint32_t kTrimLo   = 0xFF986212u;
        const uint32_t kFrameMid = 0xFFD49422u;
        const uint32_t kFrameHi  = 0xFFF8DC70u;
        const uint32_t kFrameLo  = 0xFF8C5610u;
        const uint32_t kRivet    = 0xFFFFF0B0u;
        const uint32_t kVerCol   = 0xFFF8C83Cu;
        const uint32_t kVerShad  = 0xFF4A180Cu;
        const uint32_t kSubCol   = 0xFFD8BA82u;
        const std::string verWord = " HEARTGOLD";
        const std::string sub     = "JOHTO REGION  -  PS VITA 16:9";
#endif
        std::fill(bg.px.begin(), bg.px.end(), kBg);

        // Subtle authentic DS Pokegear 16x16 pixel dot pattern
        for (int py = 36; py < H - 36; py += 16)
        {
            const int xOff = ((py / 16) & 1) ? 8 : 0;
            for (int px = xOff; px < W; px += 16)
                bg.Fill(px, py, 2, 2, kGridDot);
        }

        // Top & bottom Johto lacquer pixel borders (zero gradients)
        bg.Fill(0, 0, W, 24, kBand);
        bg.Fill(0, 24, W, 2, kBandLine);
        bg.Fill(0, 26, W, 4, kTrim);
        bg.Fill(0, 30, W, 2, kTrimLo);

        bg.Fill(0, H - 32, W, 2, kTrimLo);
        bg.Fill(0, H - 30, W, 4, kTrim);
        bg.Fill(0, H - 26, W, 2, kBandLine);
        bg.Fill(0, H - 24, W, 24, kBand);

        // Center DS cartridge icon plaque (128x128) holding player's own 32x32 ROM icon at 3x!
        const int px0 = (W - 128) / 2, py0 = 60;
        DrawGen4Box(bg, px0, py0, 128, 128, 0xFF283038u, kFrameMid, kFrameHi, kFrameLo, 0xFF404850u, 0xFFF8F8F0u, kRivet);
        if (hasRomIcon)
        {
            const int ix = px0 + 16, iy = py0 + 16;
            for (int y = 0; y < 32; y++)
            {
                for (int x = 0; x < 32; x++)
                {
                    const uint32_t col = romIcon[y * 32 + x];
                    if (col) bg.Fill(ix + x * 3, iy + y * 3, 3, 3, col);
                }
            }
        }
        else
        {
            DrawPixelPokeball(bg, px0 + 16, py0 + 16, 6);
        }

        // Crisp Gen 4 pixel title with authentic pixel drop-shadow
        const std::string pre = "POKEMON";
        const int tScale = 5;
        const int wPre = Canvas::TextWidthRaw(pre, tScale);
        const int wVer = Canvas::TextWidthRaw(verWord, tScale);
        const int tx = (W - (wPre + wVer)) / 2;
        DrawPixelTextShadow(bg, tx, 214, pre, tScale, 0xFFF8F8F0u, kVerShad, 3);
        DrawPixelTextShadow(bg, tx + wPre, 214, verWord, tScale, kVerCol, kVerShad, 3);

        const int subW = Canvas::TextWidthRaw(sub, 2);
        DrawPixelTextShadow(bg, (W - subW) / 2, 266, sub, 2, kSubCol, kBandLine, 2);

        // Authentic Gen 4 HGSS bottom dialogue box shell (interior updated via statusTex)
        DrawGen4Box(bg, 128, 326, 704, 152, 0xFF283038u, kFrameMid, kFrameHi, kFrameLo, 0xFF404850u, 0xFFF8F8F0u, kRivet);

        // Footer tags inside the bottom Johto border band
        bg.TextRaw(20, H - 19, VitaPlatform::kTitleId, 2, kTrim);
        const std::string rightTag = "WIDESCREEN 60FPS";
        const int rw = Canvas::TextWidthRaw(rightTag, 2);
        bg.TextRaw(W - 20 - rw, H - 19, rightTag, 2, kTrim);

        if (!bgTex)
            bgTex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, W, H);
        if (bgTex)
        {
            SDL_SetTextureBlendMode(bgTex, SDL_BLENDMODE_NONE);
            SDL_SetTextureScaleMode(bgTex, SDL_ScaleModeNearest);
            SDL_UpdateTexture(bgTex, nullptr, bg.px.data(), W * 4);
        }
    }

    void Init()
    {
        SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        const bool allowGL = !(getenv("SSR_VITA_GL") && getenv("SSR_VITA_GL")[0] == '0');
        size_t shaccSz = 0;
        const bool hasShacc = allowGL &&
            ((VitaPlatform::FileSize("ur0:data/libshacccg.suprx", shaccSz) && shaccSz > 0) ||
             (VitaPlatform::FileSize("vs0:data/external/libshacccg.suprx", shaccSz) && shaccSz > 0));
        if (!getenv("SDL_RENDER_DRIVER"))
            SDL_SetHint(SDL_HINT_RENDER_DRIVER, hasShacc ? "opengles2" : "VITA gxm");
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) return;
        VitaPlatform::InitInput();
        int gles2Idx = -1;
        if (hasShacc)
        {
            const int nDrivers = SDL_GetNumRenderDrivers();
            for (int di = 0; di < nDrivers; di++)
            {
                SDL_RendererInfo dri {};
                if (SDL_GetRenderDriverInfo(di, &dri) == 0 && dri.name && strcmp(dri.name, "opengles2") == 0)
                {
                    gles2Idx = di;
                    break;
                }
            }
            if (gles2Idx >= 0)
            {
                // Set ES 2.0 profile BEFORE SDL_CreateWindow so GLES2_CreateRenderer skips SDL_RecreateWindow!
                SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
                SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
                SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
            }
        }
        const bool tryGL2 = hasShacc && (gles2Idx >= 0);
        const Uint32 winFlags = SDL_WINDOW_SHOWN | (tryGL2 ? SDL_WINDOW_OPENGL : 0);
        win = SDL_CreateWindow(VitaPlatform::kAppTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
            VitaPlatform::kScreenWidth, VitaPlatform::kScreenHeight, winFlags);
        if (!win && tryGL2)
        {
            fprintf(stderr, "[vita] SDL_CreateWindow(OPENGL) failed: %s\n", SDL_GetError());
            SDL_SetHint(SDL_HINT_RENDER_DRIVER, "VITA gxm");
            win = SDL_CreateWindow(VitaPlatform::kAppTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                VitaPlatform::kScreenWidth, VitaPlatform::kScreenHeight, SDL_WINDOW_SHOWN);
        }
        if (!win) return;
        if (tryGL2)
        {
            ren = SDL_CreateRenderer(win, gles2Idx, SDL_RENDERER_ACCELERATED);
            if (!ren)
                fprintf(stderr, "[vita] SDL_CreateRenderer(opengles2 idx=%d) failed: %s\n", gles2Idx, SDL_GetError());
        }
        if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
        if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
        if (!ren) return;
        SDL_RendererInfo ri {};
        if (SDL_GetRendererInfo(ren, &ri) == 0 && ri.name && strcmp(ri.name, "opengles2") == 0)
        {
            SDL_GL_SetSwapInterval(0);
            melonDS::VitaGLWide::SetEnabled(true);
            melonDS::VitaGLWide::PrewarmGL();
            fprintf(stderr, "[vita] renderer=%s (vitaGL hardware 3D %s, swapInterval=0)\n", ri.name,
                melonDS::VitaGLWide::IsEnabled() ? "enabled" : "unavailable");
        }
        else
        {
            melonDS::VitaGLWide::SetEnabled(false);
            fprintf(stderr, "[vita] renderer=%s (software Wide fallback, hasShacc=%d)\n",
                    ri.name ? ri.name : "unknown", hasShacc ? 1 : 0);
        }
        BuildBackdrop();
        cv.Resize(664, 112);
        statusTex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, cv.w, cv.h);
        if (statusTex)
        {
            SDL_SetTextureBlendMode(statusTex, SDL_BLENDMODE_NONE);
            SDL_SetTextureScaleMode(statusTex, SDL_ScaleModeNearest);
        }
    }

    void Draw(const char* label, int pct)
    {
        if (!ren) return;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        if (pct < lastPct) pct = lastPct;
        if (lastPct == pct && lastLabel == label) return;

        lastLabel = label;
        lastPct = pct;
        animTick++;

        if (statusTex)
        {
            constexpr uint32_t kPaper   = 0xFFF8F8F0u;
            constexpr uint32_t kInk     = 0xFF303840u;
            constexpr uint32_t kInkShad = 0xFFD0D0C4u;
            constexpr uint32_t kBarShell = 0xFF303840u;
            constexpr uint32_t kBarTrack = 0xFF505860u;
            constexpr uint32_t kHpHi    = 0xFF78E878u;
            constexpr uint32_t kHpMid   = 0xFF48C858u;
            constexpr uint32_t kHpLo    = 0xFF289038u;
#ifdef VITA_GAME_PT
            constexpr uint32_t kTriCol  = 0xFFE03048u;
            constexpr uint32_t kTagCol  = 0xFFE4ECF8u;
#elif defined(VITA_GAME_SS)
            constexpr uint32_t kTriCol  = 0xFF4878C8u;
            constexpr uint32_t kTagCol  = 0xFF98C8FFu;
#else
            constexpr uint32_t kTriCol  = 0xFFD83830u;
            constexpr uint32_t kTagCol  = 0xFFF8C038u;
#endif
            std::fill(cv.px.begin(), cv.px.end(), kPaper);

            // Gen 4 dialogue text with classic pixel drop shadow
            DrawPixelTextShadow(cv, 14, 16, label, 3, kInk, kInkShad, 2);

            // Right-aligned percentage + classic bouncing Gen 4 advance triangle
            char pctBuf[16];
            snprintf(pctBuf, sizeof(pctBuf), "%d%%", pct);
            const int pw = Canvas::TextWidthRaw(pctBuf, 3);
            DrawPixelTextShadow(cv, cv.w - 38 - pw, 16, pctBuf, 3, kInk, kInkShad, 2);
            const int ty = 22 + ((animTick & 2) ? 3 : 0);
            cv.Fill(cv.w - 26, ty,     14, 3, kTriCol);
            cv.Fill(cv.w - 23, ty + 3,  8, 3, kTriCol);
            cv.Fill(cv.w - 20, ty + 6,  2, 3, kTriCol);

            // Authentic Pokemon Gen 4 HP-bar style pixel gauge
            const int gx = 14, gy = 62, gw = cv.w - 28, gh = 30;
            cv.Fill(gx + 3, gy, gw - 6, gh, kBarShell);
            cv.Fill(gx, gy + 3, gw, gh - 6, kBarShell);
            cv.TextRaw(gx + 10, gy + 8, "LOAD", 2, kTagCol);
            const int tx = gx + 68, tyBar = gy + 5, tw = gw - 76, th = gh - 10;
            cv.Fill(tx, tyBar, tw, th, 0xFFF8F8F0u);
            cv.Fill(tx + 2, tyBar + 2, tw - 4, th - 4, kBarTrack);
            const int innerW = tw - 4;
            const int fw = (innerW * pct) / 100;
            if (fw > 0)
            {
                cv.Fill(tx + 2, tyBar + 2, fw, 3, kHpHi);
                cv.Fill(tx + 2, tyBar + 5, fw, th - 10, kHpMid);
                cv.Fill(tx + 2, tyBar + th - 5, fw, 3, kHpLo);
            }
            SDL_UpdateTexture(statusTex, nullptr, cv.px.data(), cv.w * 4);
        }

        if (bgTex)
        {
            SDL_RenderCopy(ren, bgTex, nullptr, nullptr);
        }
        else
        {
            SDL_SetRenderDrawColor(ren, 20, 14, 18, 255);
            SDL_RenderClear(ren);
        }
        if (statusTex)
        {
            const SDL_Rect sd = { 148, 346, cv.w, cv.h };
            SDL_RenderCopy(ren, statusTex, nullptr, &sd);
        }
        SDL_RenderPresent(ren);
    }

    void ReleaseSplashTexture()
    {
        if (bgTex) { SDL_DestroyTexture(bgTex); bgTex = nullptr; }
        if (statusTex) { SDL_DestroyTexture(statusTex); statusTex = nullptr; }
        cv = Canvas();
    }
};
#endif

static std::unique_ptr<u8[]> ReadFileOwned(const std::string& path, size_t& outLen
#ifdef __vita__
    , VitaEarlySplash* splash = nullptr
#endif
)
{
    outLen = 0;
#ifdef __vita__
    (void)splash;
    if (VitaPlatform::FileSize(path.c_str(), outLen) && outLen > 0)
    {
        const size_t prefixLen = std::min(outLen, VitaPlatform::kRomPrefixBytes);
        auto buf = std::make_unique<u8[]>(prefixLen);
        if (VitaPlatform::InitRomPager(path.c_str(), outLen, buf.get(), prefixLen)) return buf;
        outLen = 0;
        return nullptr;
    }
#endif
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return nullptr;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return nullptr; }
    const long len = ftell(f);
    if (len <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return nullptr; }
    auto buf = std::make_unique<u8[]>((size_t)len);
    if (fread(buf.get(), 1, (size_t)len, f) != (size_t)len) { fclose(f); return nullptr; }
    fclose(f);
    outLen = (size_t)len;
    return buf;
}

static bool WriteSave(const std::string& path, const std::vector<uint8_t>& bytes)
{
    if (path.empty()) return false;
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) { fprintf(stderr, "cannot open save temporary file %s\n", tmp.c_str()); return false; }
    bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    // A completed stdio write alone does not ask Linux to persist the data to storage.
#if defined(__linux__)
    if (ok) ok = fflush(f) == 0;
    if (ok) ok = fsync(fileno(f)) == 0;
#endif
    ok = fclose(f) == 0 && ok;
    if (!ok) { fprintf(stderr, "cannot finish writing save %s\n", tmp.c_str()); return false; }
#ifdef __SWITCH__
    // The Switch's file system will not rename onto an existing file, so the old save steps
    // aside first, and comes back if the new one cannot take its place.
    const std::string old = path + ".old";
    remove(old.c_str());
    const bool hadOld = rename(path.c_str(), old.c_str()) == 0;
    if (rename(tmp.c_str(), path.c_str()) != 0)
    {
        if (hadOld) rename(old.c_str(), path.c_str());
        fprintf(stderr, "cannot write save %s\n", path.c_str());
        return false;
    }
    if (hadOld) remove(old.c_str());
#else
    // std::filesystem::rename replaces an existing file on Windows too (plain rename()
    // fails there when the target exists, which kept every save after the first).
    std::error_code err;
    std::filesystem::rename(tmp, path, err);
    if (err)
    {
        fprintf(stderr, "cannot write save %s: %s\n", path.c_str(), err.message().c_str());
        return false;
    }
#endif
#if defined(__linux__)
    // Persist the directory entry after replacing the file. Leave the save dirty on error
    // so the next periodic flush retries instead of silently accepting an uncertain write.
    const std::string parent = std::filesystem::path(path).parent_path().empty()
        ? "." : std::filesystem::path(path).parent_path().string();
    const int dir = open(parent.c_str(), O_RDONLY | O_DIRECTORY);
    bool synced = dir >= 0;
    if (synced) { synced = fsync(dir) == 0; if (close(dir) != 0) synced = false; }
    if (!synced) { fprintf(stderr, "cannot sync save directory %s\n", parent.c_str()); return false; }
#endif
    fprintf(stderr, "[save] persisted %lu bytes to %s\n", (unsigned long)bytes.size(), path.c_str());
    fflush(stderr);
    return true;
}

#ifdef __vita__
// Only the emulation thread updates SaveData. The writer owns an immutable copy
// until the main thread joins it, including during suspend, restore and shutdown.
static struct {
    SDL_Thread* thread = nullptr;
    std::atomic<bool> done{false};
    std::vector<uint8_t> bytes;
    std::string path;
} saveWriter;

static bool FinishSaveWrite(bool wait)
{
    if (!saveWriter.thread || (!wait && !saveWriter.done.load(std::memory_order_acquire))) return true;
    int status;
    SDL_WaitThread(saveWriter.thread, &status);
    saveWriter.thread = nullptr;
    if (status == 0) CloudAuto::Saved();
    else Host::SaveIsDirty = true;
    return status == 0;
}
#endif

static bool FlushSave(const std::string& path)
{
#ifdef __vita__
    FinishSaveWrite(true);
#endif
    if (!Host::SaveIsDirty) return true;
    if (!WriteSave(path, Host::SaveData)) return false;
    Host::SaveIsDirty = false;
    return true;
}

#ifdef __vita__
static bool PeriodicSave(const std::string& path, bool due)
{
    const bool ok = FinishSaveWrite(false);
    if (!due || saveWriter.thread || !Host::SaveIsDirty) return ok;
    saveWriter.bytes = Host::SaveData;
    saveWriter.path = path;
    saveWriter.done.store(false, std::memory_order_relaxed);
    saveWriter.thread = SDL_CreateThread([](void*) -> int {
        const bool written = WriteSave(saveWriter.path, saveWriter.bytes);
        saveWriter.done.store(true, std::memory_order_release);
        return written ? 0 : 1;
    }, "save-writer", nullptr);
    if (!saveWriter.thread)
    {
        if (!FlushSave(path)) return false;
        CloudAuto::Saved();
        return ok;
    }
    Host::SaveIsDirty = false;
    return ok;
}
#endif

// Copies of the save in a backups folder beside it (backups/soulsilver-20261101-164500.sav), the
// last few that differ, so that a save that went back (#33) can be put back by hand. The one
// .prelaunch.bak is replaced at every start, by then already with the save that went back.
static void BackupSave(const std::string& path)
{
    namespace fs = std::filesystem;
    const std::vector<uint8_t> data = ReadFile(path);
    if (data.empty()) return;
    const fs::path p(path);
    const fs::path dir = (p.has_parent_path() ? p.parent_path() : fs::path(".")) / "backups";
    const std::string stem = p.stem().string();
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec)
    {
        fprintf(stderr, "cannot make save backup folder %s\n", dir.string().c_str());
        return;
    }
    // (Named <save>-YYYYMMDD-HHMMSS.sav, so that their names sort by time.)
    std::vector<fs::path> kept;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    {
        const std::string n = it->path().filename().string();
        if (n.size() == stem.size() + 20 && n.compare(0, stem.size() + 1, stem + "-") == 0 && it->path().extension() == ".sav")
            kept.push_back(it->path());
    }
    std::sort(kept.begin(), kept.end());
    if (!kept.empty() && ReadFile(kept.back().string()) == data) return;
    char when[32];
    const time_t now = time(nullptr);
    strftime(when, sizeof when, "%Y%m%d-%H%M%S", localtime(&now));
    const fs::path out = dir / (stem + "-" + when + ".sav");
    FILE* f = fopen(out.string().c_str(), "wb");
    if (!f || fwrite(data.data(), 1, data.size(), f) != data.size())
    {
        if (f) fclose(f);
        fprintf(stderr, "cannot write save backup %s\n", out.string().c_str());
        return;
    }
    fclose(f);
    fprintf(stderr, "[save] backup %s\n", out.string().c_str());
    kept.push_back(out);
    const size_t keep = 8;
    for (size_t i = 0; i + keep < kept.size(); i++) fs::remove(kept[i], ec);
}

struct Options
{
    std::string rom;
    std::string save;
    std::string script;
    std::string shotDir;
    std::set<uint32_t> shotAt;
    uint32_t shotEvery = 0;
    uint32_t hashEvery = 0;
    std::string nav;                     // test aid: walk to these tiles, "x,z;x,z;...", holding the script meanwhile
    bool navStopOnBattle = false;        // end --nav when a battle starts, so the script can play it
    uint32_t stopAt = 0;                 // real frame at which to quit, whatever the script clock says
    uint32_t navAfter = 0;               // script frame at which --nav starts
    std::vector<std::pair<int, std::string>> navMapIds; // grids of single interior maps
    std::string navMap;                  // permission grid from tools/navmap.py for --nav
    uint32_t posEvery = 0;               // test aid: print map and player tile every N frames
    uint32_t frames = 0;
    bool headless = false;
    bool noSave = false;
    bool recomp = true;
    bool lockstep = false;
    bool fullscreen = false;
    bool swapped = false;
    bool logSections = false;
    bool noWide = false;                 // turn the widescreen 3D renderer off
    bool romHack = false;                // a ROM hack (the game list's romhacks.h): said once as it starts
    std::string funcs;                   // function table for a game that is not recompiled (tools/bw2/funcmap.py); with --interp or --jit
    bool jit = false;                    // melonDS's JIT (a game that is not recompiled, built with SSR_JIT)
    bool forceField = false;             // test aid: treat every frame as the overworld (for games other than SoulSilver)
    bool benchCompose = false;           // headless: compose the merged picture every frame, to time it
    bool autoFocus = true;
    bool layoutGiven = false;
    bool audioStats = false;
    int interp60 = -1;                   // 3D frame interpolation: -1 = from settings (off when headless)
    int gpu3d = -1;                      // 3D on the graphics chip: -1 = from settings (off when headless)
    bool battleMash = false;             // test aid: tap A through battles, pausing the script meanwhile
    bool countChanges = false;           // report how many frames changed the top screen
    bool shotLayers = false;             // also write a per-pixel layer map with each screenshot
    std::set<uint32_t> traceFuncsAt;     // frames at which to list the functions that just ran
    std::string symbols = "gen/symbols.txt";
    std::string config;          // settings file
    std::string stateLoad;       // snapshot to resume from
    std::string stateSave;       // snapshot to write
    uint32_t stateSaveAt = 0;    // frame at which to write it
    bool rawShots = false;       // also capture unmodified DS screens beside composed screenshots
    int composeW = 0, composeH = 0; // screenshots use the single-display layout at this size
    int scale = 3;
    std::string layout = "merged";
    // Test runs (on the Switch from test.txt, see switch_platform.cpp):
    bool relative = false;       // --frames, --shot-at, --stop-at and the input script count from the snapshot's frame
    std::string timing;          // a line per frame with where its time went (CSV)
    std::vector<std::string> sets; // settings for this run only ("wide_lines=720"); the settings file is then not written
    bool keepSettings = false;   // never write the settings file
    bool dekoProbe = false;      // Switch: a test of deko3D when the window is up (frontend/dekoprobe.h)
    bool testRun = false;        // a run from test.txt: controllers and the pause menu ignored
    bool windowShots = true;     // in a window, screenshots also read back what was shown
    int wideGpu = -1;            // the widescreen world by the graphics chip: -1 = from settings
    int ds3dGpu = -1;            // with it, the DS-resolution 3D picture: -1 = from settings
};

static void Usage()
{
    fprintf(stderr,
        "usage: ssrecomp <rom.nds> [options]\n"
        "  --save <file>        save file (default: <rom>.sav)\n"
        "  --no-save            never write the save file\n"
        "  --layout <name>      merged | hybrid | side | vertical | top | bottom (default merged)\n"
        "  --config <file>      settings file (default: ssrecomp.cfg beside the save)\n"
        "  --scale <n>          window scale (default 3)\n"
        "  --fullscreen         start in fullscreen (F11 toggles)\n"
        "  --headless           no window or audio; run as fast as possible\n"
        "  --frames <n>         stop after n frames\n"
        "  --input <file>       scripted input\n"
        "  --swap               start with the bottom screen as the large one (hybrid)\n"
        "  --no-auto-focus      keep the top screen large instead of choosing automatically\n"
        "  --compose <WxH>      screenshots show the chosen layout at this size instead of\n"
        "                       the two raw screens stacked\n"
        "  --state-save <file> --state-at <frame>   write a snapshot at that frame\n"
        "  --state-load <file>  resume from a snapshot (frame numbering continues)\n"
        "  --relative           --frames, --shot-at, --stop-at and --input count from the snapshot's frame\n"
        "  --timing <file.csv>  a line per frame: where its time went (ms)\n"
        "  --set key=value      a setting for this run only (as in ssrecomp.cfg); settings are not saved\n"
        "  --keep-settings      never write the settings file\n"
        "  --deko-probe         Switch: test deko3D (the Switch's graphics API) at start, in the log\n"
        "  --test-run           ignore controllers and the pause menu (test runs from test.txt)\n"
        "  --no-window-shots    in a window, no window_*.png read back from the screen (only frame_*)\n"
        "  --env NAME=VALUE     set an environment variable (diagnostics such as SSR_WIDE_PROF=1)\n"
        "  --wide-gpu           the widescreen world drawn by the graphics chip (Switch: deko3D;\n"
        "                       elsewhere OpenGL, with --headless only, for tests; also SSR_WIDE_GPU=1)\n"
        "  --no-ds3d-gpu        with --wide-gpu, the DS-resolution 3D picture still by the processor\n"
        "  --shot-dir <dir>     where screenshots go\n"
        "  --shot-at <a,b,c>    screenshot these frames\n"
        "  --shot-raw           also save the unmodified DS screens for composed screenshots\n"
        "  --shot-every <n>     screenshot every n frames\n"
        "  --hash-every <n>     print a state hash every n frames\n"
        "  --log-sections       print which overlays run code and which merged scene is shown, on change\n"
        "  --interp60 / --no-interp60   force the 60 fps 3D interpolation on or off\n"
        "  --gpu3d / --no-gpu3d   draw the 3D scene on the graphics chip (OpenGL through EGL) or not\n"
        "  --battle-mash        while a battle is running, tap A and hold the input script (and the\n"
        "                       frame used by --state-at) still, so scripts can walk through grass\n"
        "  --count-changes      report on how many frames the top screen image changed\n"
        "  --audio-stats        print the peak and RMS level of the generated audio at exit\n"
        "  --shot-layers        with each screenshot, also write layers_<frame>.png colouring every\n"
        "                       pixel by the 2D layer it came from\n"

        "  --trace-funcs <a,b>  at these frames, write the names of all game functions entered in\n"
        "                       the last two frames to funcs_<frame>.txt in the screenshot directory\n"
        "  --symbols <file>     function list for --trace-funcs (default gen/symbols.txt)\n"
        "  --interp             run the ARM9 on the interpreter instead of recompiled code\n"
        "  --jit                run the ARM9 on melonDS's JIT (a game that is not recompiled;\n"
        "                       built with -DSSR_JIT=ON)\n"
        "  --funcs <file>       function table of a game that is not recompiled (Black 2:\n"
        "                       tools/bw2/funcmap.py); its layouts follow the functions that run\n"
        "  --lockstep           run interpreter and recompiled code side by side and compare\n"
        "                       every ARM9 instruction (headless only)\n"
        "  --log <0-3>          core log level (0 = everything)\n");
}

static bool ParseArgs(int argc, char** argv, Options& o)
{
    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return (i + 1 < argc) ? argv[++i] : ""; };
        if (a == "--save") o.save = next();
        else if (a == "--no-save") o.noSave = true;
        else if (a == "--layout") { o.layout = next(); o.layoutGiven = true; }
        else if (a == "--config") o.config = next();
        else if (a == "--audio-stats") o.audioStats = true;
        else if (a == "--shot-layers") o.shotLayers = true;
        else if (a == "--count-changes") o.countChanges = true;
        else if (a == "--battle-mash") o.battleMash = true;
        else if (a == "--interp60") o.interp60 = 1;
        else if (a == "--no-interp60") o.interp60 = 0;
        else if (a == "--gpu3d") o.gpu3d = 1;
        else if (a == "--no-gpu3d") o.gpu3d = 0;

        else if (a == "--symbols") o.symbols = next();
        else if (a == "--trace-funcs")
        {
            std::istringstream ss(next());
            std::string tok;
            while (std::getline(ss, tok, ',')) o.traceFuncsAt.insert(strtoul(tok.c_str(), nullptr, 10));
        }
        else if (a == "--scale") o.scale = atoi(next().c_str());
        else if (a == "--headless") o.headless = true;
        else if (a == "--fullscreen") o.fullscreen = true;
        else if (a == "--swap") o.swapped = true;
        else if (a == "--log-sections") o.logSections = true;
        else if (a == "--no-wide") o.noWide = true;
        else if (a == "--rom-hack") o.romHack = true;
        else if (a == "--force-field") o.forceField = true;
        else if (a == "--funcs") o.funcs = next();
        else if (a == "--jit") o.jit = true;
        else if (a == "--bench-compose") o.benchCompose = true;
        else if (a == "--no-auto-focus") o.autoFocus = false;
        else if (a == "--shot-raw") o.rawShots = true;
        else if (a == "--state-save") o.stateSave = next();
        else if (a == "--state-at") o.stateSaveAt = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--state-load") o.stateLoad = next();
        else if (a == "--relative") o.relative = true;
        else if (a == "--timing") o.timing = next();
        else if (a == "--set") o.sets.push_back(next());
        else if (a == "--keep-settings") o.keepSettings = true;
        else if (a == "--deko-probe") o.dekoProbe = true;
        else if (a == "--test-run") o.testRun = true;
        else if (a == "--no-window-shots") o.windowShots = false;
        else if (a == "--wide-gpu") o.wideGpu = 1;
        else if (a == "--env")
        {
            // (For test runs from test.txt on the Switch, which cannot set the environment.)
            const std::string kv = next();
            const size_t eq = kv.find('=');
            if (eq != std::string::npos)
            {
#ifdef _WIN32
                _putenv_s(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str());
#else
                setenv(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), 1);
#endif
            }
        }
        else if (a == "--no-wide-gpu") o.wideGpu = 0;
        else if (a == "--no-ds3d-gpu") o.ds3dGpu = 0;
        else if (a == "--compose") sscanf(next().c_str(), "%dx%d", &o.composeW, &o.composeH);
        else if (a == "--interp") o.recomp = false;
        else if (a == "--lockstep") { o.lockstep = true; o.headless = true; o.noSave = true; }
        else if (a == "--frames") o.frames = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--input") o.script = next();
        else if (a == "--shot-dir") o.shotDir = next();
        else if (a == "--shot-every") o.shotEvery = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--nav") o.nav = next();
        else if (a == "--nav-stop-on-battle") o.navStopOnBattle = true;
        else if (a == "--stop-at") o.stopAt = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--nav-after") o.navAfter = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--nav-map") o.navMap = next();
        else if (a == "--nav-map-id")
        {
            std::string v = next();
            size_t eq = v.find('=');
            if (eq != std::string::npos) o.navMapIds.push_back({ atoi(v.c_str()), v.substr(eq + 1) });
        }
        else if (a == "--pos-every") o.posEvery = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--hash-every") o.hashEvery = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--log") Host::LogLevel = atoi(next().c_str());
        else if (a == "--shot-at")
        {
            std::istringstream ss(next());
            std::string tok;
            while (std::getline(ss, tok, ',')) o.shotAt.insert(strtoul(tok.c_str(), nullptr, 10));
        }
        else if (a[0] == '-') return false;
        else o.rom = a;
    }
    return !o.rom.empty();
}

// The DS clock. The game lights the overworld by the time of day (dark blue at night,
// orange in the evening), so it follows the computer's clock as on a real DS; the tests
// use a fixed noon so their pictures do not depend on when they run.
// SSR_CLOCK="YYYY-MM-DD HH:MM" overrides it.
static void SetClock(NDS& nds, bool fixed)
{
    int y = 2026, mo = 1, d = 1, h = 12, mi = 0, sec = 0;
    if (const char* c = getenv("SSR_CLOCK"))
        sscanf(c, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi);
#ifdef __SWITCH__
    // (localtime() below gives UTC there: the console's own time zone is asked for instead.)
    else if (!fixed && SwitchPlatform::LocalTime(y, mo, d, h, mi, sec)) {}
#elif defined(__vita__)
    else if (!fixed && VitaPlatform::LocalTime(y, mo, d, h, mi, sec)) {}
#endif
    else if (!fixed)
    {
        time_t now = time(nullptr);
        struct tm t = *localtime(&now);
        y = t.tm_year + 1900; mo = t.tm_mon + 1; d = t.tm_mday;
        h = t.tm_hour; mi = t.tm_min; sec = t.tm_sec;
    }
    nds.RTC.SetDateTime(y, mo, d, h, mi, sec);
}

// SoulSilver's widened battle picture (battlewide.h) in two halves, where its BattleWide has
// them (ssrecomp-soulsilver.patch splits Build into Grab, a quick copy right after the frame, and
// Render, the slow part): with the pipeline, Render then runs beside the next frame's emulation
// instead of between frames. Without them (the shared code alone), Build as before. (Overloads
// chosen by whether the calls compile: the int one is preferred where it does.)
template <class B> static auto BattleGrab(B& bw, melonDS::NDS& nds, const ScreenImage& top, int extend, const WideImage* world,
    float viewWidth, int unitNum, bool sharePixels, int) -> decltype(bw.Grab(nds, top, extend, world, viewWidth, unitNum, true, sharePixels))
{
    return bw.Grab(nds, top, extend, world, viewWidth, unitNum, true, sharePixels);
}
template <class B> static bool BattleGrab(B&, melonDS::NDS&, const ScreenImage&, int, const WideImage*, float, int, bool, long)
{
    return false;
}

// Normalize downloaded .dsv (DeSmuME 122-byte footer) and .duc (Action Replay 500/164-byte header)
// save files into raw flash images in memory without mutating the file on disk.
static void NormalizeSaveBuffer(std::vector<uint8_t>& sav, const std::string& path)
{
    if (sav.empty()) return;
    if (sav.size() > 122 && memcmp(sav.data() + sav.size() - 16, "|-DESMUME SAVE-|", 16) == 0)
    {
        const size_t orig = sav.size();
        sav.resize(orig - 122);
        fprintf(stderr, "[save] stripped 122-byte DeSmuME .dsv footer from %s (%zu -> %zu bytes)\n",
                path.c_str(), orig, sav.size());
    }
    auto hasHgssMagicAt = [&](size_t off) -> bool {
        if (off + 0x0F624 > sav.size()) return false;
        const uint8_t* p = sav.data() + off + 0x0F620;
        return p[0] == 0x20 && p[1] == 0x06 && p[2] == 0x06 && p[3] == 0x23;
    };
    if (sav.size() == 524288u + 500u &&
        (memcmp(sav.data(), "ARDS", 4) == 0 || hasHgssMagicAt(500)))
    {
        sav.erase(sav.begin(), sav.begin() + 500);
        fprintf(stderr, "[save] stripped 500-byte Action Replay .duc header from %s (524788 -> %zu bytes)\n",
                path.c_str(), sav.size());
    }
    else if (sav.size() == 524288u + 164u &&
             (memcmp(sav.data(), "ARDS", 4) == 0 || hasHgssMagicAt(164)))
    {
        sav.erase(sav.begin(), sav.begin() + 164);
        fprintf(stderr, "[save] stripped 164-byte Action Replay DSi .duc header from %s (524452 -> %zu bytes)\n",
                path.c_str(), sav.size());
    }
    if ((sav.size() & (sav.size() - 1)) != 0)
    {
        fprintf(stderr, "[save] WARNING: %s has non-power-of-two size %zu bytes (expected 524288 for HGSS); save may be truncated or wrapped\n",
                path.c_str(), sav.size());
    }
}
template <class B> static auto BattleRender(B& bw, WideImage& out, int) -> decltype(bw.Render(out), bool())
{
#ifdef __vita__
    const bool savedVitaGL = out.vitaGL;
    const bool savedLayered = out.vitaGLLayered;
    const int savedScreen = out.vitaGLScreen;
    const uint64_t savedSerial = out.vitaGLSerial;
    const int savedFadeMode = out.fadeMode;
    const int savedFade = out.fade;
    const uint8_t savedBg0Prio = out.vitaGLBg0Prio;
    const uint8_t savedFgBgMask = out.vitaGLFgBgMask;
    const uint8_t* savedObjPrio = out.vitaGLObjPrio;
    if (!bw.JoinAsync(out))
        bw.Render(out);
#else
    bw.Render(out);
#endif
#ifdef __vita__
    if (savedVitaGL && savedLayered)
    {
        out.vitaGL = true;
        out.vitaGLLayered = true;
        out.vitaGLScreen = savedScreen;
        out.vitaGLSerial = savedSerial;
        out.fadeMode = savedFadeMode;
        out.fade = savedFade;
        out.vitaGLBg0Prio = savedBg0Prio;
        out.vitaGLFgBgMask = savedFgBgMask;
        out.vitaGLObjPrio = bw.ObjPrioPtr() ? bw.ObjPrioPtr() : savedObjPrio;
        out.vitaGLShiftedHp = bw.CenterHpMaskPtr();
    }
#endif
    return true;
}
template <class B> static bool BattleRender(B&, WideImage&, long) { return false; }
template <class B> static auto BattleSplit(B& bw, int) -> decltype(&B::Render, bool()) { return true; }
template <class B> static bool BattleSplit(B&, long) { return false; }

static bool UseJit = false;
static int WideLinesNow = 0; // the widescreen 3D's height this frame (see where it is set)
static bool UseFastMem = false; // the JIT's fast memory came on (MakeConsole)
// The pause menu's EMULATION row: on the Switch, in builds with melonDS's JIT (Black 2).
// (Not any more: FAST JIT is always used, with its automatic fallback for a start that fails
// and the interpreter when L is held. Set to 1 to bring the row back for testing.)
#define SSR_MENU_EMULATION 0

// Whether the 3D scene is drawn by the graphics chip (melonDS/src/GPU3D_GLThread.h) rather than
// by melonDS's software renderer on a thread of its own.
static bool UseGpu3D = false;
// A file that exists while the 3D on the graphics chip is on and has not yet drawn 600 frames:
// if it is there at the next start, that one hung or crashed (the whole Switch hung once), and
// the setting is turned off.
static std::string Gpu3DMarker;
// The same for the widescreen world on the graphics chip (GPU3D_WideGpu.h).
static std::string WideGpuMarker;
static uint32_t WideGpuFrames = 0;
// Whether the DS-resolution 3D picture is drawn by the graphics chip too (GPU3D_WideGpu.h's
// WideGpuDSRenderer), which goes with the widescreen world on it.
static bool UseDSGpu = false;
static void ApplyDSGpu(NDS& nds, bool on)
{
    if (on == UseDSGpu) return;
    melonDS::WideWait();
    if (on)
    {
        std::string info;
        auto r = melonDS::WideGpuMakeDS(info);
        if (!r)
        {
            fprintf(stderr, "[widegpu] the DS-resolution picture stays with the processor (%s)\n", info.c_str());
            return;
        }
        if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds.GPU.GetRenderer3D())) soft->SetThreaded(false, nds.GPU);
        nds.GPU.GPU3D.SetCurrentRenderer(std::move(r));
        UseDSGpu = true;
        fprintf(stderr, "[widegpu] the DS-resolution 3D picture is drawn by the graphics chip too\n");
    }
    else
    {
        nds.GPU.GPU3D.SetCurrentRenderer(std::make_unique<melonDS::SoftRenderer>());
        UseDSGpu = false;
        if (!getenv("SSR_NO_RENDER_THREAD"))
            if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds.GPU.GetRenderer3D())) soft->SetThreaded(true, nds.GPU);
        fprintf(stderr, "[widegpu] the DS-resolution 3D picture is drawn by the processor\n");
    }
}
// Whether the DS-resolution 3D picture goes to the graphics chip with the widescreen world.
static bool DSPictureOnGpu(bool headless)
{
#ifdef __SWITCH__
    return true;
#else
    return headless;
#endif
}
static bool StartWideGpu()
{
    if (!WideGpuMarker.empty())
        if (FILE* f = fopen(WideGpuMarker.c_str(), "wb"))
        {
            fclose(f);
            WideGpuFrames = 0;
        }
    std::string info;
    if (melonDS::WideGpuStart(info))
    {
        fprintf(stderr, "[widegpu] the widescreen world is drawn by the graphics chip (%s)%s%s\n",
            melonDS::WideGpuCurrent->Name(), info.empty() ? "" : ": ", info.c_str());
        return true;
    }
    fprintf(stderr, "[widegpu] the graphics chip could not be set up (%s); the processor draws the widescreen world\n",
        info.c_str());
    if (!WideGpuMarker.empty()) remove(WideGpuMarker.c_str());
    return false;
}
static uint32_t Gpu3DFrames = 0;

#ifdef SSR_GPU3D
// Each step of the 3D on the graphics chip's first frames, made to reach the log file at once.
static void Gpu3DTrace(const char* step)
{
    fprintf(stderr, "[gpu3d] %s\n", step);
    fflush(stderr);
#if defined(__SWITCH__) || defined(__linux__)
    fsync(fileno(stderr));
#endif
}
#endif

// Puts the chosen 3D renderer in place, between frames. The graphics chip's needs an OpenGL
// context (frontend/glcontext.cpp); without one the software renderer stays. The framebuffers
// stay as they are (GPU3D::SetCurrentRenderer, not GPU::SetRenderer3D, which makes new ones):
// the frame waiting to be shown points into them.
static void ApplyRenderer3D(NDS& nds, bool gpu)
{
#ifdef SSR_GPU3D
    if (gpu && !UseGpu3D)
    {
        melonDS::WideWait(); // (its threads read the software renderer's textures)
        melonDS::GLThreadRenderer::CreateContext = SsrCreateGLContext;
        melonDS::GLThreadRenderer::Enter = SsrEnterGLContext;
        melonDS::GLThreadRenderer::Leave = SsrLeaveGLContext;
        melonDS::GLThreadRenderer::Trace = Gpu3DTrace;
        if (!Gpu3DMarker.empty())
            if (FILE* f = fopen(Gpu3DMarker.c_str(), "wb"))
            {
                fclose(f);
                Gpu3DFrames = 0;
            }
        std::string info;
        auto r = melonDS::GLThreadRenderer::Start(info);
        if (r)
        {
            if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds.GPU.GetRenderer3D()))
                soft->SetThreaded(false, nds.GPU);
            nds.GPU.GPU3D.SetCurrentRenderer(std::move(r));
            UseGpu3D = true;
            fprintf(stderr, "[gpu3d] on: %s\n", info.c_str());
            return;
        }
        fprintf(stderr, "[gpu3d] not available (%s): the 3D is drawn by the processor\n", info.c_str());
        if (!Gpu3DMarker.empty()) remove(Gpu3DMarker.c_str());
    }
    else if (!gpu && UseGpu3D)
    {
        melonDS::WideWait(); // (the graphics chip's thread may be drawing it)
        nds.GPU.GPU3D.SetCurrentRenderer(std::make_unique<melonDS::SoftRenderer>());
        UseGpu3D = false;
        if (!Gpu3DMarker.empty()) remove(Gpu3DMarker.c_str());
        fprintf(stderr, "[gpu3d] off\n");
    }
#else
    (void)gpu;
#endif
    // The DS-resolution 3D picture is drawn on its own thread, alongside the CPU emulation.
    if (!UseGpu3D && !getenv("SSR_NO_RENDER_THREAD"))
        if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds.GPU.GetRenderer3D()))
            soft->SetThreaded(true, nds.GPU);
}

// RETROACHIEVEMENTS is on (read from the settings file before the console is made): WIDE MAP
// LOADING is left off, as it gives the console more memory and the game's map more of it, which
// can move what achievements read.
static bool AchievementsOn = false;

// Firmware has a fixed expected length. Reject incomplete or oversized files without reading
// an arbitrary amount into memory before discovering that they are not usable firmware.
static std::vector<uint8_t> ReadFirmwareFile(const std::string& path, size_t expected)
{
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return {};
    std::vector<uint8_t> data(expected);
    const bool complete = fread(data.data(), 1, data.size(), file) == data.size();
    const bool exact = complete && fgetc(file) == EOF && !ferror(file);
    const bool closed = fclose(file) == 0;
    if (!exact || !closed) data.clear();
    return data;
}

static std::unique_ptr<NDS> MakeConsoleOwned(std::unique_ptr<u8[]> ownedRom, size_t romSize, bool largeMainRAM, const std::vector<uint8_t>& sav, bool fixedClock)
{
    NDSCart::NDSCartArgs cartArgs;
    if (!sav.empty())
    {
        cartArgs.SRAM = std::make_unique<u8[]>(sav.size());
        memcpy(cartArgs.SRAM.get(), sav.data(), sav.size());
        cartArgs.SRAMLength = (u32)sav.size();
    }
    auto cart = NDSCart::ParseROM(std::move(ownedRom), (u32)romSize, nullptr, std::move(cartArgs));
    if (!cart)
    {
        fprintf(stderr, "ROM rejected by the core\n");
        return nullptr;
    }
    NDSArgs args;
    // melonDS's JIT only for a game that is not recompiled (--jit, Black 2).
    // SSR_JIT_NOFASTMEM=1: as on the Switch, where fast memory is not available, for testing.
    if (UseJit)
    {
        JITArgs jit;
        if (getenv("SSR_JIT_NOFASTMEM")) jit.FastMemory = false;
        args.JIT = jit;
    }
    else args.JIT = std::nullopt;
    // The firmware kept from before (firmware.bin, see Host::FirmwarePath), when it is one: the
    // same size as the firmware made fresh otherwise.
    if (!Host::FirmwarePath.empty())
    {
        const size_t expected = Firmware(0).Length();
#ifdef __SWITCH__
        // (A save of the settings that was cut short can leave them in the rollback copy alone.)
        {
            std::error_code missing;
            if (!std::filesystem::exists(Host::FirmwarePath, missing) && !missing)
                rename((Host::FirmwarePath + ".old").c_str(), Host::FirmwarePath.c_str());
        }
#endif
        const auto firmware = ReadFirmwareFile(Host::FirmwarePath, expected);
        if (!firmware.empty())
        {
            args.Firmware = Firmware(firmware.data(), (u32)firmware.size());
            fprintf(stderr, "[firmware] %s\n", Host::FirmwarePath.c_str());
        }
        else
        {
            std::error_code error;
            if (std::filesystem::exists(std::filesystem::u8path(Host::FirmwarePath), error))
                fprintf(stderr, "[firmware] cannot use %s; expected exactly %lu bytes; a fresh firmware is used\n", Host::FirmwarePath.c_str(), (unsigned long)expected);
        }
    }
    auto nds = std::make_unique<NDS>(std::move(args));
#ifdef JIT_ENABLED
    UseFastMem = UseJit && nds->JIT.FastMemoryEnabled();
#endif
    nds->SetNDSCart(std::move(cart));
    nds->LargeMainRAM = largeMainRAM;
#ifdef __vita__
    if (!fixedClock)
    {
        const char* lleEnv = std::getenv("SSR_ARM7_LLE");
        nds->HLE7Enabled = !(lleEnv && lleEnv[0] == '1');
    }
#endif
    nds->Reset();
    nds->SetupDirectBoot("game.nds");
    SetClock(*nds, fixedClock);
    nds->Start();
    return nds;
}

static std::unique_ptr<NDS> MakeConsole(const std::vector<uint8_t>& rom, const std::vector<uint8_t>& sav, bool fixedClock)
{
    // Black 2 and White 2 (US) get 8 MB of main RAM, for their wider map (frontend/bw2map.h).
    const bool largeMainRAM = !AchievementsOn && Bw2Map::WantsLargeRAM(rom);
    auto romCopy = std::make_unique<u8[]>(rom.size());
    memcpy(romCopy.get(), rom.data(), rom.size());
    return MakeConsoleOwned(std::move(romCopy), rom.size(), largeMainRAM, sav, fixedClock);
}

struct TraceState
{
    u32 r[16];
    u32 cpsr;
    s32 cycles;
    u64 ts;
};

static std::vector<TraceState> TraceLog;
static size_t TracePos = 0;
static uint32_t TraceFrame = 0;
static bool TraceFailed = false;
static u32 TracePrevR15 = 0, TracePrevCPSR = 0;

static void TraceCapture(ARMv5* cpu, TraceState& st)
{
    memcpy(st.r, cpu->R, sizeof(st.r));
    st.cpsr = cpu->CPSR;
    st.cycles = cpu->Cycles;
    st.ts = cpu->NDS.ARM9Timestamp;
}

static void TraceRecord(ARMv5* cpu, void*)
{
    TraceLog.emplace_back();
    TraceCapture(cpu, TraceLog.back());
}

static void TraceDump(const char* tag, const TraceState& st)
{
    fprintf(stderr, "  %s:", tag);
    for (int i = 0; i < 16; i++) fprintf(stderr, " r%d=%08x", i, st.r[i]);
    fprintf(stderr, " cpsr=%08x cycles=%d ts=%llu\n", st.cpsr, st.cycles, (unsigned long long)st.ts);
}

static void TraceCompare(ARMv5* cpu, void*)
{
    if (TraceFailed) return;
    TraceState now;
    memset(&now, 0, sizeof(now));
    TraceCapture(cpu, now);
    bool bad = TracePos >= TraceLog.size();
    if (!bad)
    {
        const TraceState& want = TraceLog[TracePos];
        bad = memcmp(want.r, now.r, sizeof(now.r)) != 0 || want.cpsr != now.cpsr ||
            want.cycles != now.cycles || want.ts != now.ts;
    }
    if (bad)
    {
        TraceFailed = true;
        bool thumb = (TracePrevCPSR & 0x20) != 0;
        fprintf(stderr, "LOCKSTEP MISMATCH frame %u instruction #%lu at %08x (%s) opcode %08x\n",
            TraceFrame, (unsigned long)TracePos, TracePrevR15 - (thumb ? 2 : 4), thumb ? "thumb" : "arm", cpu->CurInstr);
        if (TracePos < TraceLog.size()) TraceDump("interp", TraceLog[TracePos]);
        else fprintf(stderr, "  interp: ran fewer instructions this frame (%lu)\n", (unsigned long)TraceLog.size());
        TraceDump("recomp", now);
    }
    TracePos++;
    TracePrevR15 = cpu->R[15];
    TracePrevCPSR = cpu->CPSR;
}

// Decides which DS screen should be the large one on a single display.
//
// Two signals: a screen showing one flat colour has nothing to look at, and some
// applications (recognised by their per-frame function having just run) are driven
// from the bottom screen. A manual swap overrides the decision until it next changes.
struct AutoFocus
{
    int mode = 0;              // 0 automatic, 1 top screen large, 2 bottom screen large
    bool wantBottom = false;   // current automatic decision
    bool manualFlip = false;
    int pending = 0;           // frames the opposite decision has been stable
    std::vector<const RcApp*> bottomApps;
    std::vector<const RcApp*> athlonApps;
    std::vector<const RcApp*> touchOnlyApps; // played only by touch: the stick touch cursor comes on there

    void Init()
    {
        // Applications whose controls and content are on the bottom screen.
        static const char* names[] = {
            "Bag", "PartyMenu", "NamingScreen", "Pokegear", "GearConfigure", "GearMap", "GearPhone", "GearRadio",
            "TownMap", "PCBox", "EasyChat", "VoltorbFlip", "Pokedex", "ScratchOffCards", "AlphPuzzle",
            "TrainerCard", "TrainerCardSignature", "BugContestSwapMon", "WirelessTradeSelectMon",
#ifndef VITA_GAME_SGP
            "OptionsMenu",
#endif
            "MainMenu", "ApricornBox", "PalPad", "BerryPots",
        };
        for (unsigned i = 0; i < rc_num_apps; i++)
            for (const char* n : names)
                if (!strcmp(rc_apps[i].name, n)) bottomApps.push_back(&rc_apps[i]);
        // The Pokeathlon: choosing the Pokemon and the events are played on the touch screen,
        // but the announcer talks in a box on the top screen and each event's title card is
        // on the top screen alone (see AthlonBottom).
        for (unsigned i = 0; i < rc_num_apps; i++)
            if (!strcmp(rc_apps[i].name, "PokeathlonCourse") || !strcmp(rc_apps[i].name, "PokeathlonUnkApp"))
                athlonApps.push_back(&rc_apps[i]);
        // The Ruins of Alph's sliding puzzle takes no buttons at all, not even to quit (GitHub #108).
        for (unsigned i = 0; i < rc_num_apps; i++)
            if (!strcmp(rc_apps[i].name, "AlphPuzzle") || !strcmp(rc_apps[i].name, "TrainerCardSignature"))
                touchOnlyApps.push_back(&rc_apps[i]);
    }

    // A HeartGold/SoulSilver text box on the top screen: white across its middle rows and the
    // dark end with the arrow at the right. (The Pokemon chooser's medal panel is white in
    // the same place but runs to the edge.)
    static bool TopTextBox(const u32* top)
    {
        auto light = [](u32 c) { return ((c >> 16) & 0xFF) >= 0xD8 && ((c >> 8) & 0xFF) >= 0xD8 && (c & 0xFF) >= 0xD8; };
        auto dark = [](u32 c) { return ((c >> 16) & 0xFF) < 0x70 && ((c >> 8) & 0xFF) < 0x70 && (c & 0xFF) < 0x70; };
        int n = 0;
        for (int y : { 160, 168, 176 })
            for (int x = 16; x < 228; x++) n += light(top[y * 256 + x]);
        return n >= 3 * 212 * 6 / 10 && dark(top[168 * 256 + 244]) && dark(top[168 * 256 + 248]);
    }

    // The Pokeathlon on the touch screen, except while the announcer talks or the touch
    // screen is empty (an event's title card).
    bool AthlonBottom(bool active, const u32* top, const u32* bot) const
    {
        return active && top && bot && !Blank(bot) && !TopTextBox(top);
    }

    static inline uint32_t blankCacheEpoch = 1;
    static inline const u32* wideNonBlankFb = nullptr;
    static void BeginBlankFrame() { blankCacheEpoch++; wideNonBlankFb = nullptr; }
    static void SetWideNonBlank(const u32* fb) { wideNonBlankFb = fb; }

    static bool Blank(const u32* fb)
    {
        if (!fb) return true;
        if (fb == wideNonBlankFb) return false;
        struct Entry { uint32_t epoch; const u32* ptr; bool val; };
        static Entry cache[4] = {};
        static unsigned nextSlot = 0;
        for (const Entry& e : cache)
            if (e.epoch == blankCacheEpoch && e.ptr == fb) return e.val;

        const u32 c = fb[0] & 0xFFFFFF;
        bool isBlank = (fb[255] & 0xFFFFFF) == c && (fb[128 * 256 + 128] & 0xFFFFFF) == c &&
            (fb[256 * 191 + 255] & 0xFFFFFF) == c;
        // Quick strided sample rejects non-blank frames immediately without scanning all 49,152 pixels.
        for (int i = 131; isBlank && i < 256 * 192; i += 257)
        {
            if ((fb[i] & 0xFFFFFF) != c) { isBlank = false; break; }
        }
        if (isBlank)
        {
#if defined(__vita__) && defined(__ARM_NEON)
            const uint32x4_t vc = vdupq_n_u32(c);
            const uint32x4_t vmask = vdupq_n_u32(0x00FFFFFFu);
            uint32x4_t diff = vdupq_n_u32(0);
            for (int i = 0; i < 256 * 192; i += 16)
            {
                const uint32x4_t p0 = vandq_u32(vld1q_u32(fb + i), vmask);
                const uint32x4_t p1 = vandq_u32(vld1q_u32(fb + i + 4), vmask);
                const uint32x4_t p2 = vandq_u32(vld1q_u32(fb + i + 8), vmask);
                const uint32x4_t p3 = vandq_u32(vld1q_u32(fb + i + 12), vmask);
                diff = vorrq_u32(diff, vorrq_u32(veorq_u32(p0, vc), veorq_u32(p1, vc)));
                diff = vorrq_u32(diff, vorrq_u32(veorq_u32(p2, vc), veorq_u32(p3, vc)));
                if ((i & 255) == 240)
                {
                    const uint64x2_t d64 = vreinterpretq_u64_u32(diff);
                    if (vgetq_lane_u64(d64, 0) | vgetq_lane_u64(d64, 1)) { isBlank = false; break; }
                }
            }
            if (isBlank)
            {
                const uint64x2_t d64 = vreinterpretq_u64_u32(diff);
                isBlank = (vgetq_lane_u64(d64, 0) | vgetq_lane_u64(d64, 1)) == 0;
            }
#else
            for (int i = 1; i < 256 * 192; i++)
                if ((fb[i] & 0xFFFFFF) != c) { isBlank = false; break; }
#endif
        }
        cache[nextSlot++ & 3] = { blankCacheEpoch, fb, isBlank };
        return isBlank;
    }

    // appBottom: one of bottomApps is starting, running or ending (its probes, which see
    // the start and end too, unlike the check below).
    void Update(const u32* top, const u32* bot, bool fieldNow = false, bool appBottom = false)
    {
        bool topBlank = Blank(top);
        int botBlankCached = -1;
        auto isBotBlank = [&]() -> bool {
            if (botBlankCached < 0) botBlankCached = Blank(bot) ? 1 : 0;
            return botBlankCached != 0;
        };
        bool want = wantBottom;
        int hold = 12;
        if (topBlank && isBotBlank())
            ; // fade or load: keep whatever is showing
        else if (appBottom && !fieldNow)
        {
            // Straight to the bottom screen, even while it is still dark and the other one
            // is not: an application loading draws one screen before the other, and
            // following that showed the top screen first and then switched.
            want = true;
            hold = 1;
        }
        else if (fieldNow && !topBlank)
        {
            // Back in the overworld: the application that was open is over, even though
            // its code ran a few frames ago.
            want = false;
            hold = 1;
        }
        else if (topBlank)
        {
            if (fieldNow)
            {
                // Overworld fade or a cave load: the top screen is one colour for a while.
                // Stay on the world. Treating that darkness as an application left Dark Cave
                // on the touch screen (GitHub #5).
                want = false;
                hold = 1;
            }
            else
            {
                // A top screen of one colour is also what a flash or fade looks like for a
                // moment, so this has to last before the bottom screen is shown instead.
                want = true;
                hold = 45;
            }
        }
        else if (isBotBlank())
            want = false;
        else
        {
            want = false;
            for (const RcApp* app : bottomApps)
                if (rc_ran_recently(app->section, app->execAddr, 6)) want = true;
        }
        if (want == wantBottom)
        {
            pending = 0;
            return;
        }
        // Require the new state to hold briefly so transitions do not flicker.
        if (++pending >= hold)
        {
            wantBottom = want;
            manualFlip = false;
            pending = 0;
        }
    }

    bool Swapped() const
    {
        bool base = mode == 0 ? wantBottom : mode == 2;
        return base != manualFlip;
    }
};

// Software version of what the window shows, for screenshots.
static void Compose(const Layout& layout, int w, int h, const u32* top, const u32* bot, std::vector<uint32_t>& out)
{
    out.assign((size_t)w * h, 0);
    SDL_Rect rects[2];
    LayoutRects(layout, w, h, rects);
    int first = LayoutDrawFirst(layout);
    for (int n = 0; n < 2; n++)
    {
        int i = n == 0 ? first : 1 - first;
        const SDL_Rect& r = rects[i];
        const u32* src = i == 0 ? top : bot;
        if (r.w <= 0 || r.h <= 0) continue;
        for (int y = 0; y < r.h; y++)
        {
            int dy = r.y + y;
            if (dy < 0 || dy >= h) continue;
            const u32* row = src + (y * 192 / r.h) * 256;
            for (int x = 0; x < r.w; x++)
            {
                int dx = r.x + x;
                if (dx >= 0 && dx < w) out[(size_t)dy * w + dx] = row[x * 256 / r.w];
            }
        }
    }
}

// DS buttons from the keyboard (the keys in CONTROLS, Controls::DefaultKey to start with).
static uint32_t KeyboardKeys(const Controls::Bindings& b)
{
    const Uint8* st = SDL_GetKeyboardState(nullptr);
    static const int ds[12] = { KEY_A, KEY_B, KEY_X, KEY_Y, KEY_L, KEY_R, KEY_START, KEY_SELECT,
                                KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT }; // (Controls::A to RIGHT)
    uint32_t k = 0;
    for (int a = Controls::A; a <= Controls::RIGHT; a++)
        if (st[b.Key(a)]) k |= 1 << ds[a];
    // (Backspace is SELECT too, unless it was given to something.)
    if (st[SDL_SCANCODE_BACKSPACE] && b.ActionOfKey(SDL_SCANCODE_BACKSPACE) < 0) k |= 1 << KEY_SELECT;
    return k;
}

// The controllers in use: all of them at once, as which one is first is not to be relied on
// (Windows often lists a virtual or idle one first: Steam's, DS4Windows', a wheel's). Those
// SDL knows the layout of are game controllers; any other joystick (a generic USB pad) is
// read with the usual layout: the first buttons as A B X Y, L R, Select Start, the hat and
// the first two axes as the D-pad and the left stick.
struct Pads
{
    std::vector<SDL_GameController*> controllers;
    std::vector<SDL_Joystick*> joysticks;
    // Per joystick, whether its first two axes rest in the middle (1), not (2) or not known
    // yet (0, until half a second after it was opened, when its state has surely arrived):
    // some keyboards, mice and wheels report themselves as joysticks with an axis resting at
    // an end, which would walk the player on its own. And when it was opened.
    std::vector<int> axesUsable;
    std::vector<Uint32> openedAt;

    bool Has(SDL_JoystickID id) const
    {
        for (SDL_GameController* c : controllers)
            if (SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(c)) == id) return true;
        for (SDL_Joystick* j : joysticks)
            if (SDL_JoystickInstanceID(j) == id) return true;
        return false;
    }
    bool Empty() const { return controllers.empty() && joysticks.empty(); }
    // The controller used last (a button pressed or a stick pushed on it: ReadPad), else the first:
    // the one CONTROLS names the buttons of and draws.
    size_t lastUsed = 0;
    SDL_GameController* Current() const
    {
        if (controllers.empty()) return nullptr;
        return controllers[lastUsed < controllers.size() ? lastUsed : 0];
    }

    // Opens the device at `index` unless already open; its name, or null.
    const char* Open(int index)
    {
        if (getenv("SSR_NO_PAD") || Has(SDL_JoystickGetDeviceInstanceID(index))) return nullptr; // tests must not hear a real controller
        if (SDL_IsGameController(index))
        {
            SDL_GameController* c = SDL_GameControllerOpen(index);
            if (!c)
            {
                fprintf(stderr, "controller %d could not be opened: %s\n", index, SDL_GetError());
                return nullptr;
            }
            controllers.push_back(c);
            const char* name = SDL_GameControllerName(c);
            fprintf(stderr, "controller: %s\n", name ? name : "?");
            return name ? name : "";
        }
#ifdef SSR_PHONE
        // Android reports some of a device's own keys as a joystick (and iOS its motion sensor),
        // and using one hides the on-screen controls.
        return nullptr;
#endif
        SDL_Joystick* j = SDL_JoystickOpen(index);
        if (!j)
        {
            fprintf(stderr, "joystick %d could not be opened: %s\n", index, SDL_GetError());
            return nullptr;
        }
        // Not one without buttons (an accelerometer, a wheel's pedals alone).
        if (SDL_JoystickNumButtons(j) < 2)
        {
            SDL_JoystickClose(j);
            return nullptr;
        }
        joysticks.push_back(j);
        axesUsable.push_back(SDL_JoystickNumAxes(j) >= 2 ? 0 : 2);
        openedAt.push_back(SDL_GetTicks());
        const char* name = SDL_JoystickName(j);
        fprintf(stderr, "joystick without a known layout: %s (%d buttons, %d axes, %d hats)\n", name ? name : "?",
            SDL_JoystickNumButtons(j), SDL_JoystickNumAxes(j), SDL_JoystickNumHats(j));
        return name ? name : "";
    }

    // Closes the device with instance `id`; whether it was open.
    bool Close(SDL_JoystickID id)
    {
        for (size_t i = 0; i < controllers.size(); i++)
            if (SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controllers[i])) == id)
            {
                SDL_GameControllerClose(controllers[i]);
                controllers.erase(controllers.begin() + i);
                return true;
            }
        for (size_t i = 0; i < joysticks.size(); i++)
            if (SDL_JoystickInstanceID(joysticks[i]) == id)
            {
                SDL_JoystickClose(joysticks[i]);
                joysticks.erase(joysticks.begin() + i);
                axesUsable.erase(axesUsable.begin() + i);
                openedAt.erase(openedAt.begin() + i);
                return true;
            }
        return false;
    }
};

static PadState ReadPad(Pads& pads)
{
    PadState st;
    // Each button pressed on any of them; each stick as far as on the one pushed furthest.
    auto merge = [](float& to, float v) { if (fabsf(v) > fabsf(to)) to = v; };
    for (size_t padIndex = 0; padIndex < pads.controllers.size(); padIndex++)
    {
        SDL_GameController* pad = pads.controllers[padIndex];
        // (The one in the player's hands: any button down or stick pushed well over.)
        bool used = false;
        for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX && !used; b++) used = SDL_GameControllerGetButton(pad, (SDL_GameControllerButton)b) != 0;
        for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX && !used; a++) used = abs(SDL_GameControllerGetAxis(pad, (SDL_GameControllerAxis)a)) > 20000;
        if (used) pads.lastUsed = padIndex;
        for (int i = 0; i < PAD_COUNT; i++)
        {
            int from = i;
#ifdef __SWITCH__
            // SDL on the Switch maps its own controllers by Xbox positions: its "A" is the
            // bottom button, which the Switch labels B (and its "X" the left one, labelled Y).
            // Everything here takes PAD_A to be the button printed A, so the pairs are swapped back.
            static const int labelled[] = { SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_A,
                                            SDL_CONTROLLER_BUTTON_Y, SDL_CONTROLLER_BUTTON_X };
            if (i <= PAD_Y) from = labelled[i];
#endif
            st.btn[i] |= SDL_GameControllerGetButton(pad, (SDL_GameControllerButton)from) != 0;
        }
        auto axis = [&](SDL_GameControllerAxis a) { return SDL_GameControllerGetAxis(pad, a) / 32767.0f; };
        merge(st.lx, axis(SDL_CONTROLLER_AXIS_LEFTX));
        merge(st.ly, axis(SDL_CONTROLLER_AXIS_LEFTY));
        merge(st.rx, axis(SDL_CONTROLLER_AXIS_RIGHTX));
        merge(st.ry, axis(SDL_CONTROLLER_AXIS_RIGHTY));
        merge(st.lt, axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT));
        merge(st.rt, axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
    }
    for (size_t k = 0; k < pads.joysticks.size(); k++)
    {
        SDL_Joystick* j = pads.joysticks[k];
        for (int i = 0; i < SDL_JoystickNumButtons(j); i++)
            if (const int in = Controls::JoyButtonInput(i); in >= 0) st.btn[in] |= SDL_JoystickGetButton(j, i) != 0;
        if (SDL_JoystickNumHats(j) > 0)
        {
            const Uint8 h = SDL_JoystickGetHat(j, 0);
            st.btn[PAD_UP] |= (h & SDL_HAT_UP) != 0;
            st.btn[PAD_DOWN] |= (h & SDL_HAT_DOWN) != 0;
            st.btn[PAD_LEFT] |= (h & SDL_HAT_LEFT) != 0;
            st.btn[PAD_RIGHT] |= (h & SDL_HAT_RIGHT) != 0;
        }
        int& usable = pads.axesUsable[k];
        if (usable == 0 && SDL_GetTicks() - pads.openedAt[k] >= 500)
            usable = (abs(SDL_JoystickGetAxis(j, 0)) < 8000 && abs(SDL_JoystickGetAxis(j, 1)) < 8000) ? 1 : 2;
        if (usable == 1)
        {
            merge(st.lx, SDL_JoystickGetAxis(j, 0) / 32767.0f);
            merge(st.ly, SDL_JoystickGetAxis(j, 1) / 32767.0f);
        }
    }
    return st;
}

// The controller as CONTROLS has it: each action's button (Controls::Bindings) pressed puts the
// button that action has as it comes (Controls::DefaultPad) down, so the game, the menus and
// START opening the menu all follow the new layout. A trigger given to a button is pressed past
// half way; FAST FORWARD given to a button holds the right trigger right down. Save state and
// load state are a press, read from the controller itself, so they are not turned into a DS
// button. The left trigger (the touch cursor's press) and the left stick's click (the next
// layout) stay where they are unless an action took them.
static PadState RemapPad(const PadState& p, const Controls::Bindings& b, bool byLabel)
{
    if (!b.PadCustom()) return p;
    auto on = [&](int in) { return in < PAD_COUNT ? p.btn[in] : in == Controls::IN_LT ? p.lt > 0.5f : p.rt > 0.5f; };
    PadState o = p;
    for (bool& x : o.btn) x = false;
    o.rt = 0; // FAST FORWARD sets this; with no button for it, it is not held
    bool used[Controls::IN_COUNT] = {};
    for (int a = 0; a < Controls::COUNT; a++)
    {
        const int in = b.Pad(a, byLabel);
        if (in < 0) continue;
        used[in] = true;
        if (a == Controls::FAST) o.rt = in == Controls::IN_RT ? p.rt : on(in) ? 1.0f : 0.0f;
        else if (a == Controls::SAVE || a == Controls::LOAD) {} // (a press, beside this)
        else
        {
            const int dest = Controls::DefaultPad(a, byLabel);
            if (dest >= 0 && dest < PAD_COUNT) o.btn[dest] |= on(in);
        }
    }
    o.btn[PAD_LS] = !used[Controls::IN_LS] && p.btn[PAD_LS];
    o.lt = used[Controls::IN_LT] ? 0.0f : p.lt;
    return o;
}

// The input first pressed in `now` that was not in `before` (Controls::IN_*), or -1: what is
// pressed for a binding in CONTROLS.
static int NewPadInput(const PadState& now, const PadState& before)
{
    for (int i = 0; i < PAD_COUNT; i++)
        if (now.btn[i] && !before.btn[i]) return i;
    if (now.lt > 0.5f && before.lt <= 0.5f) return Controls::IN_LT;
    if (now.rt > 0.5f && before.rt <= 0.5f) return Controls::IN_RT;
    return -1;
}

// Whether controller input `in` (Controls::IN_*) is held.
static bool InputHeld(const PadState& p, int in)
{
    if (in < 0) return false;
    if (in < PAD_COUNT) return p.btn[in];
    if (in == Controls::IN_LT) return p.lt > 0.5f;
    if (in == Controls::IN_RT) return p.rt > 0.5f;
    return false;
}

// DS buttons from the controller. With byLabel the button printed "A" is A on any pad;
// otherwise the DS diamond is mapped by position (right = A, bottom = B).
static uint32_t PadKeys(const PadState& p, bool byLabel)
{
    uint32_t k = 0;
    if (p.btn[byLabel ? PAD_A : PAD_B]) k |= 1 << KEY_A;
    if (p.btn[byLabel ? PAD_B : PAD_A]) k |= 1 << KEY_B;
#ifdef __vita__
    // PS Vita physical layout: Triangle (PAD_Y, top) = DS X (Menu), Square (PAD_X, left) = DS Y (Item).
    if (p.btn[PAD_Y]) k |= 1 << KEY_X;
    if (p.btn[PAD_X]) k |= 1 << KEY_Y;
#else
    if (p.btn[byLabel ? PAD_X : PAD_Y]) k |= 1 << KEY_X;
    if (p.btn[byLabel ? PAD_Y : PAD_X]) k |= 1 << KEY_Y;
#endif
    if (p.btn[PAD_LB]) k |= 1 << KEY_L;
    if (p.btn[PAD_RB]) k |= 1 << KEY_R;
    if (p.btn[PAD_START]) k |= 1 << KEY_START;
    if (p.btn[PAD_BACK]) k |= 1 << KEY_SELECT;
    if (p.btn[PAD_UP] || p.ly < -0.5f) k |= 1 << KEY_UP;
    if (p.btn[PAD_DOWN] || p.ly > 0.5f) k |= 1 << KEY_DOWN;
    if (p.btn[PAD_LEFT] || p.lx < -0.5f) k |= 1 << KEY_LEFT;
    if (p.btn[PAD_RIGHT] || p.lx > 0.5f) k |= 1 << KEY_RIGHT;
    return k;
}

// Settings that persist between runs.
struct Settings : OptionalFeatures
{
    std::string layout = "merged";
    int focusMode = 0;
    bool fullscreen = false;
    bool smooth = false;
    bool wide = true;   // widescreen 3D overworld
    // Black, White, Black 2 and White 2: more of the map loaded around the player, so the wide
    // view does not run out of land at its sides (frontend/bw2map.h). Read when the game starts.
    bool wideMap = true;
    int wideLines = 720; // height the widescreen 3D is drawn at, at most
    // Fewer of those lines while the drawing cannot keep up: off unless turned on (LOWER DETAIL /
    // RES WHEN BUSY). Kept as busy_detail: the auto_detail an older version saved was on by default.
    bool autoDetail = false;
    bool byLabel = true;
    bool fps60 = true;
    // Right stick as a touch cursor, left trigger as the press (the right one fast forwards),
    // and the stick clicks that switch screens. Off unless asked for: brushing the stick put
    // the bottom screen up.
    bool padTouch = false;
    bool showFps = false; // frames shown per second, in a corner
    // A controller's START (+ on the Switch) opens the pause menu instead of being the DS's
    // START, which the games hardly use (START BUTTON: PAUSE MENU or DS START). On a PC it is
    // the DS's: its controllers have a Guide button for the menu, as well as START and BACK
    // together, and players took START opening the menu for a fault (GitHub #21). The Switch
    // has no button of its own for it (HOME is the system's), and a phone has its MENU button.
#if defined(__SWITCH__) || defined(SSR_PHONE)
    bool startMenu = true;
#else
    bool startMenu = Controls::SteamDeck();
#endif
    // While fast forwarding, the widescreen world at no more than 360 lines (more frames a
    // second, so a faster fast forward where drawing it is the limit). Off on a PC (the PC
    // defaults below), where it is a setting: FAST FORWARD LOW RES.
    bool ffLowRes = true;
    int fastSpeed = 4, slowDivisor = 1, rewindMb = 0;
    bool smartFast = false, turboA = false;
#ifdef __vita__
    bool fastButtonToggle = true;
#else
    bool fastButtonToggle = false;
#endif
    bool fastLock = false; // pause-menu FAST FORWARD, retained for the next launch
    int screenFilter=0;
    bool companionOverlay=false,partyHud=false;
    // STATUS BAR: a slim strip at the top while you play: the area, Poke Balls, the time, the battery.
    bool statusBar=false;
    // VOLUME: the game's sound and music, 0 (off) to 100 in tens.
    int volume = 100;
    // MUSIC and SOUND EFFECTS: each on its own, 0 to 100 in tens (frontend/game_music.h).
    int music = 100, effects = 100;
    // ASPECT RATIO: 0 AUTO (the screen's own shape), 1 16:9, 2 16:10, 3 3:2, 4 4:3.
    int aspect = 0;
    // The ultrawide notice (below, where the view is worked out) has been shown once.
    bool ultraNoticeSeen = false;
    // FAST FORWARD SOUND: off plays silence while fast forwarding (GitHub #45).
    bool ffMute = false;
    // QUIET GAME MUSIC: while the player's own music app plays (now_playing.h), the game's music is off.
    bool musicQuiet = false;
    std::string gbaLcd; // Empty keeps the GBA player's existing LCD preference.
    std::string romsFolder, savesFolder; // Keep launcher paths when in-game settings are saved.
    std::string listColour, listBackground, listLang, listSort; // (GAME LIST: COLOUR, BACKGROUND; LANGUAGE)
    bool cpuBoost = true; // Switch only: the processor's boost mode (see SwitchPlatform)
    bool jit = true;      // Switch, games that are not recompiled: melonDS's JIT (read at start-up)
    bool fastMem = true;  // ... and its fast memory (also read at start-up)
    bool cgearOff = true; // Black 2: answer its C-Gear question on starting (cgear_start=off|ask)
    bool pipeline = true; // Switch: show each frame while the next one is emulated (emuthread.h)
#ifdef __vita__
    bool frameAhead = true; // Pass 28: Vita VSync-native 2-slot ahead queue absorbs 30 Hz heavy/light frames
#else
    bool frameAhead = true; // ... and one frame further ahead, shown at even times (`ahead`)
#endif
    bool displayPacing = true; // Android: pictures follow the screen's refresh ("display_pacing=0" in the settings file: the DS's own clock, as before)
    // The 3D scene drawn by the graphics chip (melonDS/src/GPU3D_GLThread.h). Off unless asked
    // for: on the Switch, turning it on hung the whole console (Oct 24), so there it is only
    // read from ssrecomp.cfg ("gpu3d_test=1"), never offered in the menu or on by default. (The
    // key replaced "gpu3d", which the build that hung saved as 1.)
    bool gpu3d = false;
#if defined(SSR_DEKO3D) || defined(SSR_PC_LAUNCHER)
    bool wideGpu = true;         // the widescreen world drawn by the graphics chip (GPU3D_WideGpu.h)
#else
    bool wideGpu = false;
#endif
    bool ds3dGpu = true;         // with it, the DS-resolution 3D picture too
    // Black and Black 2: how a battle's buttons are shown beside the wide view (BATTLE BUTTONS):
    // 0 CORNER, the touch screen's panel in the lower right corner; 1 STRIP (Black only; CORNER
    // for Black 2), the buttons large in the message box's band; 2 PANEL, the touch screen's
    // panel as tall as the message box (Bw1Layouts::BUTTONS_*).
    int battleButtons = 1;
    // The PC all-games program: the window's size when it last closed (0: 1280x720, a wide view).
    int windowW = 0, windowH = 0;
    Controls::Bindings controls; // CONTROLS (controls.h): map_key_* and map_pad_* lines
    // RETROACHIEVEMENTS (achievements.h): on or off (off to start), and the account's user name
    // and the token the server gave at login (never the password).
    Achievements::Account ra;
    // OTHER VERSION POKEMON (exclusives.h): SoulSilver and HeartGold's wild Pokemon of both
    // versions. Off to start.
    bool bothVersions = false;

    void Load(const std::string& path)
    {
        std::ifstream f(path);
        std::string line;
        while (std::getline(f, line))
        {
            Apply(line);
        }
#ifdef __SWITCH__
        // The Switch's buttons are labelled where the DS's are, so labels and positions are
        // the same thing there (see M_BUTTONS).
        byLabel = true;
#endif
    }

    // One "key=value" line of the settings file.
    void Apply(const std::string& line)
    {
        {
            size_t eq = line.find('=');
            if (eq == std::string::npos) return;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            // A file saved with Windows line endings (or edited in Notepad) leaves a "\r" on every value.
            while (!v.empty() && (v.back() == '\r' || v.back() == '\n')) v.pop_back();
            if (controls.Apply(k, v) || ApplyExtra(k,v)) return;
            // "view" replaced the older "layout" key when the merged view became the default.
            if (k == "view") layout = v;
            else if (k == "large_screen") focusMode = v == "top" ? 1 : v == "bottom" ? 2 : 0;
            else if (k == "fullscreen") fullscreen = v == "1";
            else if (k == "smooth") smooth = v == "1";
            else if (k == "gba_lcd") gbaLcd = v == "0" || v == "1" || v == "auto" ? v : "";
            else if (k == "wide") wide = v == "1";
            else if (k == "wide_map") wideMap = v == "1";
            else if (k == "wide_lines") wideLines = std::clamp(atoi(v.c_str()), 192, 2160);
            else if (k == "busy_detail") autoDetail = v == "1";
            else if (k == "buttons") byLabel = v != "positions";
            else if (k == "fps60") fps60 = v == "1";
            else if (k == "pad_touch") padTouch = v == "1";
            else if (k == "show_fps") showFps = v == "1";
            else if (k == "volume") volume = std::clamp(atoi(v.c_str()) / 10 * 10, 0, 100);
            else if (k == "music") music = std::clamp(atoi(v.c_str()) / 10 * 10, 0, 100);
            else if (k == "effects") effects = std::clamp(atoi(v.c_str()) / 10 * 10, 0, 100);
            else if (k == "ultrawide_notice") ultraNoticeSeen = v == "1";
            else if (k == "aspect") aspect = v == "16:9" ? 1 : v == "16:10" ? 2 : v == "3:2" ? 3 : v == "4:3" ? 4 : 0;
            else if (k == "ff_mute") ffMute = v == "1";
            else if (k == "music_quiet") musicQuiet = v == "1";
            // (The game list's look, GAME LIST: kept here so saving does not drop them; COLOUR is the
            // pause menu's colour too.)
            else if (k == "list_colour") { listColour = v; Menu::Accent = AccentNamed(v); }
            else if (k == "list_background") listBackground = v;
            else if (k == "list_sort") listSort = v;
            else if (k == "roms_folder") romsFolder = v;
            else if (k == "saves_folder") savesFolder = v;
            else if (k == "list_lang" || k == "language") { listLang = v; UiLang::Set(v); }
            else if (k == "ff_low_res") ffLowRes = v == "1";
            else if (k == "fast_button") fastButtonToggle = v == "toggle";
            else if (k == "fast_lock") fastLock = v == "1";
            else if (k == "fast_speed") fastSpeed = std::clamp(atoi(v.c_str()), 2,
#ifdef __vita__
                4
#else
                8
#endif
            );
            else if (k == "slow_divisor") slowDivisor = v=="4"?4:v=="2"?2:1;
#ifdef __vita__
            else if (k == "rewind_mb") rewindMb = 0; // Disabled on Vita (avoids 64-128 MB heap OOM & 1 Hz savestate stutters)
#else
            else if (k == "rewind_mb") rewindMb = v=="128"?128:v=="64"?64:0;
#endif
            else if (k == "companion_overlay") companionOverlay=v=="1";
            else if (k == "party_hud") partyHud=v=="1";
            else if (k == "status_bar") statusBar=v=="1";
            else if (k == "screen_filter") screenFilter=std::clamp(atoi(v.c_str()),0,2);
            else if (k == "smart_fast") smartFast = v=="1";
            else if (k == "turbo_a") turboA = v=="1";
            else if (k == "start_button") startMenu = v != "ds";
            else if (k == "cpu_boost") cpuBoost = v == "1";
            else if (k == "jit") jit = v == "1";
            else if (k == "fastmem") fastMem = v == "1";
            else if (k == "cgear_start") cgearOff = v != "ask";
            else if (k == "pipeline") pipeline = v != "0";
            else if (k == "frame_ahead") frameAhead = v != "0";
            else if (k == "display_pacing") displayPacing = v != "0";
            else if (k == "gpu3d_test") gpu3d = v == "1";
            else if (k == "wide_gpu") wideGpu = v == "1";
            else if (k == "ds3d_gpu") ds3dGpu = v != "0";
            else if (k == "ra") ra.on = v == "1";
            else if (k == "both_versions") bothVersions = v == "1";
            else if (k == "ra_user") ra.user = v;
            else if (k == "ra_token") ra.token = v;
            else if (k == "battle_buttons") battleButtons = v == "corner" ? 0 : v == "panel" ? 2 : 1;
            else if (k == "window")
            {
                const size_t x = v.find('x');
                if (x != std::string::npos)
                {
                    windowW = std::clamp(atoi(v.c_str()), 0, 16384);
                    windowH = std::clamp(atoi(v.c_str() + x + 1), 0, 16384);
                }
            }
        }
    }

    bool readOnly = false; // a test run's own settings (--set): the file is left as it was

    void Save(const std::string& path) const
    {
        if (readOnly) return;
        std::ofstream f(path);
        Write(f);
    }
    // The settings file's text (Save; and to tell whether anything changed since it was written).
    void Write(std::ostream& f) const
    {
        f << "view=" << layout << "\n";
        f << "large_screen=" << (focusMode == 1 ? "top" : focusMode == 2 ? "bottom" : "auto") << "\n";
#ifndef __vita__
        f << "fullscreen=" << (fullscreen ? 1 : 0) << "\n";
#endif
        f << "smooth=" << (smooth ? 1 : 0) << "\n";
        f << "wide=" << (wide ? 1 : 0) << "\n";
        f << "wide_map=" << (wideMap ? 1 : 0) << "\n";
        f << "wide_lines=" << wideLines << "\n";
        f << "busy_detail=" << (autoDetail ? 1 : 0) << "\n";
        f << "buttons=" << (byLabel ? "labels" : "positions") << "\n";
        f << "fps60=" << (fps60 ? 1 : 0) << "\n";
#ifndef __vita__
        f << "pad_touch=" << (padTouch ? 1 : 0) << "\n";
#endif
        f << "show_fps=" << (showFps ? 1 : 0) << "\n";
        f << "ff_low_res=" << (ffLowRes ? 1 : 0) << "\n";
        f << "fast_button=" << (fastButtonToggle ? "toggle" : "hold") << "\n";
        f << "fast_lock=" << (fastLock ? 1 : 0) << "\n";
        f << "fast_speed=" << fastSpeed << "\n";
        f << "slow_divisor=" << slowDivisor << "\n";
#ifndef __vita__
        f << "rewind_mb=" << rewindMb << "\n";
#endif
        f << "companion_overlay=" << companionOverlay << "\n";
        f << "party_hud=" << partyHud << "\n";
        f << "status_bar=" << statusBar << "\n";
        f << "screen_filter=" << screenFilter << "\n";
        if (!gbaLcd.empty()) f << "gba_lcd=" << gbaLcd << "\n";
        SaveExtras(f);
        f << "smart_fast=" << smartFast << "\n";
        f << "turbo_a=" << turboA << "\n";
        f << "volume=" << volume << "\n";
        f << "music=" << music << "\n";
        f << "effects=" << effects << "\n";
#ifndef __vita__
        f << "ultrawide_notice=" << (ultraNoticeSeen ? 1 : 0) << "\n";
        f << "aspect=" << (aspect == 1 ? "16:9" : aspect == 2 ? "16:10" : aspect == 3 ? "3:2" : aspect == 4 ? "4:3" : "auto") << "\n";
#endif
        f << "ff_mute=" << (ffMute ? 1 : 0) << "\n";
#ifndef __vita__
        f << "music_quiet=" << (musicQuiet ? 1 : 0) << "\n";
        if (!listColour.empty()) f << "list_colour=" << listColour << "\n";
        if (!listSort.empty()) f << "list_sort=" << listSort << "\n";
        if (!romsFolder.empty()) f << "roms_folder=" << romsFolder << "\n";
        if (!savesFolder.empty()) f << "saves_folder=" << savesFolder << "\n";
        if (!listBackground.empty()) f << "list_background=" << listBackground << "\n";
        if (!listLang.empty()) f << "list_lang=" << listLang << "\n";
#endif
        f << "start_button=" << (startMenu ? "menu" : "ds") << "\n";
        f << "battle_buttons=" << (battleButtons == 0 ? "corner" : battleButtons == 2 ? "panel" : "strip") << "\n";
        controls.Save(f);
        f << "both_versions=" << (bothVersions ? 1 : 0) << "\n";
        f << "ra=" << (ra.on ? 1 : 0) << "\n";
        if (!ra.user.empty()) f << "ra_user=" << ra.user << "\n";
        if (!ra.token.empty()) f << "ra_token=" << ra.token << "\n";
#ifdef SSR_PC_LAUNCHER
        if (windowW > 0 && windowH > 0) f << "window=" << windowW << "x" << windowH << "\n";
#endif
#ifdef SSR_GPU3D
        f << "gpu3d_test=" << (gpu3d ? 1 : 0) << "\n";
        f << "wide_gpu=" << (wideGpu ? 1 : 0) << "\n";
        f << "ds3d_gpu=" << (ds3dGpu ? 1 : 0) << "\n";
#endif
#ifdef __SWITCH__
        f << "cpu_boost=" << (cpuBoost ? 1 : 0) << "\n";
        f << "jit=" << (jit ? 1 : 0) << "\n";
        f << "fastmem=" << (fastMem ? 1 : 0) << "\n";
        f << "cgear_start=" << (cgearOff ? "off" : "ask") << "\n";
        f << "pipeline=" << (pipeline ? 1 : 0) << "\n";
        f << "frame_ahead=" << (frameAhead ? 1 : 0) << "\n";
        if (!displayPacing) f << "display_pacing=0\n"; // (kept only when turned off by hand)
#endif
    }
};

static const char* LayoutName(LayoutMode m)
{
    switch (m)
    {
    case LayoutMode::Merged: return "merged";
    case LayoutMode::Hybrid: return "hybrid";
    case LayoutMode::Side: return "side";
    case LayoutMode::Vertical: return "vertical";
    case LayoutMode::Top: return "top";
    default: return "bottom";
    }
}

// The phone's or a real keyboard for typing (SEARCH, RetroAchievements' log in), as well as the
// menu's own keys. Not on the Switch: its system keyboard brought the whole console down there (a
// fatal error in its controller service, hid, 2001-0132, seen with sys-botbase running; other
// homebrew's keyboard too), so there the menu's own keyboard is the only one.
static void StartTyping(const char* guide = "", bool password = false)
{
    (void)guide; (void)password;
#if !defined(__SWITCH__) && !defined(__vita__)
    SDL_StartTextInput();
#endif
}
static void SearchTyping(const char* guide) { StartTyping(guide); }

// Draws the overlay canvas over an ARGB image of the same size.
static void BlendCanvas(const Canvas& c, std::vector<uint32_t>& img, int width, int height)
{
    // A differently sized export omits the window-sized overlay rather than changing its row stride.
    if (width <= 0 || height <= 0 || c.w != width || c.h != height ||
        img.size() != (size_t)width * height || c.px.size() != img.size()) return;
    for (size_t i = 0; i < img.size(); i++)
    {
        uint32_t o = c.px[i];
        uint32_t a = o >> 24;
        if (!a) continue;
        if (a == 255)
        {
            img[i] = o;
            continue;
        }
        uint32_t d = img[i];
        uint32_t r = (((o >> 16) & 0xFF) * a + ((d >> 16) & 0xFF) * (255 - a)) / 255;
        uint32_t g = (((o >> 8) & 0xFF) * a + ((d >> 8) & 0xFF) * (255 - a)) / 255;
        uint32_t b2 = ((o & 0xFF) * a + (d & 0xFF) * (255 - a)) / 255;
        img[i] = 0xFF000000 | (r << 16) | (g << 8) | b2;
    }
}

static bool WriteSnapshot(NDS& nds, const std::string& path, uint32_t frame)
{
    Savestate st;
    if (!nds.DoSavestate(&st) || st.Error) return false;
    st.Finish();
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool wrote = fwrite(&frame, 4, 1, f)==1 && fwrite(st.Buffer(), 1, st.Length(), f)==st.Length();
    const bool closed = fclose(f)==0;
    return wrote && closed;
}

// Snapshot file: 4-byte frame number, then the core's savestate.
// *touched is set once the core has started to take the state in: a failure after that
// leaves the console half-loaded (and its save replaced by the state's).
static bool ReadSnapshot(NDS& nds, const std::string& path, uint32_t* frame, bool* touched = nullptr)
{
    if (touched) *touched = false;
    std::vector<uint8_t> blob = ReadFile(path);
    if (blob.size() <= 4) return false;
    Savestate st(blob.data() + 4, (u32)blob.size() - 4, false);
    if (st.Error) return false;
    if (touched) *touched = true;
    if (!nds.DoSavestate(&st) || st.Error) return false;
    if (frame) memcpy(frame, blob.data(), 4);
    rc_reset();
    pk_nds_call_reset();
    return true;
}

int main(int argc, char** argv)
{
    Options opt;
#ifdef __ANDROID__
    // Started from the app icon: the ROM is packed in the APK, the save and the settings
    // go in the app's own storage.
    std::vector<std::string> androidArgs;
    std::vector<char*> androidArgv;
    if (argc < 2)
    {
        const char* dir = SDL_AndroidGetInternalStoragePath();
        // Files the emulator core keeps by relative name go there too.
        if (dir) chdir(dir);
        // Messages go to log.txt (Android drops them otherwise), with the frame timing,
        // for bug reports: in the app's folder on the shared storage
        // (Android/data/io.github.clickingmaster.ssrecomp/files), which a file manager or
        // a PC over USB can open, or else beside the save.
        setenv("SSR_PERF", "1", 0);
#ifndef SSR_PC_LAUNCHER
        const char* ext = SDL_AndroidGetExternalStoragePath();
        if (!ext || !freopen((std::string(ext) + "/log.txt").c_str(), "w", stderr))
            freopen("log.txt", "w", stderr);
        setvbuf(stderr, nullptr, _IOLBF, 0);
        androidArgs = { "ssrecomp", "rom.nds", "--save", std::string(dir ? dir : ".") + "/soulsilver.sav", "--fullscreen" };
        for (auto& a : androidArgs) androidArgv.push_back(a.data());
        argc = (int)androidArgv.size();
        argv = androidArgv.data();
#endif
        // (The all-games app: no ROM inside; the game list (pc_launcher.cpp) finds the
        // player's ROMs and sends the log to game.log in the app's folder.)
    }
#endif
#ifdef __SWITCH__
    // Started from the Homebrew Menu: the ROM, save and settings are in the app's folder
    // on the SD card (sdmc:/switch/ssrecomp), and the log goes there too.
    if (!SwitchPlatform::Start(argc, argv)) return 1;
#elif defined(__vita__)
    // PS Vita homebrew: ROM, save, settings, and game.log live under ux0:data/<PKMNHG|PKMNSS>/.
    if (!VitaPlatform::Start(argc, argv)) return 1;
#endif
#ifdef SSR_PC_LAUNCHER
    // The PC all-games program started without arguments: the game list (pc_launcher.cpp).
    if (!PcLauncher::Start(argc, argv)) return 0;
#endif
    if (!ParseArgs(argc, argv, opt))
    {
        Usage();
        return 2;
    }
    if (opt.jit)
    {
        UseJit = true;
        opt.recomp = false;
    }
#ifdef __SWITCH__
    fprintf(stderr, "[switch] emulation: %s\n", UseJit ? "JIT" : opt.recomp ? "recompiled code" : "interpreter");
#endif
    if (opt.save.empty()) opt.save = opt.rom + ".sav";
#ifdef __SWITCH__
    {
        // A save left aside by FlushSave when the console went off between its two renames.
        const std::string old = opt.save + ".old";
        FILE* f = fopen(opt.save.c_str(), "rb");
        if (f) fclose(f);
        else if (rename(old.c_str(), opt.save.c_str()) == 0) fprintf(stderr, "[switch] save restored from %s\n", old.c_str());
    }
#endif

#ifdef __vita__
    VitaEarlySplash vitaSplash;
    if (!opt.headless)
    {
        vitaSplash.Init();
        vitaSplash.Draw("READING GAME CARD...", 8);
    }
    size_t romSize = 0;
    auto ownedRom = ReadFileOwned(opt.rom, romSize, opt.headless ? nullptr : &vitaSplash);
    if (!opt.headless)
    {
        vitaSplash.LoadRomIcon(ownedRom.get(), romSize);
#ifdef VITA_GAME_PT
        vitaSplash.Draw("LOADING SINNOH DATA...", 28);
#elif defined(VITA_GAME_SGP)
        vitaSplash.Draw("LOADING SACRED GOLD+ DATA...", 28);
#else
        vitaSplash.Draw("LOADING JOHTO DATA...", 28);
#endif
    }
    FuncWatch::RomPath = opt.rom;
    const uint8_t* romPtr = ownedRom.get();
    const bool soulSilverRom = romPtr && romSize > 0x10 && (IsGame(std::string((const char*)&romPtr[0x0C], 4), "IPGE") || IsGame(std::string((const char*)&romPtr[0x0C], 4), "IPKE"));
    if (!ownedRom || romSize == 0)
    {
        fprintf(stderr, "cannot read ROM: %s\n", opt.rom.c_str());
        return 1;
    }

#ifndef __vita__
    if (const char* problem = RegionalProfiles::Check(romPtr, romSize))
    {
        if (!opt.romHack)
        {
            fprintf(stderr,"[regional] %s ROM unchanged; no save was loaded.\n",problem);
            return 1;
        }
        opt.recomp = false;
        fprintf(stderr,"[regional] ROM hack: %s Continuing with normal emulation.\n",problem);
    }
#endif

    std::string cloudNote;
    const std::string playDir = [&]() {
        const std::string& at = opt.config.empty() ? opt.save : opt.config;
        const size_t cs = at.find_last_of("/\\");
        return cs == std::string::npos ? std::string(".") : at.substr(0, cs);
    }();
    const bool countPlay = !opt.noSave && !opt.headless && !opt.lockstep;
    if (!opt.noSave && !opt.headless && !opt.lockstep)
    {
        const std::string& at = opt.config.empty() ? opt.save : opt.config;
        const size_t cs = at.find_last_of("/\\");
        cloudNote = CloudAuto::Start(cs == std::string::npos ? std::string(".") : at.substr(0, cs), opt.save);
    }
    std::vector<uint8_t> sav = ReadFile(opt.save);
    NormalizeSaveBuffer(sav, opt.save);
    fprintf(stderr, "ROM %s: %lu bytes; save %s: %lu bytes\n", opt.rom.c_str(), (unsigned long)romSize, opt.save.c_str(), (unsigned long)sav.size());
    if (!opt.noSave && sav.empty())
    {
        std::error_code ec;
        const auto size = std::filesystem::file_size(std::filesystem::u8path(opt.save), ec);
        if (!ec && size > 0)
        {
            char msg[1024];
            snprintf(msg, sizeof msg, "The save %s (%llu bytes) cannot be read, so the game was not started: a new game would write over it. Check the file's permissions.", opt.save.c_str(), (unsigned long long)size);
            fprintf(stderr, "%s\n", msg);
            if (!opt.headless && !opt.testRun) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Save could not be read", msg, nullptr);
            return 1;
        }
    }
    if (!opt.headless && !opt.lockstep && Achievements::Available())
    {
        std::ifstream f(opt.config);
        std::string line;
        while (std::getline(f, line))
            if (line == "ra=1" || line == "ra=1\r") AchievementsOn = true;
    }
    if (const char* e = getenv("SSR_FIRMWARE")) Host::FirmwarePath = e;
    else if (!opt.noSave && !opt.headless)
    {
        const size_t fwSlash = opt.save.find_last_of("/\\");
        Host::FirmwarePath = (fwSlash == std::string::npos ? std::string(".") : opt.save.substr(0, fwSlash)) + "/firmware.bin";
    }
    const std::string gameCode = romSize >= 0x200 ? std::string((const char*)&romPtr[0x0C], 4) : std::string();
    const int companionRevision = romSize > 0x1E ? romPtr[0x1E] : -1;
    const Companion::Profile companionProfile = Companion::ProfileFor(gameCode, companionRevision);
    const bool largeMainRAM = !AchievementsOn && Bw2Map::WantsLargeRAM(romPtr, romSize);
    std::string romFingerprint;

    auto nds = MakeConsoleOwned(std::move(ownedRom), romSize, largeMainRAM, sav, opt.headless);
    if (!nds) return 1;
    rc_vita_verify_offsets(&nds->ARM9);
    if (!opt.headless) vitaSplash.Draw("PREPARING WORLD...", 44);
    fprintf(stderr, "[vita] MakeConsole done\n"); fflush(stderr);
    const u8* cartRom = nds->GetNDSCart() ? nds->GetNDSCart()->GetROM() : nullptr;
    const u32 cartLen = nds->GetNDSCart() ? nds->GetNDSCart()->GetROMLength() : 0;

    Cheats::List cheats;
    if (!opt.lockstep && cartRom && cartLen >= 0x200)
    {
        cheats.Load(Cheats::FolderFor(opt.save), gameCode, cartRom, opt.rom, opt.romHack);
        cheats.Apply(nds->AREngine);
        fprintf(stderr, "[cheats] %lu for %s in %s, %d on, %lu folders\n", (unsigned long)cheats.items.size(), gameCode.c_str(), cheats.folder.c_str(), cheats.On(), (unsigned long)cheats.folders.size());
        for (const std::string& src : cheats.sources) fprintf(stderr, "[cheats]   from %s\n", src.c_str());
    }
    nds->ARM9.RecompEnable = opt.recomp;
    std::unique_ptr<NDS> ref;
    Companion::Metadata companionMetadata;
    if (cartRom && cartLen > 0)
        companionMetadata.Load(Companion::RomView(cartRom, cartLen), gameCode, companionProfile);
    fprintf(stderr, "[vita] companion metadata loaded\n"); fflush(stderr);
    if (!opt.headless) vitaSplash.Draw("STARTING ADVENTURE...", 52);
    // (Keep vitaSplash alive until the first non-blank DS frame replaces the boot white screen.)
#else
    std::vector<uint8_t> rom = ReadFile(opt.rom);
    FuncWatch::RomPath = opt.rom; // (for a function table that reads its first bytes from it)
    // Pokemon SoulSilver (US): its new game's first menu is skipped (see where keys are sent).
    // (HeartGold too: the same game where it matters here.)
    const bool soulSilverRom = rom.size() > 0x10 && (IsGame(std::string((const char*)&rom[0x0C], 4), "IPGE") || IsGame(std::string((const char*)&rom[0x0C], 4), "IPKE"));
    if (rom.empty())
    {
        fprintf(stderr, "cannot read ROM: %s\n", opt.rom.c_str());
        return 1;
    }

    // Clean regional releases must match their validated profile. Recognised ROM hacks
    // deliberately change its bytes, revision or size; they use normal emulation instead.
    if (const char* problem = RegionalProfiles::Check(rom.data(),rom.size()))
    {
        if (!opt.romHack)
        {
            fprintf(stderr,"[regional] %s ROM unchanged; no save was loaded.\n",problem);
            return 1;
        }
        opt.recomp = false;
        fprintf(stderr,"[regional] ROM hack: %s Continuing with normal emulation.\n",problem);
    }

    // CLOUD SAVES (cloud_autosync.h): a newer save in the cloud comes down before the game reads it.
    std::string cloudNote;
    const std::string playDir = [&]() {
        const std::string& at = opt.config.empty() ? opt.save : opt.config;
        const size_t cs = at.find_last_of("/\\");
        return cs == std::string::npos ? std::string(".") : at.substr(0, cs);
    }();
    const bool countPlay = !opt.noSave && !opt.headless && !opt.lockstep;
    if (!opt.noSave && !opt.headless && !opt.lockstep)
    {
        const std::string& at = opt.config.empty() ? opt.save : opt.config;
        const size_t cs = at.find_last_of("/\\");
        cloudNote = CloudAuto::Start(cs == std::string::npos ? std::string(".") : at.substr(0, cs), opt.save);
    }
    std::vector<uint8_t> sav = ReadFile(opt.save);
    NormalizeSaveBuffer(sav, opt.save);
    fprintf(stderr, "ROM %s: %lu bytes; save %s: %lu bytes\n", opt.rom.c_str(), (unsigned long)rom.size(), opt.save.c_str(), (unsigned long)sav.size());
    // A save that is there but cannot be read (permissions, a failing drive) is not an empty one:
    // starting fresh would write over it at the first in-game save, and the backup at start
    // could not copy it either.
    if (!opt.noSave && sav.empty())
    {
        std::error_code ec;
        const auto size = std::filesystem::file_size(std::filesystem::u8path(opt.save), ec);
        if (!ec && size > 0)
        {
            char msg[1024];
            snprintf(msg, sizeof msg, "The save %s (%llu bytes) cannot be read, so the game was not started: a new game would write over it. Check the file's permissions.", opt.save.c_str(), (unsigned long long)size);
            fprintf(stderr, "%s\n", msg);
            if (!opt.headless && !opt.testRun) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Save could not be read", msg, nullptr);
            return 1;
        }
    }
    // (RETROACHIEVEMENTS from the settings file now: the console is made differently with it on.)
    if (!opt.headless && !opt.lockstep && Achievements::Available())
    {
        std::ifstream f(opt.config);
        std::string line;
        while (std::getline(f, line))
            if (line == "ra=1" || line == "ra=1\r") AchievementsOn = true;
    }
    // The DS firmware (the console's own settings: the Nintendo Wi-Fi Connection setup, its DNS
    // among them) in firmware.bin beside the saves, one for all the games as on a DS. Before,
    // every start made fresh firmware and those settings were lost (GitHub #39). Not in tests,
    // unless SSR_FIRMWARE names a file.
    if (const char* e = getenv("SSR_FIRMWARE")) Host::FirmwarePath = e;
    else if (!opt.noSave && !opt.headless)
    {
        const size_t fwSlash = opt.save.find_last_of("/\\");
        Host::FirmwarePath = (fwSlash == std::string::npos ? std::string(".") : opt.save.substr(0, fwSlash)) + "/firmware.bin";
    }
    auto nds = MakeConsole(rom, sav, opt.headless);
    if (!nds) return 1;
    // Cheats (cheats.h): from the cheats folder beside the saves, the ones that are on running
    // from the start. (Not in a lockstep test, which compares two runs of the game as it is.)
    Cheats::List cheats;
    const std::string gameCode = rom.size() >= 0x200 ? std::string((const char*)&rom[0x0C], 4) : std::string();
    if (!opt.lockstep && rom.size() >= 0x200)
    {
        cheats.Load(Cheats::FolderFor(opt.save), gameCode, rom.data(), opt.rom, opt.romHack);
        cheats.Apply(nds->AREngine);
        fprintf(stderr, "[cheats] %lu for %s in %s, %d on, %lu folders\n", (unsigned long)cheats.items.size(), gameCode.c_str(), cheats.folder.c_str(), cheats.On(), (unsigned long)cheats.folders.size());
        for (const std::string& src : cheats.sources) fprintf(stderr, "[cheats]   from %s\n", src.c_str());
    }
#ifdef __SWITCH__
    if (UseJit) fprintf(stderr, "[switch] fast memory: %s\n", UseFastMem ? "on" : "off");
#endif
    nds->ARM9.RecompEnable = opt.recomp;

    // Lockstep: a second console on the plain interpreter runs each frame first and
    // records the CPU state after every instruction; the recompiled console must match.
    std::unique_ptr<NDS> ref;
    if (opt.lockstep)
    {
        ref = MakeConsole(rom, sav, true);
        if (!ref) return 1;
        nds->ARM9.RecompEnable = true;
        rc_single = true;
        ref->ARM9.TraceHook = TraceRecord;
        nds->ARM9.TraceHook = TraceCompare;
    }
    // (RETROACHIEVEMENTS finds the game's set by the ROM's fingerprint: taken while the ROM is here.)
    std::string romFingerprint = !opt.headless && !opt.lockstep ? Achievements::Fingerprint(rom) : std::string();
    // The cartridge has its own copy now; Black 2's ROM is about 300 MB, which counts on the Switch.
    const int companionRevision=rom.size()>0x1E?rom[0x1E]:-1;
    const Companion::Profile companionProfile=Companion::ProfileFor(gameCode,companionRevision);
    Companion::Metadata companionMetadata;
    companionMetadata.Load(rom,gameCode,companionProfile);
    rom.clear();
    rom.shrink_to_fit();
#endif

    std::vector<ScriptEvent> script;
    if (!opt.script.empty()) script = LoadScript(opt.script);

    // Function tracing: a probe on every known function.
    std::vector<std::pair<int, std::string>> traceProbes;
    // A game that is not recompiled: which of its functions run comes from a table and a hook
    // on the interpreter instead of recompiled-code probes.
    static FuncWatch funcWatch;
    const bool funcWatchOn = (!opt.funcs.empty() && funcWatch.Load(opt.funcs)) ||
        (opt.funcs.empty() && rc_num_apps == 0 && rc_num_focus_syms > 0 &&
         funcWatch.LoadFromRecomp(rc_focus_syms, rc_num_focus_syms, rc_add_probe, rc_probe_last_frame));
    // A SoulSilver build without the recompiled code (tools/soulsilver/tables_only.py) started
    // without --jit or --interp: the interpreter, rather than calling code that is not there.
    if (nds->ARM9.RecompEnable && !ref && rc_num_chunks && !rc_chunks[0].fn)
    {
        fprintf(stderr, "[recomp] this build has no recompiled code: running on the interpreter\n");
        nds->ARM9.RecompEnable = opt.recomp = false;
    }
    // SoulSilver without its recompiled code (--interp, --jit): which of its functions and
    // overlays run, for the layouts, comes from the core's watch instead (runtime/recomp_rt.cpp).
    // With tables that hold no code of the game (tools/soulsilver/tables_only.py), the overlays'
    // code it compares is read from this ROM first, which tells SoulSilver from HeartGold too.
    if (!nds->ARM9.RecompEnable && !funcWatchOn && rc_num_chunks && rc_portable_needed())
    {
        struct PortableRom {
            NdsOverlays overlays;
            std::map<int, std::vector<unsigned char>> images;
            const unsigned char* Read(int id, unsigned* size, unsigned* ram) {
                const auto* ov = overlays.Get((uint32_t)id);
                if (!ov) return nullptr;
                const unsigned base = PortableOverlayBase(id);
                *ram = base ? base : ov->ram;
                if (!base || ov->ram < base) {
                    *ram = ov->ram;
                    *size = (unsigned)ov->data.size();
                    return ov->data.data();
                }
                // Sections may move between languages. Images start at the
                // lowest supported base, just as the address-only watch tables do.
                if (ov->ram - base > 0x400000) return nullptr;
                auto& image = images[id];
                image.assign(std::max<size_t>(PortableOverlaySize(id), ov->ram - base + ov->data.size()), 0);
                std::copy(ov->data.begin(), ov->data.end(), image.begin() + (ov->ram - base));
                *size = (unsigned)image.size();
                return image.data();
            }
        } portableRom;
        char code[4] = {};
        if (FILE* f = fopen(opt.rom.c_str(), "rb"))
        {
            if (fseek(f, 0x0C, SEEK_SET) != 0 || fread(code, 1, 4, f) != 4) memset(code, 0, 4);
            fclose(f);
        }
        if (portableRom.overlays.Open(opt.rom))
            rc_portable_load(code, [](void* user, int id, unsigned* size, unsigned* ram) -> const unsigned char* {
                return static_cast<PortableRom*>(user)->Read(id, size, ram);
            }, &portableRom);
        else
            fprintf(stderr, "[recomp] cannot read the overlays of %s\n", opt.rom.c_str());
    }
    if (!nds->ARM9.RecompEnable && !funcWatchOn && rc_num_chunks) rc_watch_attach(*nds);
    // OTHER VERSION POKEMON: both versions' wild Pokemon tables, from this ROM (exclusives.h).
    static GameMusic gameMusic;
    gameMusic.Attach(*nds);
    static VersionExclusives exclusives;
    if (soulSilverRom && !opt.lockstep && !opt.romHack && rc_num_chunks) exclusives.Init(opt.rom, gameCode, *nds);
    // (Attached once the layouts' functions are known, below.)
    if (!opt.traceFuncsAt.empty() && !funcWatchOn)
    {
        std::ifstream f(opt.symbols);
        std::string sec, name;
        unsigned addr, size;
        while (f >> sec >> std::hex >> addr >> size >> name)
        {
            int p = rc_add_probe(sec.c_str(), addr);
            if (p >= 0) traceProbes.emplace_back(p, sec + ":" + name);
        }
        fprintf(stderr, "[trace] %lu function probes\n", (unsigned long)traceProbes.size());
    }

    uint32_t frame = 0;
    if (!opt.stateLoad.empty())
    {
        for (NDS* n : { ref.get(), nds.get() })
        {
            if (n && !ReadSnapshot(*n, opt.stateLoad, &frame))
            {
                fprintf(stderr, "cannot load snapshot: %s\n", opt.stateLoad.c_str());
                return 1;
            }
        }
    }
    if (opt.relative && frame)
    {
        // (Test runs written without knowing which frame the snapshot was made at.)
        std::set<uint32_t> at;
        for (uint32_t f : opt.shotAt) at.insert(f + frame);
        opt.shotAt = at;
        if (opt.frames) opt.frames += frame;
        if (opt.stopAt) opt.stopAt += frame;
        if (opt.stateSaveAt) opt.stateSaveAt += frame;
        for (ScriptEvent& ev : script)
        {
            ev.start += frame;
            ev.end += frame;
        }
        fprintf(stderr, "[test] the snapshot is at frame %u; the run's frames count from there\n", frame);
    }
    // A snapshot carries the clock of when it was made; play goes on at the current time.
    if (!opt.headless || getenv("SSR_CLOCK")) SetClock(*nds, opt.headless);

    const size_t slash = opt.save.find_last_of("/\\");
    std::string dir = slash == std::string::npos ? "." : opt.save.substr(0, slash);
    if (opt.config.empty()) opt.config = dir + "/ssrecomp.cfg";
    const std::string quickState = opt.save + ".state";
    std::string pendingState = quickState;
    const std::string undoLoadState = quickState + ".undo-load";
    RewindHistory rewindHistory;
    ScreenEffect screenEffect;
    StatePreview statePreview;
    int stateSlot=0;
    bool lastFieldForSpeed=false;
    if (!opt.noSave) BackupSave(opt.save);

    Settings cfg;
#ifdef __SWITCH__
    // The Switch's processor is several times slower than a PC's, so the first start leaves
    // out what costs the most: the widescreen world is drawn at 288 lines (192, the DS's own
    // sharpness, looks blocky on its screen) and the in-between frames are off. Both can be
    // changed in the pause menu, and are remembered.
    cfg.wideLines = 288;
    cfg.fps60 = false;
#ifdef SSR_DEKO3D
    // Black, Black 2 and White 2 (a function table) with the world drawn by the graphics chip
    // (WORLD ON GPU, on by default): measured at about 16 ms a frame at 720 lines with the
    // in-between frames on, so they start like that. (If the graphics chip cannot be used,
    // LOWER DETAIL WHEN BUSY brings the lines down where needed.)
    if (!opt.funcs.empty())
    {
        cfg.wideLines = 720;
        cfg.fps60 = true;
    }
#endif
#elif defined(__vita__)
    // PS Vita native 960x544 (16:9): start with 192 widescreen lines (~342x192, DS height)
    // and adaptive detail on so 3D scenes maintain maximum framerate.
    cfg.fullscreen = true;
    cfg.wideLines = 192;
    cfg.autoDetail = true;
    cfg.fps60 = false;
#endif
#ifdef SSR_PC_LAUNCHER
    // The PC download's first start: borderless fullscreen, the world at 1080 lines (with WORLD
    // ON GPU; LOWER RES WHEN BUSY brings it down on a PC that cannot keep up) and 60 FPS.
    // (Its game list's settings page shows the same defaults: launcher.h, SettingsList.)
    cfg.fullscreen = true;
    cfg.wideLines = 1080;
    cfg.fps60 = true;
    cfg.ffLowRes = false; // (FAST FORWARD LOW RES: the resolution stays unless it is turned on)
#if defined(__ANDROID__) || defined(__APPLE__)
    // (The Android app and the Mac draw the world with the processor: 720 lines. A Mac's OpenGL
    // stops at 4.1, short of WORLD ON GPU's 4.3.)
    cfg.wideLines = 720;
#endif
#endif
    if (!opt.headless) cfg.Load(opt.config);
#ifdef __vita__
    cfg.bothVersions = false; // (Hidden from Vita Cheats menu; prevents silently pausing RetroAchievements.)
    VitaPlatform::InitButtonPrompts(cfg.byLabel);
#endif
    gameMusic.Music = cfg.music;
    gameMusic.Effects = cfg.effects;
    // (Test runs, which read no settings file: MUSIC from the start, or MUSIC off from a frame on.)
    if (const char* m = getenv("FULLDEX_TEST_MUSIC")) gameMusic.Music = atoi(m);
    // NOW PLAYING (now_playing.h): the player's own music app, watched on its own thread.
    if (!opt.headless && NowPlaying::Supported()) NowPlaying::Start();
    static const unsigned testMusicOffAt = getenv("FULLDEX_TEST_MUSIC_OFF_AT") ? (unsigned)atoi(getenv("FULLDEX_TEST_MUSIC_OFF_AT")) : 0;
    // RETROACHIEVEMENTS (achievements.h): the account logs in (when it is on) and this game's
    // achievements load as the game starts. Not in a test run (headless, lockstep).
    if (!opt.headless && !opt.lockstep && Achievements::Available())
    {
        const std::string cfgPath = opt.config;
        {
            // (The achievements' badges, kept beside the settings file once they have come.)
            const size_t cs = cfgPath.find_last_of("/\\");
            Achievements::SetBadgeFolder((cs == std::string::npos ? std::string(".") : cfgPath.substr(0, cs)) + "/ra-badges");
        }
        Achievements::Start(&cfg.ra, std::string("PokemonDSWidescreen/") + SSR_RA_VERSION, [&cfg, cfgPath]() { cfg.Save(cfgPath); });
#ifdef __vita__
        if (cfg.ra.on && !opt.rom.empty())
            Achievements::SetGameFileAsync(nds.get(), opt.rom);
        else
            Achievements::SetGame(nds.get(), romFingerprint);
#else
        Achievements::SetGame(nds.get(), romFingerprint);
#endif
        Achievements::SetCheats(cheats.On() > 0 || (cfg.bothVersions && exclusives.Supported()));
    }
#ifdef __SWITCH__
    // Not in the Switch's pause menu any more, so what an older version saved is not kept: the
    // world on the graphics chip, one frame ahead, and the stick touch cursor (the right stick
    // moves it, ZL touches: docked there is no touch screen, and some questions take only a
    // touch, Platinum's first YES / NO). (A test run's "set" lines below can still change them.)
    cfg.wideGpu = true;
    cfg.frameAhead = true;
    cfg.padTouch = true;
#elif defined(__vita__)
    // Pass 28: Vita VSync-native 2-slot ahead queue absorbs 30 Hz heavy/light duty cycle
    // (e.g. Goldenrod ~20 ms heavy + ~7.5 ms light -> locked 60.0 FPS) without fighting VSync.
    cfg.frameAhead = true;
#endif
    for (const std::string& kv : opt.sets) cfg.Apply(kv);
    if (!opt.sets.empty() || opt.keepSettings) cfg.readOnly = true;
    exclusives.on = cfg.bothVersions && exclusives.Supported();
#ifdef __SWITCH__
    // (No CPU BOOST any more: the system kept taking its boost mode away and the game dropped
    // frames. sys-clk sets the clocks; see README. A boost a saved setting asks for is ignored.)
    // One wide screen always: a layout or large screen saved by an older version is ignored.
    if (!opt.layoutGiven) cfg.layout = "merged";
    cfg.focusMode = 0;
#endif
    if (opt.layoutGiven || opt.headless) cfg.layout = opt.layout;
    if (opt.fullscreen) cfg.fullscreen = true;
    if (!opt.autoFocus) cfg.focusMode = 1;
    if (opt.headless) cfg.fps60 = false; // tests compare images with the plain renderer unless asked
    if (opt.interp60 >= 0) cfg.fps60 = opt.interp60 == 1;
    nds->GPU.GPU3D.InterpolationEnabled = cfg.fps60 && !opt.lockstep;
    // The 3D scene: by the graphics chip where chosen (not in headless tests unless asked),
    // otherwise by the processor on a thread of its own. If the graphics chip was on last time
    // and the game never got 600 frames into it (see Gpu3DMarker), it is turned off.
    bool gpu3dWanted = opt.gpu3d >= 0 ? opt.gpu3d == 1 : (cfg.gpu3d && !opt.headless && !opt.lockstep);
#ifdef SSR_GPU3D
    if (opt.gpu3d < 0 && !opt.headless)
    {
        Gpu3DMarker = opt.config + ".gpu3d-starting";
        if (FILE* f = fopen(Gpu3DMarker.c_str(), "rb"))
        {
            fclose(f);
            remove(Gpu3DMarker.c_str());
            gpu3dWanted = cfg.gpu3d = false;
            cfg.Save(opt.config);
            fprintf(stderr, "[gpu3d] the 3D on the graphics chip did not keep going last time: "
                "turned off (3D ON GPU in the pause menu turns it back on)\n");
        }
    }
#endif
    ApplyRenderer3D(*nds, gpu3dWanted);

    // The widescreen world by the graphics chip (GPU3D_WideGpu.h): deko3D on the Switch;
    // elsewhere OpenGL, for comparing with the software rasteriser in headless tests (its
    // context is then current on this thread, which is the one that draws).
    {
        if (opt.wideGpu < 0 && getenv("SSR_WIDE_GPU")) opt.wideGpu = atoi(getenv("SSR_WIDE_GPU")) ? 1 : 0;
        bool want = opt.wideGpu >= 0 ? opt.wideGpu == 1 : cfg.wideGpu;
#if !defined(__SWITCH__) && !SSR_WORLD_ON_GPU
        want = want && opt.headless;
#endif
#ifdef SSR_GPU3D
        if (want && UseGpu3D) want = false; // (the 3D on the graphics chip draws the wide view itself)
        melonDS::GLThreadRenderer::CreateContext = SsrCreateGLContext;
        melonDS::WideGpuGLGetProc = SsrGLGetProc;
#ifndef __SWITCH__
        // In play its drawing goes on a thread of its own (the headless tests keep everything on
        // their one thread).
        melonDS::WideGpuGLThreaded = !opt.headless;
        melonDS::WideGpuGLRelease = SsrReleaseGLContext;
#endif
#endif
        // If it was on last time and the game never got 600 frames into it (a file made when it
        // starts and removed after that says so), it is turned off.
        if (opt.wideGpu < 0 && !opt.headless && !opt.testRun)
        {
            WideGpuMarker = opt.config + ".widegpu-starting";
            if (FILE* f = fopen(WideGpuMarker.c_str(), "rb"))
            {
                fclose(f);
                remove(WideGpuMarker.c_str());
                if (cfg.wideGpu)
                {
#ifdef __SWITCH__
                    // (For this start only: there is no menu row to turn it back on, and the
                    // next start tries again.)
                    want = false;
                    fprintf(stderr, "[widegpu] the world on the graphics chip did not keep going last time: "
                        "the processor draws it this time\n");
#else
                    want = cfg.wideGpu = false;
                    cfg.Save(opt.config);
                    fprintf(stderr, "[widegpu] the world on the graphics chip did not keep going last time: turned off "
                        "(WORLD ON GPU in the pause menu turns it back on)\n");
#endif
                }
            }
        }
        // (The DS-resolution picture too, on the Switch and in the tests; a PC's processor draws
        // that small picture in no time.)
        if (want && StartWideGpu() && cfg.ds3dGpu && opt.ds3dGpu != 0 && DSPictureOnGpu(opt.headless)) ApplyDSGpu(*nds, true);
    }

    // SSR_PERF=1 prints where the time of a frame goes, averaged over 300 frames (120 on Vita).
#ifdef __vita__
    const char* perfEnv = getenv("SSR_PERF");
    const bool perfOn = !(perfEnv && perfEnv[0] == '0');
    SsrProf::On = perfOn && getenv("SSR_EMU_PROF") != nullptr;
    SDL_Window* window = vitaSplash.win;
#else
    const bool perfOn = getenv("SSR_PERF") != nullptr;
    // SSR_EMU_PROF=1 (--env SSR_EMU_PROF=1 in a test run) adds where the emulation's time went
    // (melonDS/src/SsrProf.h).
    SsrProf::On = perfOn && getenv("SSR_EMU_PROF") != nullptr;
    SDL_Window* window = nullptr;
#endif
    // When the screen is near 60 Hz (or 120, 240), pictures follow its refresh instead of the
    // DS clock. Set where the renderer is created; the frame loop reads them.
    bool syncToDisplay = false;
    int refreshesPerFrame = 1;
    double refreshPeriod = 1001.0 / 60000.0;
    double screenPace = 0; // Android: seconds a picture when the frames keep the screen's rate (0: the DS's own)
#ifdef __vita__
    SDL_Renderer* renderer = vitaSplash.ren;
#else
    SDL_Renderer* renderer = nullptr;
#endif
    SDL_Texture* tex[2] = { nullptr, nullptr };
    SDL_Texture* overlayTex = nullptr;
    int overlayTexW = 0, overlayTexH = 0;
    bool overlayTexFresh = true;
    bool canvasStale = true; // (the canvas drawn again since its texture was filled: see menuKeep)
    // Dedicated tiny FPS badge texture (avoids updating 960x544 overlayTex every frame on vitaGL,
    // which triggers a 25ms CDRAM-to-CDRAM copy whenever vgl_framecount - last_frame <= 4).
    Canvas fpsCanvas;
    SDL_Texture* fpsTex = nullptr;
    int fpsTexW = 0, fpsTexH = 0;
    SDL_Rect fpsDst = {};
    int fpsDrawnVal = -1, fpsDrawnOutW = 0, fpsDrawnOutH = 0, fpsDrawnCornerY = -1;
    bool fpsBadgeActive = false;
    // Dedicated tiny Running Shoes badge texture for the X-menu (avoids clearing 960x544 canvas
    // and uploading 2.09 MB overlayTex every frame on vitaGL, which caused 26ms stalls).
    Canvas shoesCanvas;
    SDL_Texture* shoesTex = nullptr;
    int shoesTexW = 0, shoesTexH = 0;
    SDL_Rect shoesDst = {};
    int shoesDrawnX = -1, shoesDrawnY = -1, shoesDrawnW = -1, shoesDrawnH = -1, shoesDrawnTsc = -1;
    uint32_t shoesDrawnPixVer = 0;
    std::string shoesDrawnLabel;
    bool shoesBadgeActive = false;
    int menuDrawCount = 0, menuOpenFrames = 0;
    // The live companion (COMPANION WINDOW, HUD, STATUS BAR) in a layer of its own: drawn again
    // only when something on it changes (the companion's reading, the glass read again, the
    // clock), and shown from its texture every frame. (Drawn every frame it took 38 to 75 ms
    // of a frame on the Switch.)
    Canvas liveCanvas;
    SDL_Texture* liveTex = nullptr;
    int liveTexW = 0, liveTexH = 0;
    bool liveTexStale = false; // (liveCanvas drawn again since the texture was filled: all of it)
    std::vector<SDL_Rect> liveStale; // (else these parts of it)
    std::string liveKey;       // (what the layer was last drawn for: settings, size, glass or not)
    // Its parts (the COMPANION WINDOW or the HUD's cards; the minimap; the STATUS BAR), each drawn
    // again only when what it shows changes: walking moves the minimap, not the cards.
    struct LivePart
    {
        std::string key;
        std::vector<Glass::LiveGlass::Rect> want;   // (its glass, to be read back)
        std::vector<Glass::LiveGlass::Panel> panels; // (and frosted)
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;          // (where it was drawn)
    };
    LivePart liveParts[3];
    // Its frost, a layer under it (Glass::FrostDraw), drawn again when the glass is read again:
    // only the panels over the part read.
    Canvas frostCanvas;
    SDL_Texture* frostTex = nullptr;
    int frostTexW = 0, frostTexH = 0;
    unsigned frostGeneration = ~0u;
    bool frostAllStale = false;          // (the whole layer to be sent again)
    std::vector<SDL_Rect> frostStale;    // (else these parts of it)
    SDL_AudioDeviceID audio = 0;
#ifdef __vita__
    static VitaAudioQueue vitaAudio;
    vitaAudio.Reset();
#endif
    auto clearAudio = [&]() {
#ifdef __vita__
        SDL_LockAudioDevice(audio);
        vitaAudio.Reset();
        SDL_UnlockAudioDevice(audio);
#else
        SDL_ClearQueuedAudio(audio);
#endif
    };
    Pads pads;
    Layout layout = LayoutFromName(cfg.layout);
    AndroidSecondScreen secondDisplay(!opt.headless);
    const uint8_t* singleScreenFlag = nullptr; // set by the ROM: nonzero while a scene needs both screens
    LayoutMode preSingleLayout = LayoutMode::Merged;
    uint32_t singleFieldFrame = 0; // the last frame the overworld ran in a single-screen build
    bool singleScreenRom = false; // a SINGLE_SCREEN build of the decompilation (see the main loop)
    AutoFocus focus;
    focus.mode = cfg.focusMode;
    focus.manualFlip = opt.swapped;
    focus.Init();
    layout.swapped = focus.Swapped();

    auto applySmooth = [&]() {
        for (int i = 0; i < 2; i++)
            if (tex[i]) SDL_SetTextureScaleMode(tex[i], cfg.smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
    };

    if (!opt.headless)
    {
#ifdef SSR_PHONE
        SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
        SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
        // Fingers are handled one by one (on-screen controls and the touch screen).
        SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
        // Tilting the phone must not move the player.
        SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0");
        // Controllers come through Android's own input, which knows every gamepad. With SDL's
        // HIDAPI drivers on, a pad one of them claims (a Backbone One, a PlayStation pad) is
        // left out of Android's list, and is lost if SDL cannot open it over USB itself.
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "0");
#endif
#ifdef SSR_IOS
        // The home bar at the bottom fades away, and a swipe up from the bottom edge (where the
        // DS's SELECT and START are) needs a second swipe to leave the game.
        SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");
        // The player's own music (Spotify, Apple Music) keeps playing with the game's sound mixed in,
        // not stopped when the game starts (the Ambient audio session; the silent switch still
        // silences the game, as before).
        SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "ambient");
#endif
#if defined(__SWITCH__) || defined(__vita__)
        // The touch screen is read from its finger events (see switchFinger), not as a mouse.
        SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
#endif
        // The controller keeps working while another window has the focus (on Windows SDL
        // otherwise ignores it then, as when the game was started from the setup window).
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        #ifdef _WIN32
        // The program's own icon (resource 1, when it was built with one) for its windows.
        SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "1");
        SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "1");
        #endif
        if (!(window && renderer) && SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0)
        {
            fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
            return 1;
        }
        UiLang::DetectSystem();
        int w, h;
        LayoutNativeSize(layout, w, h);
        w *= opt.scale;
        h *= opt.scale;
        const char* windowTitle = "Pokemon HeartGold Single Screen";
#ifdef __vita__
        windowTitle = VitaPlatform::kAppTitle;
        w = VitaPlatform::kScreenWidth;
        h = VitaPlatform::kScreenHeight;
#endif
#ifdef SSR_PC_LAUNCHER
        // The PC all-games program: a wide window (the widescreen view follows the window's
        // shape), as large as it was last time, named after the game.
        w = cfg.windowW >= 320 && cfg.windowH >= 240 ? cfg.windowW : 1280;
        h = cfg.windowW >= 320 && cfg.windowH >= 240 ? cfg.windowH : 720;
        static std::string gameTitle;
        gameTitle = PcLauncher::GameName();
        if (!gameTitle.empty()) windowTitle = gameTitle.c_str();
#endif
        if (!window) window = SDL_CreateWindow(windowTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
            w, h,
#ifdef __vita__
            SDL_WINDOW_SHOWN
#else
            SDL_WINDOW_RESIZABLE |
#ifdef __APPLE__
            SDL_WINDOW_ALLOW_HIGHDPI |
#endif
            (cfg.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0)
#endif
            );
        // Started from the game list, this window comes after the list's has closed, and Windows
        // left it behind without the focus: the keyboard and controllers did nothing until it was
        // clicked. The list's window was this program's, so it may take the focus.
        if (window) SDL_RaiseWindow(window);
#ifdef SSR_IOS
        // The list left the screen upright. Turn it once this window exists.
        IosOrientGame();
#endif
        // The OpenGL ES renderer uploads the picture several times faster than SDL's default
        // (desktop OpenGL) on the machines this was measured on. SDL_RENDER_DRIVER overrides.
        // Not on Windows: there OpenGL ES can come with a framebuffer that converts to sRGB,
        // which washes the colours out (seen on AMD). SDL's default on Windows is Direct3D 9,
        // which in a borderless window does not wait for the display's refresh (the desktop
        // samples the picture on its own clock). Direct3D 11 does wait. The widescreen world
        // keeps its own OpenGL context on a hidden window (glcontext_wgl.cpp), so this does
        // not touch it.
#if defined(__APPLE__)
        if (!getenv("SDL_RENDER_DRIVER")) SDL_SetHint(SDL_HINT_RENDER_DRIVER, "metal");
#elif defined(_WIN32)
        // The display-paced D3D11 path can add a fifth refresh on a 240 Hz display,
        // reducing this game's output to about 53 FPS despite ample emulation time.
        // Keep the established renderer/clock by default until that path is validated.
        const char* displayPacing = getenv("SSR_DISPLAY_PACING");
        if (!getenv("SDL_RENDER_DRIVER") && displayPacing && displayPacing[0] == '1')
            SDL_SetHint(SDL_HINT_RENDER_DRIVER, "direct3d11");
#elif defined(__vita__)
        if (!getenv("SDL_RENDER_DRIVER")) SDL_SetHint(SDL_HINT_RENDER_DRIVER, "VITA gxm");
#else
        if (!getenv("SDL_RENDER_DRIVER")) SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengles2");
#endif
        Uint32 rendererFlags = SDL_RENDERER_ACCELERATED;
#if defined(__APPLE__)
        // A Mac: its pictures handed over in step with the screen (Metal's display sync), so no
        // tearing in fullscreen, where macOS can send them to the screen without its compositor.
        // The frames keep their own pace (nextTick, 59.8 a second): one a little under the
        // screen's 60 never waits for it, with Metal's three pictures in flight.
        rendererFlags |= SDL_RENDERER_PRESENTVSYNC;
#elif defined(__ANDROID__)
        // Android: the frames keep the screen's rate (60 a second, also on a 120 Hz screen),
        // not the DS's own 59.8 a second. Keeping the DS clock, the two walked past
        // each other and a picture was shown twice about every six seconds (measured on a
        // Pixel 9 Pro XL: 6 or 7 of 1,800 frames, more with the in-between frames), where an
        // app that follows the screen shows none. The game then runs a third of a percent
        // faster than a DS, and the sound is stretched to match (AudioQueueSlowdown).
        // "display_pacing=0" in the settings file keeps the DS clock.
        {
            SDL_DisplayMode mode;
            const int display = SDL_GetWindowDisplayIndex(window);
            const int hz = display >= 0 && SDL_GetCurrentDisplayMode(display, &mode) == 0 ? mode.refresh_rate : 0;
            const int near60 = hz > 0 ? (hz + 30) / 60 * 60 : 0;
            const bool follow = cfg.displayPacing && near60 > 0 && std::abs(hz - near60) <= 1;
            // (Not syncToDisplay's measuring of the refresh from when Present returns: on a
            // 120 Hz phone showing the game at 60 it settled on 121.9 Hz and a picture was
            // shown twice 62 times in 1,800. The frames keep their own clock, set to the
            // screen's rate, and the picture queue takes up the small differences.)
            if (follow)
            {
                rendererFlags |= SDL_RENDERER_PRESENTVSYNC;
                screenPace = (double)std::max(1, (hz + 30) / 60) / hz;
            }
            fprintf(stderr, "[display] %d Hz: %s\n", hz, follow ? "frames at the screen's rate, 60 a second" : "frames at the DS's own rate, 59.8 a second");
        }
#elif !defined(__SWITCH__) && !defined(__ANDROID__) && !defined(__vita__)
        // Windows and Linux: in step with the screen (vsync) when it shows 60 pictures a
        // second or a multiple of that (59.94 or 60, 120, 240 Hz). The pictures then follow
        // that refresh, not the DS's own 59.8 a second. Keeping both, the two walk past each
        // other: Windows reports a 59.94 Hz 4K screen as 59, and for seconds at a time a
        // picture was shown twice and the next one left out (a jolt on a patterned floor or
        // the edges of trees as the camera moved, Black 2's stairs at Aspertia). A 120 Hz or
        // 240 Hz screen shows each picture across two or four refreshes, so the game stays
        // near 60 rather than running at the screen's rate. SSR_VSYNC=0 or 1 decides it instead.
        {
            SDL_DisplayMode mode;
            const int display = SDL_GetWindowDisplayIndex(window);
            int hz = display >= 0 && SDL_GetCurrentDisplayMode(display, &mode) == 0 ? mode.refresh_rate : 0;
            const int near60 = hz > 0 ? (hz + 30) / 60 * 60 : 0;
            bool vsync = near60 > 0 && std::abs(hz - near60) <= 1;
            if (const char* v = getenv("SSR_VSYNC")) vsync = v[0] == '1';
            fprintf(stderr, "[display] %d Hz: pictures handed over %s\n", hz, vsync ? "in step with the screen (vsync)" : "at their own times");
            if (vsync)
            {
                rendererFlags |= SDL_RENDERER_PRESENTVSYNC;
                // Windows rounds 59.94 down to 59, and 119.88 down to 119 (the same for 23.976,
                // 29.97 and the other rates one under a round number of thousands).
                const bool pulledDown = hz == 23 || hz == 29 || hz == 47 || hz == 59 || hz == 71 || hz == 95 || hz == 119 || hz == 143 || hz == 239;
                refreshPeriod = hz <= 0 ? 1001.0 / 60000.0 : pulledDown ? 1001.0 / ((hz + 1) * 1000.0) : 1.0 / hz;
                refreshesPerFrame = hz > 0 ? std::max(1, (hz + 30) / 60) : 1;
                syncToDisplay = true;
#ifdef _WIN32
                const char* displayPacing = getenv("SSR_DISPLAY_PACING");
                syncToDisplay = displayPacing && displayPacing[0] == '1';
#endif
                if (syncToDisplay)
                    fprintf(stderr, "[display] one picture every %d refresh%s\n", refreshesPerFrame, refreshesPerFrame == 1 ? "" : "es");
                else fprintf(stderr, "[display] stable DS frame clock (experimental display pacing disabled)\n");
            }
        }
#endif
        if (!renderer) renderer = SDL_CreateRenderer(window, -1, rendererFlags);
#ifdef SSR_GPU3D
        // (Its OpenGL context, which the 3D on the graphics chip hands back after each turn.)
        if (renderer) SsrSetSdlContext(window, SDL_GL_GetCurrentContext());
#endif
        if (!renderer)
        {
            fprintf(stderr, "SDL accelerated renderer failed: %s; trying fallback\n", SDL_GetError());
            SDL_SetHint(SDL_HINT_RENDER_DRIVER, "");
            if (!renderer) renderer = SDL_CreateRenderer(window, -1, rendererFlags);
        }
        if (!renderer)
        {
            fprintf(stderr, "SDL renderer failed: %s; trying without vsync\n", SDL_GetError());
            syncToDisplay = false;
            renderer = SDL_CreateRenderer(window, -1, 0);
        }
        if (!window || !renderer)
        {
            fprintf(stderr, "cannot create window: %s\n", SDL_GetError());
            return 1;
        }
        {
            // In every log: bug reports about the picture need to know this.
            SDL_RendererInfo info;
            if (SDL_GetRendererInfo(renderer, &info) == 0)
                fprintf(stderr, "SDL renderer %s, video driver %s\n", info.name, SDL_GetCurrentVideoDriver());
#ifdef __vita__
            fflush(stderr);
#endif
        }
#if defined(__SWITCH__)
        // The OpenGL ES swapchain starts uninitialised (often white). Show black at once so
        // opening a ROM does not sit on a white screen until the first pipelined present
        // (GitHub #20).
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        SDL_RenderPresent(renderer);
#elif defined(__vita__)
        vitaSplash.Draw("STARTING ADVENTURE...", 58);
#endif
        if (opt.dekoProbe)
        {
#if defined(__SWITCH__) && defined(SSR_DEKO3D)
            // (Beside SDL's OpenGL, which has drawn a frame by now.)
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
            SDL_RenderClear(renderer);
            SDL_RenderPresent(renderer);
            DekoProbe::Run(1280, 720);
            DekoProbe::Run(960, 540);
#else
            fprintf(stderr, "[deko] not in this build (Switch builds with deko3d and uam only)\n");
#endif
        }
        for (int i = 0; i < 2; i++)
            tex[i] = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 256, 192);
        applySmooth();
        SDL_ShowCursor(cfg.fullscreen ? SDL_DISABLE : SDL_ENABLE);

        SDL_AudioSpec want;
        SDL_zero(want);
        want.freq = 48000;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 1024;
#ifdef __vita__
        want.callback = [](void* state, Uint8* stream, int len) {
            static_cast<VitaAudioQueue*>(state)->Pull(reinterpret_cast<int16_t*>(stream), len / 4);
        };
        want.userdata = &vitaAudio;
#endif
        audio = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
        if (audio) SDL_PauseAudioDevice(audio, 0);

        // For bug reports about controllers: what SDL sees, and what may hide a device from it
        // (Steam sets these variables for the games it starts; a container may lack udev).
        SDL_version sdlv;
        SDL_GetVersion(&sdlv);
        fprintf(stderr, "SDL %d.%d.%d, %d joystick device(s)\n", sdlv.major, sdlv.minor, sdlv.patch, SDL_NumJoysticks());
#ifdef __linux__
        if (access("/run/.containerenv", F_OK) == 0 || access("/.dockerenv", F_OK) == 0)
            fprintf(stderr, "running in a container\n");
#endif
        for (const char* var : {"SteamGameId", "SDL_GAMECONTROLLER_IGNORE_DEVICES", "SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT",
                                "SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "SDL_JOYSTICK_DISABLE_UDEV", "SDL_GAMECONTROLLERCONFIG"})
            if (const char* v = getenv(var))
                fprintf(stderr, "  %s=%.200s\n", var, v);
        for (int i = 0; i < SDL_NumJoysticks(); i++)
        {
            const char* name = SDL_JoystickNameForIndex(i);
            fprintf(stderr, "  device %d: %s, %04x:%04x, %s\n", i, name ? name : "?", SDL_JoystickGetDeviceVendor(i),
                SDL_JoystickGetDeviceProduct(i), SDL_IsGameController(i) ? "known layout" : "no known layout");
            pads.Open(i);
        }
    }

    // Functions whose activity selects the merged scene.
    auto focusProbe = [&](const char* name) {
        for (unsigned i = 0; i < rc_num_focus_syms; i++)
            if (!strcmp(rc_focus_syms[i].name, name))
                return rc_add_probe(rc_focus_syms[i].section, rc_focus_syms[i].execAddr);
        return -1;
    };
    const int probeStartMenu = focusProbe("Task_StartMenu");
    const int probeStartMenuWait = focusProbe("Task_StartMenu_WaitApp");
    const int probeBattleInput = focusProbe("BattleInput_CheckTouch");
    const int probeSave[] = { focusProbe("sub_0203D264"), focusProbe("sub_0203D288"), focusProbe("sub_0203D2CC"),
        focusProbe("sub_0203D2EC"), focusProbe("sub_0203D304"), focusProbe("TouchSaveApp_HandleSaveConfirmation") };
    const int probeChoice[] = { focusProbe("ov27_0225C434") };
    const int probeListMenu = focusProbe("TouchscreenListMenu_HandleInput");
    const int probeMart = focusProbe("ov31_0225D7A0");
    const int probeTouch[] = { focusProbe("TouchscreenHitbox_FindRectAtTouchHeld"), focusProbe("TouchscreenHitbox_FindRectAtTouchNew"),
        focusProbe("TouchscreenHitbox_FindHitboxAtTouchNew"), focusProbe("TouchscreenHitbox_FindHitboxAtTouchHeld"),
        focusProbe("TouchscreenHitbox_TouchHeldIsIn"), focusProbe("TouchscreenHitbox_TouchNewIsIn") };
    const int probeFieldMap = focusProbe("FieldMap_Main");
    const int probeEvolution = focusProbe("EvolutionScene_Task");
#ifdef VITA_GAME_SGP
    const int probeSgpSettingsInit = focusProbe("SgpSettingsInit");
    const int probeSgpGuideInit = focusProbe("SgpGuideInit");
#endif
    // Writing the save: for the seconds this takes the game sits in its flash write loop
    // and the code of the screen it shows (the save question, the overworld) runs only now
    // and then, so nothing on screen changes but the probes go quiet.
    const int probeSaveWrite[] = { focusProbe("HandleWriteSaveAsync_NormalData"), focusProbe("HandleWriteSaveAsync_PCBoxes") };
    auto probeActive = [&](int probe) {
        unsigned last = rc_probe_last_frame(probe);
        return last && last + 3 >= rc_current_frame();
    };
    auto saveWriting = [&]() {
        for (int probe : probeSaveWrite)
        {
            unsigned last = rc_probe_last_frame(probe);
            if (last && last + 8 >= rc_current_frame()) return true;
        }
        return false;
    };
    // Whether the overworld was running when the save write began: it counts as running
    // until the write ends, so the widescreen picture does not drop out meanwhile.
    bool fieldHeldBySave = false;
    // Door and cave warps pause FieldMap_Main while both screens fade. Keep the overworld
    // layout for that fade so the view does not stick on the X menu (GitHub #5).
    bool fieldHeldByFade = false;
    // The overworld's main function is not entered for stretches of about ten frames while
    // some scripts run (a nurse bowing, for one), so it gets a longer memory than the rest:
    // otherwise the widescreen picture and the menu layout drop out for those frames.
    // A single-screen build of the game shows one screen, the bottom one, and the merged pipeline
    // treats it as the "top" screen, so the widescreen 3D and the battle widening apply to it.
    auto singleView = [&]() { return singleScreenRom && !opt.layoutGiven && singleScreenFlag && *singleScreenFlag == 0; };
    auto topUnitOf = [&]() {
        const int normal = (nds->PowerControl9 & (1 << 15)) ? 0 : 1;
        return singleView() ? 1 - normal : normal;
    };
    auto fieldActive = [&]() {
        if (opt.forceField) return true; // test aid for other games: treat every frame as the overworld
        unsigned last = rc_probe_last_frame(probeFieldMap);
        return (last && last + 16 >= rc_current_frame()) || fieldHeldBySave || fieldHeldByFade;
    };
    // Coming back from the Bag, the Pokegear and so on, the game fades the overworld in with
    // the X menu already drawn, a little before the menu's task runs again. The strip it
    // puts along the bottom of the top screen gives that away; while this counts down, the
    // menu layout is used although the task's probe is still silent.
    int menuReturn = 0;
    unsigned lastMenuishFrame = 0;
    // SoulSilver and HeartGold: the Running Shoes button. The game has it on the touch screen
    // beside its menu (x 182-255, y 89-130), but greys it out while the X menu is open, and the
    // single-screen view shows the touch screen only then. So its picture is kept from the last
    // frame it was seen (shoesPix, shoesOn: running on) and drawn next to the X menu, where Y or
    // a touch on it toggles it: the menu is closed (B), the button touched, and the menu opened
    // again (X), one step after another (shoesStep, from shoesStepAt).
    static const int SHOES_X = 182, SHOES_Y = 89, SHOES_W = 74, SHOES_H = 42;
    std::vector<uint32_t> shoesPix(SHOES_W * SHOES_H);
    uint32_t shoesPixVer = 0;
    bool shoesSeen = false, shoesOn = false;
    int shoesStep = 0;
    uint32_t shoesStepAt = 0;
    float shoesRect[4] = {}; // where it was last drawn, in the view's units (x, y, w, h); w 0: not shown
    // Frames in a row in which the battle's touch screen showed something that is neither
    // of the menus with a layout of their own nor the idle backdrop.
    int battleUnknown = 0;
    // The frame until which the battle strip stays up while its buttons are not recognised:
    // between the commands and the moves the game slides one set out and the other in, and
    // the strip would otherwise vanish for those frames, uncovering the message box.
    uint32_t battleStripUntil = 0;
    // The button chosen in a battle strip (see the input handling before the frame runs).
    int battleSel = 0;
    bool battleFightOnly = false; // the command panel has FIGHT alone (gen4BattleInput)
    // Per application, the overlay that holds its code when no other application's code is
    // there (-1 otherwise), and per section the frames on which it has run since it started
    // running (see where it is counted).
    std::vector<int> appOwnSection(rc_num_apps, -1);
    std::vector<unsigned> sectionStreak(rc_num_sections, 0);
    // The last frame overlay 8 (the in-battle Bag and party screens) ran without overlay 6 or 7 (the
    // battle's own effects; 7 runs with 8 while a Pokemon is sent out after a switch). Some battle effects (a wild Pokemon breaking out of a ball, an
    // enemy's Vine Whip) call into overlay 8 in passing, and the Bag layout flashed up at 4:3
    // for about ten frames each time.
    unsigned battleSubmenuLast = 0;
    for (unsigned i = 0; i < rc_num_apps; i++)
    {
        if (!strcmp(rc_apps[i].section, "main") || !strcmp(rc_apps[i].section, "field")) continue;
        unsigned sharing = 0;
        for (unsigned j = 0; j < rc_num_apps; j++)
            if (!strcmp(rc_apps[j].section, rc_apps[i].section)) sharing++;
        if (sharing != 1) continue;
        for (u32 sec = 0; sec < rc_num_sections; sec++)
            if (!strcmp(rc_sections[sec].name, rc_apps[i].section)) appOwnSection[i] = (int)sec;
    }
    // Probes per game application, to know which one is running: on its per-frame function
    // and on the functions that start and end it, which run every frame while it loads and
    // fades in and while it fades out. Its layout then stays from the first frame to the
    // last instead of other layouts showing in between.
    struct FastAppEntry
    {
        const char* name = nullptr;
        uint32_t hash = 0;
        int probes[6] = {};
        int mainProbes[2] = {};
        int ownSecs[2] = {};
        uint8_t numProbes = 0, numMain = 0, numSecs = 0;
    };
    static constexpr auto hashName = [](const char* s) -> uint32_t {
        uint32_t h = 2166136261u;
        for (const unsigned char* p = (const unsigned char*)s; *p; ++p)
            h = (h ^ *p) * 16777619u;
        return h;
    };
    std::vector<FastAppEntry> appTable;
    appTable.reserve(rc_num_apps);
    for (unsigned i = 0; i < rc_num_apps; i++)
    {
        const uint32_t h = hashName(rc_apps[i].name);
        FastAppEntry* entry = nullptr;
        for (auto& e : appTable)
            if (e.hash == h && !strcmp(e.name, rc_apps[i].name)) { entry = &e; break; }
        if (!entry)
        {
            appTable.push_back({});
            entry = &appTable.back();
            entry->name = rc_apps[i].name;
            entry->hash = h;
        }
        const int execProbe = rc_add_probe(rc_apps[i].section, rc_apps[i].execAddr);
        if (entry->numProbes < 6) entry->probes[entry->numProbes++] = execProbe;
        if (entry->numMain < 2) entry->mainProbes[entry->numMain++] = execProbe;
        if (rc_apps[i].initAddr && entry->numProbes < 6)
            entry->probes[entry->numProbes++] = rc_add_probe(rc_apps[i].initSection, rc_apps[i].initAddr);
        if (rc_apps[i].exitAddr && entry->numProbes < 6)
            entry->probes[entry->numProbes++] = rc_add_probe(rc_apps[i].exitSection, rc_apps[i].exitAddr);
        if (appOwnSection[i] >= 0 && entry->numSecs < 2)
            entry->ownSecs[entry->numSecs++] = appOwnSection[i];
    }
    struct FastSecEntry { const char* name; uint32_t hash; u32 idx; };
    std::vector<FastSecEntry> secTable(rc_num_sections);
    for (u32 i = 0; i < rc_num_sections; i++)
        secTable[i] = { rc_sections[i].name, hashName(rc_sections[i].name), i };

    auto findApp = [&](const char* name) -> const FastAppEntry* {
        const uint32_t h = hashName(name);
        for (const auto& e : appTable)
            if (e.hash == h && (e.name == name || !strcmp(e.name, name))) return &e;
        return nullptr;
    };

    // The application's per-frame function alone, without its start and end: what the test
    // options that wait for a battle (--battle-mash, --nav-stop-on-battle) go by.
    auto appRunning = [&](const char* name) {
        const FastAppEntry* e = findApp(name);
        if (!e) return false;
        const unsigned now = rc_current_frame();
        for (uint8_t i = 0; i < e->numMain; i++)
        {
            unsigned last = rc_probe_last_frame(e->mainProbes[i]);
            if (last && last + 6 >= now) return true;
        }
        return false;
    };
    auto appActive = [&](const char* name) {
        const FastAppEntry* e = findApp(name);
        if (!e) return false;
        const unsigned now = rc_current_frame();
        for (uint8_t i = 0; i < e->numProbes; i++)
        {
            unsigned last = rc_probe_last_frame(e->probes[i]);
            if (last && last + 6 >= now) return true;
        }
        // Opened from the start menu, an application is prepared by the field with code of
        // its own overlay for a while before its start function runs: that counts too, when
        // the overlay is that application's alone and has kept running for a while
        // (the start menu calls into some overlays once in passing).
        const unsigned waitLast = rc_probe_last_frame(probeStartMenuWait);
        if (waitLast && waitLast + 3 >= now)
            for (uint8_t i = 0; i < e->numSecs; i++)
                if (sectionStreak[e->ownSecs[i]] >= 8)
                    return true;
        return false;
    };

    auto sectionWithin = [&](const char* name, unsigned frames) {
        const uint32_t h = hashName(name);
        for (const auto& s : secTable)
            if (s.hash == h && (s.name == name || !strcmp(s.name, name)))
                return rc_section_last_frame[s.idx] && rc_section_last_frame[s.idx] + frames >= rc_current_frame();
        return false;
    };
    auto sectionActive = [&](const char* name) { return sectionWithin(name, 3); };

    // Whether an application driven from the bottom screen is starting, running or ending
    // (worked out each frame before the scene is chosen).
    bool appBottomNow = false;
    bool athlonNow = false;   // a Pokeathlon course or its Pokemon chooser is running
    bool touchOnlyNow = false; // a touch-only game (the Ruins of Alph puzzle) is running
    // The command strip's own cursor: d-pad presses seen by the frontend this frame, and the
    // selection they have moved it to (reset whenever the ROM's published selection changes).
    std::string stripNav; int stripSel = 0, stripPubSel = -1, stripPubMenu = 0;
    // Chooses what the single merged view shows this frame.
    // Pokemon Black 2 / White 2 (a game that is not recompiled): the layout follows which of the
    // game's own functions ran in the last few frames (FuncWatch, from the pokebw2
    // decompilation's names). A first set of screens; anything not recognised shows both screens
    // side by side, so nothing is ever hidden.
    struct Bw2Funcs
    {
        int field = -1, fieldMenu = -1, bag = -1, battle = -1;
        int battleCommand = -1, battleMove = -1, party = -1, trainerCard = -1, townMap = -1;
        int options = -1, summary = -1, dexList = -1, dexEntry = -1, box = -1;
        // The Pokedex's opening (Black 2 and White 2); Black and White's has no function of its
        // own, so it is their Pokedex running with neither the list nor an entry up.
        int dexOpen = -1, dexApp = -1;
        int startContinue = -1, confirmDialog = -1, startMain = -1, intro = -1, nameEntry = -1;
        int battleList = -1, battleBag = -1, battleChoice = -1, battleYesNo = -1;
        int battleYesNoPoll = -1;
        int setupSingle = -1, setupDouble = -1, setupTriple = -1, setupRotation = -1;
        std::vector<int> setupOther; // the other kinds of battle (multi, link), where named
        int fieldmap = -1;           // the overworld, every frame
        int save = -1, saveWrite = -1;
        std::vector<int> levelUpWin; // the level-up window in a battle (BtlvCore_Wait*LevelUp*)
        int battleTarget = -1;       // choosing a move's target (double, triple, rotation battles)
        int evolution = -1;          // the evolution scene, which the battle fades out into
        // The bar of Poke Balls (each side's party) that slides in as a trainer battle starts,
        // across the places of the HP boxes: made, its task each frame, removed.
        int ballBarCreate = -1, ballBarTask = -1, ballBarDelete = -1;
        std::vector<int> weatherObj; // the weathers with particles (see Scene::weatherObj)
    } bw2;
    // Black 2's question on every start, whether to launch the C-Gear (see where keys are sent).
    int cgearStep = 0;
    bool cgearAsked = false;  // its YES / NO was up in the last frame
    bool cgearHidden = false; // the question is being answered unseen this frame
    Bw1Layouts bw1; // Pokemon Black and White's own layouts (frontend/bw1.h; nothing for other games)
    Bw2Map bw2map;  // Black 2: more of the map loaded beside the player (frontend/bw2map.h)
    PtFuncs pt;     // Pokemon Platinum's functions (frontend/platinum.h; nothing for other games)
    if (funcWatchOn)
    {
        std::vector<std::string> bw2Names;
        auto bw2Find = [&](const char* name) {
            bw2Names.push_back(name);
            return funcWatch.Find(name);
        };
        bw2.field = bw2Find("FieldmapProc_Update");     // the overworld, every frame
        bw2.fieldMenu = bw2Find("EventFieldMenu_Callback"); // the X menu over the overworld
        bw2.bag = bw2Find("ItemMenuProc_Main");         // the Bag
        bw2.battle = bw2Find("BtlMain_ProcMain");       // any battle
        bw2.battleCommand = bw2Find("BtlvCore_WaitCommandSelect"); // FIGHT / BAG / POKEMON / RUN
        bw2.battleMove = bw2Find("BtlvCore_WaitMoveSelect");       // the four moves
        bw2.party = bw2Find("PokeListProc_Main");       // the party
        bw2.trainerCard = bw2Find("TrainerCard_Main");
        bw2.townMap = bw2Find("TownMap_ProcMain");      // the town map and Fly
        bw2.options = bw2Find("ConfigPanel_Main");      // Options
        bw2.summary = bw2Find("PStatus_ProcMain");      // a Pokemon's summary
        bw2.dexList = bw2Find("ZknListSeq_Main");       // the Pokedex list
        bw2.dexEntry = bw2Find("ZukanDetail_Main");     // a Pokedex entry
        bw2.dexOpen = bw2Find("ZukanOpen_Main");        // the Pokedex's opening
        bw2.dexApp = bw2Find("ZUKAN_Update");           // Black and White's Pokedex, all of it
        bw2.box = bw2Find("Box2Proc_Main");             // the PC's boxes
        bw2.startContinue = bw2Find("StartMenu_Continue"); // CONTINUE chosen on the start menu
        bw2.startMain = bw2Find("StartMenu_Main");      // the start menu (CONTINUE, NEW GAME, ...)
        bw2.intro = bw2Find("IntroProc_Main");          // a new game's introduction (the professor)
        bw2.nameEntry = bw2Find("NameEntry_ProcMain");  // entering a name (the keyboard)
        bw2.confirmDialog = bw2Find("ConfirmDialog_Update"); // a YES / NO question
        bw2.battleList = bw2Find("BPlistMain_Task");    // the party in a battle (POKEMON, or after fainting)
        bw2.battleBag = bw2Find("BBagMain_Task");       // the Bag in a battle
        bw2.battleChoice = bw2Find("BChoiceMain_Task"); // a choice on the touch screen in a battle
        bw2.battleYesNo = bw2Find("BtlvInput_YesNoTask"); // YES / NO in a battle ("Use next Pokemon?")
        // The opening task ends before the player answers. The poll lasts for the question.
        bw2.battleYesNoPoll = bw2Find("BtlvCore_PollYesNo");
        bw2.setupSingle = bw2Find("BtlMain_SetupAloneSingle"); // which kind of battle starts
        bw2.setupDouble = bw2Find("BtlMain_SetupAloneDouble");
        bw2.setupTriple = bw2Find("BtlMain_SetupAloneTriple");
        bw2.setupRotation = bw2Find("BtlMain_SetupAloneRotation");
        for (const char* f : { "BtlMain_SetupAloneMulti", "BtlMain_SetupCommSingle", "BtlMain_SetupCommDouble",
                               "BtlMain_SetupCommTriple", "BtlMain_SetupCommRotation" })
            bw2.setupOther.push_back(bw2Find(f));
        bw2.fieldmap = bw2Find("FieldmapProc_Update");
        bw2.save = bw2Find("EventSave_Callback");       // SAVE from the X menu, until it is done
        // Waits for the save memory: while the game writes its save it does nothing else, for
        // over a second, not even the overworld (see the save layout).
        bw2.saveWrite = bw2Find("CARD_WaitBackupAsync");
        bw2.battleTarget = bw2Find("BtlvCore_WaitTargetSelect");
        bw2.evolution = bw2Find("ShinkaDemo_Main");
        bw2.ballBarCreate = bw2Find("BtlvBGauge_Create");
        bw2.ballBarTask = bw2Find("BtlvBGauge_SlideTask");
        bw2.ballBarDelete = bw2Find("BtlvBGauge_Delete");
        for (const char* f : { "BtlvCore_WaitLevelUpWin", "BtlvCore_WaitLevelUpStats", "BtlvCore_WaitCloseLevelUpWin" })
            bw2.levelUpWin.push_back(bw2Find(f));
        // The weathers with particles, each running in its own overlay (75: snow, 76: rain, 77:
        // sandstorm; pokebw2's include/field/weather_*.h) while it fades in, lasts and fades out.
        for (const char* w : { "Flake", "Blizzard", "Flutter", "Speck", "Rain", "Thunder", "GustyRain", "Sandstorm" })
            for (const char* phase : { "_Main", "_FadeIn", "_FadeOut" })
                bw2.weatherObj.push_back(bw2Find((std::string(w) + phase).c_str()));
        bw1.Init(opt.rom, funcWatch, bw2Names, opt.config); // Pokemon Black and White: their own functions too
        pt.Init(opt.rom, funcWatch, bw2Names);              // Pokemon Platinum: its own functions
        // Screens played only by touch, with no buttons at all: there the stick touch cursor comes
        // on by itself (GitHub #108). Diamond, Pearl and Platinum: cooking Poffins, digging in the
        // Underground, the contests' dressing up, the Ball Capsules' seals and the Trainer Card's
        // signature; Black and White: the Musical's dressing up (Nimbasa City, in the story) and
        // the signature. (HeartGold and SoulSilver's are applications: AutoFocus::touchOnlyApps.)
        g_touchOnlyFuncs.clear();
        for (const char* n : { "PoffinBerrySelection_RunPoffinCookingApp", "Mining_GameTask", "VisualCompetition_Main",
                               "CapsuleMenu_Main", "SignatureApp_Main", "MUSICAL_DRESSUP_SYS_Main",
                               "TRCARD_SYS_StateWaitEditProc" })
        {
            const int f = funcWatch.Find(n);
            if (f >= 0) g_touchOnlyFuncs.push_back(f);
        }
        // (Platinum has functions with Black 2's names, StartMenu_Main and CARD_WaitBackupAsync
        // among them: Black 2's layouts must not pick them up.)
        if (pt.on) bw2 = Bw2Funcs();
        bw1.battleButtons = cfg.battleButtons;
        {
            char code[5] = {};
            if (FILE* rf = fopen(opt.rom.c_str(), "rb"))
            {
                if (fseek(rf, 0x0C, SEEK_SET) != 0 || fread(code, 1, 4, rf) != 4) code[0] = 0;
                fclose(rf);
            }
            // These modifications use the original game's heap and encounter layouts. A hack
            // keeping the same game code may have repurposed either, so do not attach them.
            if (!opt.romHack) bw2map.Init(code, funcWatch, bw2Names, *nds, cfg.wide && cfg.wideMap && !AchievementsOn);
            else fprintf(stderr, "[romhacks] base-game map and encounter modifications disabled\n");
            // OTHER VERSION POKEMON (exclusives.h): Black, White, Black 2 and White 2.
            if (!opt.lockstep && !opt.romHack)
            {
                exclusives.Init(code, funcWatch, bw2Names, *nds);
                exclusives.on = cfg.bothVersions && exclusives.Supported();
                if (exclusives.on) Achievements::SetCheats(true);
            }
        }
        // Only these are watched (all functions for --trace-funcs).
        funcWatch.Attach(*nds, opt.traceFuncsAt.empty() ? bw2Names : std::vector<std::string>());
        fprintf(stderr, "[bw2] field %d, menu %d, bag %d, battle %d\n", bw2.field, bw2.fieldMenu, bw2.bag, bw2.battle);
    }
    Scene lastKnownBw2;
    uint32_t lastKnownBw2Frame = 0;
    auto weatherParticles = [&]() {
        for (int f : bw2.weatherObj)
            if (funcWatch.Ran(f, 4)) return true;
        return false;
    };
    // A Gen 4 battle (SoulSilver, HeartGold, Platinum) choosing a command or a move: the scene
    // (see where pickScene calls it). The two games' touch screens are drawn alike there.
    auto gen4BattleInput = [&](float viewWidth, const ScreenImage* screens) {
        Scene sc;
        sc.name = "battle";
        sc.items = { FullScreen(0) };
        sc.edgeFill = true;
        const uint32_t* b = screens[1].pixels;
        auto rgb = [&](int x, int y, int& r, int& g, int& bl) {
            uint32_t c = b[y * 256 + x];
            r = (c >> 16) & 0xFF; g = (c >> 8) & 0xFF; bl = c & 0xFF;
        };
        auto blue = [&](int x, int y) { int r, g, bl; rgb(x, y, r, g, bl); return bl > 150 && r < 110 && g > 90 && g < 200 && bl > r + 60; };
        auto red = [&](int x, int y) { int r, g, bl; rgb(x, y, r, g, bl); return r > 180 && g < 120 && bl < 120; };
        auto orange = [&](int x, int y) { int r, g, bl; rgb(x, y, r, g, bl); return r > 180 && g > 110 && g < 200 && bl < 110; };
        // (Platinum's first battle has FIGHT alone: no Bag, no running, no party yet.)
        // (Platinum: which panel the battle drew last, when known. Its "Use next Pokemon?" is a
        // red bar on top like the first battle's FIGHT, with RUN below it in neither colour.)
        const int ptPanel = pt.on ? pt.BattlePanel(funcWatch) : 0;
        // (Diamond and Pearl: the panel drawn last alone, their colours unchecked against these.)
        const bool dpShown = pt.dp && !AutoFocus::Blank(screens[1].pixels);
        battleFightOnly = pt.dp ? dpShown && ptPanel == 2
                                : pt.on && (ptPanel == 0 || ptPanel == 2) &&
                                  red(128, 60) && !orange(40, 160) && !blue(128, 166) && !blue(40, 166);
        const bool cmd = pt.dp ? (dpShown && ptPanel == 1) || battleFightOnly
                               : (red(128, 60) && orange(40, 160) && blue(128, 166) && ptPanel != 4) || battleFightOnly;
        // HGSS draws the same blue Cancel bar below both the move and target menus.
        // The target menu has two orange opponent cards across the top of the touch screen.
        const bool target = !pt.on && !cmd && red(20, 20) && red(234, 20) &&
            blue(18, 170) && blue(236, 170);
        const bool moves = pt.dp ? dpShown && ptPanel == 3
                                 : !cmd && !target && ptPanel != 4 && blue(40, 166) && blue(128, 166) && blue(216, 166);
        const bool idle = AutoFocus::Blank(screens[1].pixels) || (!blue(128, 166) && !red(128, 60));
        battleUnknown = (cmd || moves || idle) ? 0 : battleUnknown + 1;
        // (Another of Platinum's panels, known for what it is: the touch screen shown at once.)
        if (ptPanel == 4 && !cmd && !moves && !AutoFocus::Blank(screens[1].pixels)) battleUnknown = std::max(battleUnknown, 20);
        // Only after the commands (FIGHT): after a move is chosen the battle goes on and
        // its messages must not be covered.
        if (cmd) battleStripUntil = frame + 20;
        else if (moves || target || idle) battleStripUntil = 0;
        const float L = 128 - viewWidth / 2;
        auto put = [&](int sx, int sy, int sw, int sh, float x, float y, float scale) {
            sc.items.push_back({ 1, sx, sy, sw, sh, x, y, scale, 0, 255, false });
        };
        if (cmd || moves || frame < battleStripUntil)
        {
            // (Neither: the panel without buttons, while the next ones slide in.)
            sc.name = cmd ? "battle-cmd" : moves ? "battle-moves" : "battle-strip";
            // The bottom band of the view (y 144-191, the message box's rows, below the
            // player's HP box which the wide battle moves to the right edge and which ends
            // at y 139) in two halves: the message box ("What will X do?") in the left half,
            // the buttons in the right half, so that the player's Pokemon and the message
            // stay in sight. The box is its left part (the text ends by x 146 with the
            // longest name) closed with a mirrored copy of its left edge; the buttons keep
            // the touch screen's arrangement: FIGHT above BAG, RUN and POKeMON; the four
            // moves two by two.
            const float bandY = 144, bandH = 48, viewL = 128 - viewWidth / 2, viewR = 128 + viewWidth / 2;
            // (Another language's message is longer: "¿Qué debería hacer CHIMCHAR?" ends near x 232, so
            // its box takes up to 60% of the view and the buttons the rest.)
            const bool translated = BaseGameCode(gameCode) != gameCode;
            // A narrow view (4:3, 3:2: under 300 wide) has no room for the message beside the
            // buttons: the buttons take the whole band, the message (the question they answer)
            // left out. Both Pokemon and both HP boxes stay in sight, which the touch screen's
            // panel over the lower left covered there (GitHub #54, #67).
            const bool narrow = viewWidth < 300;
            const int edgeW = narrow ? 0 : 10, half = (int)(viewWidth / 2) - edgeW;
            const int boxW = narrow ? 0 : std::min(246, translated ? std::max(half, std::min(240, (int)(viewWidth * 0.6f) - edgeW)) : half);
            if (!narrow)
            {
                sc.items.push_back({ 0, 0, 144, boxW, 48, viewL, bandY, 1.0f, 0, 255, false });
                Element boxEdge = { 0, 0, 144, edgeW, 48, viewL + boxW, bandY, 1.0f, 0, 255, false };
                boxEdge.flipX = true;
                sc.items.push_back(boxEdge);
            }
            const float panelX = viewL + boxW + edgeW, panelY = bandY, panelR = viewR, panelB = bandY + bandH;
            // (The margins leave room for the outlines, which are drawn outside each button: the
            // chosen one's red outline stays inside the half, clear of the scene above.)
            const float panelW = panelR - panelX, panelH = panelB - panelY, pad = 3, gap = 4;
            // (The band's own colour around the message box.)
            sc.items.push_back(FillRect(panelX, panelY, (int)std::ceil(panelW) + 1, (int)panelH, 0x202020));
            // Each button's outline is drawn around the item listed here for it (in the order
            // of battleSel).
            std::vector<size_t> outlined;
            // The buttons fill the half: FIGHT, BAG and RUN from its left (after the message
            // box) and POKeMON to the right edge of the view, the chosen one's outline on it;
            // the moves the same width.
            const float innerX = panelX + pad, innerW = panelW - pad - 16 / 8.0f;
            const float rowH = (panelH - 2 * pad - gap) / 2, rowY = panelY + pad, row2Y = rowY + rowH + gap;
            // A button cut from the touch screen (sx, sy, sw x sh) drawn dw wide and rowH
            // high: its label (lx0..lx1, everything that is not plain) stays as it is, and
            // the plain columns tileX..tileX+tileW (the button is one colour across there)
            // are repeated on both sides of it to fill the width. A dark rectangle under it
            // carries its outline.
            struct Cut { int sx, sy, sw, sh, lx0, lx1, tileX, tileW; };
            auto button = [&](const Cut& c, float dx, float dy, float dw, uint8_t drop) {
                const float scl = rowH / c.sh;
                // (Sized exactly, not to whole base pixels, so that the edges of buttons
                // above one another line up.)
                Element backing = FillRect(dx, dy, 1000, (int)std::lround(1000 * rowH / dw), 0x101218);
                backing.scale = dw / 1000;
                outlined.push_back(sc.items.size());
                sc.items.push_back(backing);
                auto piece = [&](int sx, int sw, float x) {
                    put(sx, c.sy, sw, c.sh, x, dy, scl);
                    sc.items.back().drop = drop;
                };
                if (dw <= c.sw * scl + 0.5f)
                {
                    piece(c.sx, c.sw, dx + (dw - c.sw * scl) / 2);
                    return;
                }
                // The plain columns are one colour. Widening those pixels themselves stretched any
                // single pixel that was not (a shade at the edge of the column, one pixel of the
                // picture beside it) into a line, and the bit of that line the label did not
                // cover showed as a dark dot on the red FIGHT button, just left of its icon.
                // The same columns in Platinum, SoulSilver and HeartGold. One flat colour fills
                // the button instead; the ends and the label are drawn over it.
                // (Worked out row by row: the buttons are lighter at the top and darker in a
                // band at the bottom, which the ends and the label keep, so one colour for all
                // of it left dark streaks beside them. Rows of the same colour are one fill.)
                auto rowColour = [&](int y) {
                    uint32_t flat = 0;
                    int bestN = 0;
                    for (int x = c.tileX; x < c.tileX + c.tileW; x++)
                    {
                        const uint32_t col = b[y * 256 + x] & 0xFFFFFF;
                        int n = 0;
                        for (int x2 = c.tileX; x2 < c.tileX + c.tileW; x2++)
                            if ((b[y * 256 + x2] & 0xFFFFFF) == col) n++;
                        if (n > bestN) { bestN = n; flat = col; }
                    }
                    return flat;
                };
                for (int y0 = c.sy; y0 < c.sy + c.sh;)
                {
#ifdef __vita__
                    const int y1 = y0 == c.sy ? c.sy + c.sh / 2 : c.sy + c.sh;
                    const uint32_t col = rowColour((y0 + y1) / 2);
#else
                    const uint32_t col = rowColour(y0);
                    int y1 = y0 + 1;
                    while (y1 < c.sy + c.sh && rowColour(y1) == col) y1++;
#endif
                    const float top = (y0 - c.sy) * scl;
                    const float bottom = y1 < c.sy + c.sh ? (y1 - c.sy) * scl + 0.5f : rowH;
                    Element body = FillRect(dx, dy + top, 1000, (int)std::lround(1000 * (bottom - top) / dw), col);
                    body.scale = dw / 1000;
                    sc.items.push_back(body);
                    y0 = y1;
                }
                piece(c.sx, c.lx0 - c.sx, dx);
                piece(c.lx1, c.sx + c.sw - c.lx1, dx + dw - (c.sx + c.sw - c.lx1) * scl);
                piece(c.lx0, c.lx1 - c.lx0, dx + (dw - (c.lx1 - c.lx0) * scl) / 2);
            };
            if (cmd)
            {
                // FIGHT above BAG and RUN, as wide as the two; the party beside it, above
                // POKeMON. Each button is the coloured inside of the touch screen's button
                // with its label, cut to the same height (the buttons are one colour across,
                // apart from the label).
                static const Cut cuts[4] = { { 30, 67, 196, 34, 56, 196, 33, 4 }, { 6, 152, 66, 34, 14, 64, 9, 4 },
                                             { 182, 151, 68, 34, 192, 241, 185, 4 }, { 94, 158, 68, 34, 102, 154, 97, 4 } };
                // (Platinum's buttons are shaded towards their edges: their flat insides only. The
                // label is all of it but the plain columns at each end, as "BOLSA" and "HUIR" in
                // Spanish Diamond are wider than "BAG" and "RUN" and were split across the button.)
                static const Cut ptCuts[4] = { { 39, 64, 178, 34, 54, 202, 50, 4 }, { 12, 154, 56, 33, 18, 62, 14, 4 },
                                               { 188, 154, 56, 33, 192, 240, 188, 4 }, { 100, 162, 56, 30, 106, 150, 102, 4 } };
                const Cut* cut = pt.on ? ptCuts : cuts;
                const float cellW = (innerW - 2 * gap) / 3;
                button(cut[0], innerX, rowY, 2 * cellW + gap, 0);                           // FIGHT
                if (!battleFightOnly)
                {
                    button(cut[1], innerX, row2Y, cellW, 0);                                    // BAG
                    button(cut[2], innerX + 2 * (cellW + gap), row2Y, innerW - 2 * (cellW + gap), 0); // POKeMON
                    button(cut[3], innerX + cellW + gap, row2Y, cellW, 0);                      // RUN
                }
                // The party: the balls on the touch screen's top row (a ball for each
                // Pokemon, a grey dot for an empty place; sprites, taken without their
                // background), three over three with room between them. Each is cut on its
                // own, 19 pixels apart from x 3 (both games; cutting three at a time put the
                // second three a pixel off and clipped their tops; the outer pixel all round is
                // left out, part of the outline anyway), and drawn without its dark
                // outline (0x383030 in Platinum, 0x414141 in SoulSilver), which showed as a
                // grey ring on the panel: the panel shows through it instead.
                const float partyX = innerX + 2 * (cellW + gap), partyW = innerW - 2 * (cellW + gap);
                const uint8_t drop = LAYER_BG0 | LAYER_BG1 | LAYER_BG2 | LAYER_BG3 | LAYER_BACKDROP;
                const float ball = 17, ballGapX = 4, ballGapY = 4; // (source pixels)
                const float ps = std::min(partyW / (3 * ball + 2 * ballGapX), (rowH - 1) / (2 * ball + ballGapY));
                const float px = partyX + (partyW - (3 * ball + 2 * ballGapX) * ps) / 2;
                const float py = rowY + (rowH - (2 * ball + ballGapY) * ps) / 2;
                for (int i = 0; i < 6; i++)
                {
                    put(4 + 19 * i, 5, (int)ball, (int)ball, px + (i % 3) * (ball + ballGapX) * ps, py + (i / 3) * (ball + ballGapY) * ps, ps);
                    sc.items.back().drop = drop;
                    sc.items.back().keys[0] = 0x383030;
                    sc.items.back().keys[1] = 0x414141;
                }
            }
            else if (moves)
            {
                // The four moves two by two, each its button's rows 9-46 of 54 (name, type
                // and PP, between the frame's rounded corners), widened with the plain
                // columns just inside its sides. There is no room for the CANCEL bar; B
                // cancels.
                const float cellW = (innerW - gap) / 2;
                static const int slotX[4] = { 1, 129, 1, 129 }, slotY[4] = { 25, 25, 89, 89 };
                for (int i = 0; i < 4; i++)
                {
                    // (Platinum's: the button inside its outline, its pale middle kept, the dark
                    // band just inside its sides repeated.)
                    const Cut c = pt.on ? Cut{ slotX[i] + 2, slotY[i] + 10, 122, 40, slotX[i] + 14, slotX[i] + 112, slotX[i] + 5, 4 }
                                        : Cut{ slotX[i], slotY[i] + 9, 126, 38, slotX[i] + 15, slotX[i] + 109, slotX[i] + 12, 3 };
                    button(c, innerX + (i & 1) * (cellW + gap), (i >> 1) ? row2Y : rowY, (i & 1) ? innerW - cellW - gap : cellW, LAYER_BG2);
                }
            }
            // The chosen button is outlined in white and the others are shaded, so that the
            // choice shows at a glance on any of the buttons (a red outline was lost around the
            // red FIGHT button, and a thin one was hard to see on a TV). (The game's own cursor
            // is not used by the panel; the keys that would bring up its red corners do not
            // reach the game.)
            std::vector<Element> shades;
            for (size_t k = 0; k < outlined.size(); k++)
            {
                const bool chosen = (int)k == battleSel;
                Element& el = sc.items[outlined[k]];
                el.border = true;
                el.borderColor = chosen ? 0xFFFFFF : 0x101218;
                // (Outlines are drawn outside the buttons: 2 base pixels fits in the gap of 4
                // between buttons and the panel's margins.)
                el.borderWidth = chosen ? 16 : 6;
                if (!chosen)
                {
                    // (A translucent black over the whole button, its backing's size: the
                    // pieces themselves overlap, and made translucent they would show stripes.)
                    Element shade = el;
                    shade.border = false;
                    shade.keys[0] = 0x000000;
                    shade.alpha = 120;
                    shades.push_back(shade);
                }
            }
            sc.items.insert(sc.items.end(), shades.begin(), shades.end());
        }
        else if (!pt.dp && red(128, 64) && blue(128, 136) && !blue(128, 166) && !orange(40, 160))
        {
            // The Yes / No panel ("Would you like to give a nickname?" after a catch): only the two
            // buttons, at the right above the message bar, so the caught Pokemon and the message
            // stay in sight (the whole touch screen pasted at the lower left covered them).
            sc.name = "battle-yesno";
            const float viewR = 128 + viewWidth / 2;
            const float scale = viewWidth < 300 ? 0.4f : 0.5f, w = 244 * scale, h = 60 * scale, gap = 4;
            const float x = viewR - w - 4, y1 = 144 - 2 * h - gap - 4;
            put(6, 35, 244, 60, x, y1, scale);
            put(6, 107, 244, 60, x, y1 + h + gap, scale);
            for (size_t k = sc.items.size() - 2; k < sc.items.size(); k++) sc.items[k].border = true;
        }
        else if (target || viewWidth < 300 || battleUnknown >= 20)
        {
            sc.name = target ? "battle-target" : "battle-menu";
            float scale = std::min((126 - L) / 256, 98.0f / 192);
            sc.items.push_back({ 1, 0, 0, 256, 192, L + 1, 144 - 192 * scale, scale, 0, 255, false });
            sc.items.back().border = !AutoFocus::Blank(screens[1].pixels);
        }
        return sc;
    };
    auto isRoyalBluePrompt = [](const ScreenImage* screens, int& outScr) -> bool {
        if (!screens || !screens[0].pixels || !screens[1].pixels) return false;
        auto isRoyalBlue = [](u32 c) {
            const int r = (int)((c >> 16) & 0xFF), g = (int)((c >> 8) & 0xFF), b = (int)(c & 0xFF);
            return b >= 180 && r <= 32 && g <= 32;
        };
        const bool topBlank = AutoFocus::Blank(screens[0].pixels);
        const bool botBlank = AutoFocus::Blank(screens[1].pixels);
        if (topBlank == botBlank) return false;
        const int blankScr = topBlank ? 0 : 1;
        const int activeScr = 1 - blankScr;
        const u32 bg = screens[blankScr].pixels[0] & 0xFFFFFFu;
        if (!isRoyalBlue(bg)) return false;
        const u32* px = screens[activeScr].pixels;
        for (int y = 0; y < 192; y += 8)
            if ((px[y * 256 + 1] & 0xFFFFFFu) != bg || (px[y * 256 + 254] & 0xFFFFFFu) != bg)
                return false;
        outScr = activeScr;
        return true;
    };
    auto pickSceneBw2 = [&](float viewWidth, const ScreenImage* screens) {
        g_ptDexBtns = false;
        Scene sc;
        sc.smartEdges = true;
        auto only = [&](const char* name, int screen) {
            sc.name = name;
            sc.items = { FullScreen(screen) };
        };
        const bool wideView = viewWidth >= 300;
        // The world is widened on any view wider than the DS's own (3:2 screens showed it 4:3
        // with black bars beside it); wideView still decides where menus and buttons go, which
        // needs the room.
        const bool worldWide = viewWidth > 256.5f;
        // A panel of touch-screen controls in the lower right corner of the view, below the
        // player's HP box (whose numbers end at y 132), over the empty right part of the
        // message box, keeping the game's own arrangement so that the D-pad moves the
        // highlight where it looks like it should.
        auto cornerPanel = [&](Element crop, float scale) {
            const float pad = 2;
            const float w = crop.sw * scale, h = crop.sh * scale;
            const float x = (wideView ? 128 + viewWidth / 2 : 256.0f) - w - pad - 2;
            const float y = 192 - h - pad - 1;
            sc.items.push_back(FillRect(x - pad, y - pad, (int)(w + 2 * pad), (int)(h + 2 * pad), 0x14141C));
            sc.items.back().border = true;
            crop.dx = x;
            crop.dy = y;
            crop.scale = scale;
            sc.items.push_back(crop);
        };
        // The edges of the view the bottom screen fills when it stands against the right edge.
        const float viewLeft = 128 - viewWidth / 2, viewRight = 128 + viewWidth / 2;
        // Platinum's screens other than battles and the overworld (frontend/platinum.h). False
        // for a screen it has no layout for.
        auto ptApp = [&]() {
            auto ran = [&](int f) { return funcWatch.Ran(f, 2); };
            // One screen at full height, the bars beside it in colours from its edges.
            auto alone = [&](const char* name, int screen) {
                only(name, screen);
                sc.softBars = true;
            };
            if (ran(pt.party))
            {
                // The top screen; the touch screen only has Poke Balls. (Its edges are bands of
                // blue that would turn to streaks: one blue beside it instead.)
                only("party", 0);
                sc.bgScreen = 0;
                sc.bgX = 1;
                sc.bgY = 140;
            }
            else if (ran(pt.bag)) alone("bag", 0);       // the touch screen: the pockets, which LEFT and RIGHT reach
            else if (ran(pt.summary)) alone("summary", 0);
            else if (ran(pt.options)) alone("options", 0);
            else if (ran(pt.journal)) alone("journal", 0);
            else if (ran(pt.moveReminder)) alone("move-reminder", 0);
            else if (ran(pt.townMap)) alone("map", 0);   // the touch screen: a zoom button
            else if (ran(pt.dex))
            {
                // The list beside its three buttons (SEARCH, SWITCH, CHECK), not the Poke Ball:
                // a click on the ball was turning it and scrolling the list. Y, X and A still
                // press those buttons. A page (no list buttons) keeps both screens.
                g_ptDexBtns = wideView && screens && PtFuncs::DexListButtons(screens[1].pixels);
                if (g_ptDexBtns)
                {
                    // List beside SEARCH / SWITCH / CHECK. B QUIT sits on the touch screen's
                    // top right (over the ball we dropped); a 140-wide crop clips it to "B Q",
                    // so it is cut out and placed in the empty header above SEARCH. The list
                    // is cropped to its scrollbar, its header grey continues across the button
                    // bar, and the buttons overlap by one pixel, so the join is not a hairline.
                    const int quitX = 114, quitW = 52, quitH = 16, btnW = 140, listW = 253;
                    Element list = Crop(0, 0, 0, listW, 192);
                    Element body = Crop(1, 0, quitH, btnW, 192 - quitH);
                    Element quit = Crop(1, quitX, 0, quitW, quitH);
                    Element bar = Crop(0, listW - 2, 0, 2, quitH);
                    const float k = std::min(1.0f, viewWidth / (float)(listW + btnW));
                    const float L = 128 - (listW + btnW) * k / 2;
                    const float dy = 96 - 192 * k / 2;
                    list.scale = body.scale = quit.scale = bar.scale = k;
                    list.dx = L;
                    body.dx = L + listW * k - k;
                    bar.dx = body.dx;
                    quit.dx = body.dx + 10 * k;
                    list.dy = bar.dy = quit.dy = dy;
                    body.dy = dy + quitH * k;
                    bar.stretchX = (btnW + 1) / 2.0f;
                    list.crisp = body.crisp = quit.crisp = bar.crisp = true;
                    sc.name = "pokedex";
                    sc.items = { list, bar, body, quit };
                }
                else
                    sc = Stack("pokedex", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
            }
            else if (ran(pt.trainerCard))
                // The card and its badges.
                sc = Stack("trainer-card", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
            else if (ran(pt.box))
                sc = Stack("pc-box", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
            else if (ran(pt.naming))
                // The question (the top screen's message box) above the name and the keyboard.
                sc = Stack("naming", { Crop(0, 0, 144, 256, 48), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
            else if (ran(pt.evolution) || ran(pt.eggHatch)) alone("evolution", 0);
            else if (ran(pt.intro))
            {
                // A new game's introduction: Professor Rowan, his words and the pages on the
                // controls are all on the top screen; the touch screen only has a pattern, except
                // for his two questions answered by a touch (PtFuncs::IntroTouch). For those, the
                // YES / NO buttons or the Poke Ball are cut out of the touch screen and stand at
                // the right edge of the view, above the message box (y 144 on), touchable.
                alone("intro", 0);
                const int touch = screens ? PtFuncs::IntroTouch(screens[1].pixels) : 0;
                if (touch)
                {
                    Element crop = touch == PtFuncs::INTRO_YESNO ? Crop(1, 94, 64, 54, 74) : Crop(1, 56, 24, 146, 148);
                    const float scale = touch == PtFuncs::INTRO_YESNO ? 1.0f : 0.6f;
                    const float pad = 2, w = crop.sw * scale, h = crop.sh * scale;
                    const float x = (wideView ? viewRight : 256.0f) - w - pad - 2, y = 72 - h / 2;
                    sc.items.push_back(FillRect(x - pad, y - pad, (int)(w + 2 * pad), (int)(h + 2 * pad), 0x14141C));
                    sc.items.back().border = true;
                    crop.dx = x;
                    crop.dy = y;
                    crop.scale = scale;
                    sc.items.push_back(crop);
                    sc.name = "intro-touch";
                }
            }
            else if (ran(pt.mainMenu))
            {
                const bool topBlank = screens && AutoFocus::Blank(screens[0].pixels);
                const bool botBlank = screens && AutoFocus::Blank(screens[1].pixels);
                const int scr = (topBlank && !botBlank) ? 1 : 0;
                only("launch-menu", scr);
                if (wideView) { sc.bgScreen = scr; sc.bgX = 1; sc.bgY = 8; }
            }
            else if (ran(pt.starter))
            {
                // The briefcase on the grass, in 3D: widened like the world.
                only("starter", 0);
                sc.wide = worldWide;
            }
            else return false;
            return true;
        };
        if (cgearHidden)
        {
            // CONTINUE, while the C-Gear's question is answered unseen (see where keys are
            // sent to the game): black, as the fade out of the start menu ends.
            sc.name = "continue";
            sc.items = { FillRect(viewLeft - 1, 0, (int)viewWidth + 3, 192, 0x000000) };
            return sc;
        }
        if (focus.manualFlip)
            // The player asked for the other screen (right stick click, F1): an escape hatch
            // for whatever a layout leaves out.
            only("manual", focus.wantBottom ? 0 : 1);
        else if ((pt.on && funcWatch.Ran(pt.naming, 2)) || funcWatch.Ran(bw2.nameEntry, 2))
            // The keyboard, below the question it answers. Ahead of the battles: naming a
            // Pokemon just caught opens the keyboard while the battle still runs underneath,
            // and the battle's layout then hid the keyboard, leaving nothing to answer with
            // (GitHub #63).
            sc = Stack("naming", { Crop(0, 0, 144, 256, 48), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (pt.on && funcWatch.Ran(pt.battle, 2))
        {
            // Platinum: a battle. Its Bag and party are touch-screen pages; its commands and
            // moves are SoulSilver's, drawn alike (gen4BattleInput); otherwise the top screen,
            // its background continued to the view's edges (battlewide.h).
            const bool bottomBlank = !screens || AutoFocus::Blank(screens[1].pixels);
            if (funcWatch.Ran(pt.battleBag, 2) || funcWatch.Ran(pt.battleParty, 2))
                only("battle-submenu", 1);
            else if (screens && (funcWatch.Ran(pt.battleInput, 2) || (frame < battleStripUntil && !bottomBlank)))
                sc = gen4BattleInput(viewWidth, screens);
            else
            {
                only("battle", 0);
                sc.edgeFill = true;
            }
        }
        else if (pt.on && funcWatch.Ran(pt.saving, 8) && lastKnownBw2Frame)
            // Platinum writing its save: for a few seconds nothing else runs, not even the
            // overworld; the layout that was up stays.
            return lastKnownBw2;
        else if (pt.on && ptApp())
            ; // Platinum's other screens (ptApp, above)
        else if (pt.on && funcWatch.Ran(pt.field, 16))
        {
            // The overworld, the X menu and anything else over it on the top screen, the
            // world widened; the Poketch on the touch screen is left out (the right stick
            // click shows it).
            only("top", 0);
            sc.wide = worldWide;
            sc.weatherObj = pt.Weather(funcWatch, 4); // rain, snow, ...: repeated to the view's edges
            if (wideView && funcWatch.Ran(pt.startMenu, 2))
            {
                // The X menu (its box x 154-253, y 0-181 of the top screen) stands against the
                // view's right edge, as the game has it against the screen's, with the world
                // where it was.
                sc.name = "start-menu";
                Element& top = sc.items[0];
                top.holeCount = 1;
                const int box[4] = { 152, 0, 256, 184 };
                std::copy(box, box + 4, top.holes[0]);
                Element m = Crop(0, box[0], box[1], box[2] - box[0], box[3] - box[1]);
                m.dx = viewRight - (box[2] - box[0]);
                m.dy = box[1];
                m.drop = LAYER_3D | LAYER_BACKDROP;
                m.crisp = true;
                m.wideOnly = true;
                sc.items.push_back(m);
            }
        }
        else if (funcWatch.Ran(bw2.battle, 2) && (funcWatch.Ran(bw2.battleList, 2) || funcWatch.Ran(bw2.battleBag, 2)))
            // The party (after POKEMON, or to send out the next one after fainting) or the Bag:
            // a whole touch-screen page, shown as it is.
            only("battle-list", 1);
        else if (funcWatch.Ran(bw2.battle, 2) && (funcWatch.Ran(bw2.battleChoice, 4) ||
            funcWatch.Ran(bw2.battleYesNo, 4) || funcWatch.Ran(bw2.battleYesNoPoll, 1)))
            sc = BattleChoiceScene(viewWidth);
        else if (funcWatch.Ran(bw2.battle, 2))
        {
            // The battle is drawn in 3D on the top screen, so the widescreen renderer shows
            // more of the arena; the messages are 2D and stay where they are.
            only("battle", 0);
            sc.wide = worldWide;
            // A single battle on a wide view: the HP boxes keep the game's own places but against
            // the view's edges, as the game has them against the screen's: the enemy's in the
            // upper left, the player's in the lower right, above the touch-screen panel. Where
            // they were, the wide arena shows. A double, triple or rotation battle keeps the
            // game's own places.
            int kind = 0; // 1 single, 2 another kind, 0 not seen (a snapshot loaded mid-battle)
            uint32_t seen = 0;
            const int setups[4] = { bw2.setupSingle, bw2.setupDouble, bw2.setupTriple, bw2.setupRotation };
            for (int k = 0; k < 4; k++)
                if (funcWatch.LastFrame(setups[k]) > seen)
                {
                    seen = funcWatch.LastFrame(setups[k]);
                    kind = k == 0 ? 1 : 2;
                }
            for (int f : bw2.setupOther)
                if (funcWatch.LastFrame(f) > seen) { seen = funcWatch.LastFrame(f); kind = 2; }
            // A setup from before the overworld last ran was an earlier battle's: this one started
            // some other way (Black and White's multi battles, with a partner, have no named setup)
            // and is told by its boxes below, not taken for the last battle's kind (GitHub #112).
            if (kind && funcWatch.LastFrame(bw2.fieldmap) > seen) kind = 0;
            if (!kind && screens && screens[0].flags)
            {
                // Not seen: a single battle has one box at each of these places.
                auto height = [&](int x0, int y0, int x1, int y1) {
                    int top = 999, bottom = -1;
                    for (int y = y0; y < y1; y++)
                        for (int x = x0; x < x1; x++)
                        {
                            const uint8_t cl = LayerClass(screens[0].flags[y * 256 + x]);
                            if (cl != LAYER_3D && cl != LAYER_BACKDROP) { top = std::min(top, y); bottom = std::max(bottom, y); }
                        }
                    return bottom - top + 1;
                };
                const int enemyH = height(0, 0, 128, 100), mineH = height(128, 60, 256, 142);
                kind = enemyH > 0 && enemyH <= 32 && mineH > 0 && mineH <= 34 ? 1 : 2;
            }
            // (The compositor leaves the boxes where they are in any frame without the wide arena.)
            // The player's box is lifted this much, to clear the corner panel's frame.
            constexpr int BattleBoxLift = 4;
            // How much of a part of the top screen is 2D, in tenths: where the HP boxes are, some
            // of it; none when the boxes are not shown (the screen going black into an evolution,
            // where the wide arena can still show the last picture through the holes); nearly all
            // under a layer over the whole screen. The boxes move while either side has some (a
            // side whose Pokemon have all fainted has none) and neither is covered.
            auto tenths2D = [&](int x0, int y0, int x1, int y1) {
                if (!screens || !screens[0].flags) return 5;
                int n = 0;
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++)
                    {
                        const uint8_t cl = LayerClass(screens[0].flags[y * 256 + x]);
                        n += cl != LAYER_3D && cl != LAYER_BACKDROP;
                    }
                return n * 10 / ((x1 - x0) * (y1 - y0));
            };
            const int foes2D = tenths2D(0, 4, 124, 70), mine2D = tenths2D(136, 78, 256, 147);
            // (And not with the screen as it is shown black there: the battle fading out into an
            // evolution, with the boxes still in place underneath.)
            auto lit = [&](int x0, int y0, int x1, int y1) {
                if (!screens || !screens[0].pixels) return true;
                int n = 0;
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++)
                    {
                        const uint32_t c = screens[0].pixels[y * 256 + x];
                        n += ((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF) > 48;
                    }
                return n * 20 > (x1 - x0) * (y1 - y0);
            };
            const bool boxesShown = (foes2D >= 1 || mine2D >= 1) && foes2D < 9 && mine2D < 9
                && (lit(0, 4, 124, 70) || lit(136, 78, 256, 147)) && !funcWatch.Ran(bw2.evolution, 2)
                // (Nor while the bars of Poke Balls are up as a trainer battle starts: they cross
                // the boxes' places, and moving those cut the bars into pieces. The battle keeps
                // the screen's own places then, before the boxes come in.)
                && !(funcWatch.Ran(bw2.ballBarTask, 3) || funcWatch.LastFrame(bw2.ballBarCreate) > funcWatch.LastFrame(bw2.ballBarDelete));
            // ... or the top screen darkened or whitened (master brightness): the holes would show
            // the wide arena at full brightness through it.
            const auto& topGpu = topUnitOf() == 0 ? nds->GPU.GPU2D_A : nds->GPU.GPU2D_B;
            const int brightMode = (topGpu.MasterBrightness >> 14) & 3;
            const bool fading = ((brightMode == 1 || brightMode == 2) && (topGpu.MasterBrightness & 0x1F) != 0)
                // (or a brightness effect on the 3D layer, as the frame drawing reads it too)
                || ((topGpu.BlendCnt & 1) && ((topGpu.BlendCnt >> 6) & 3) >= 2 && topGpu.EVY != 0);
            if (wideView && (kind == 1 || kind == 2) && !fading && boxesShown)
            {
                // A single battle: the enemy's box covers x 4-109, y 30-51 of the top screen, the
                // player's x 142-255, y 110-138 (with room for them to shake when hit). A double,
                // triple or rotation battle: the foes' two or three boxes x 4-120, y 8-66, the
                // player's x 140-255, y 82-145 (measured in Black 2 and White 2).
                Element& top = sc.items[0];
                top.holeCount = 2;
                // While the level-up window is open (above the player's box, x 150-255, y 34-132,
                // its last rows over the box) the window moves with the box: the piece starts at
                // its top, or the box would cut through the list of stats.
                bool levelUp = false;
                for (int f : bw2.levelUpWin) levelUp |= funcWatch.Ran(f, 3);
                const bool one = kind == 1;
                const int enemy[4] = { 0, one ? 26 : 4, one ? 116 : 124, one ? 56 : 70 },
                          mine[4] = { one ? 138 : 136, levelUp ? 20 : one ? 106 : 78, 256, one ? 142 : 147 };
                std::copy(enemy, enemy + 4, top.holes[0]);
                std::copy(mine, mine + 4, top.holes[1]);
                // A side whose boxes are gone keeps its place: while a Poke Ball is thrown the
                // camera turns to the foe and the player's box is put away, and the ball, its
                // shadow and the shakes land inside that box's place, where a moved piece would cut
                // the ball in two and show its other half at the view's edge. (A box covers more
                // than a tenth of its side's area; the ball and its sparkles far less.) The piece
                // stays in the list with no size, so that the Black and White layouts
                // (frontend/bw1.h) still find each side's piece where they look for it.
                if (foes2D < 1) std::fill(top.holes[0], top.holes[0] + 4, 0);
                if (mine2D < 1 && !levelUp) std::fill(top.holes[1], top.holes[1] + 4, 0);
                // (The enemy's box starts 4 pixels in from the left edge of its piece, as from the
                // screen's; the player's runs to the right edge of its piece.)
                Element e = Crop(0, enemy[0], enemy[1], enemy[2] - enemy[0], enemy[3] - enemy[1]);
                e.dx = viewLeft;
                e.dy = enemy[1];
                e.drop = LAYER_3D | LAYER_BACKDROP;
                e.crisp = true;
                e.wideOnly = true;
                if (foes2D < 1) e.sw = e.sh = 0;
                sc.items.push_back(e);
                Element m = Crop(0, mine[0], mine[1], mine[2] - mine[0], mine[3] - mine[1]);
                m.dx = viewRight - (mine[2] - mine[0]);
                m.dy = mine[1] - BattleBoxLift;
                m.drop = LAYER_3D | LAYER_BACKDROP;
                m.crisp = true;
                m.wideOnly = true;
                if (mine2D < 1 && !levelUp) m.sw = m.sh = 0;
                sc.items.push_back(m);
            }
            const bool moves = funcWatch.Ran(bw2.battleMove, 1), command = !moves && funcWatch.Ran(bw2.battleCommand, 1);
            // Choosing the target of a move in a double, triple or rotation battle: the foes'
            // panels above, the player's side below (touch screen rows 22-131).
            const bool target = !moves && !command && funcWatch.Ran(bw2.battleTarget, 1);
            // The touch screen's buttons, as BATTLE BUTTONS in the pause menu says: CORNER or
            // PANEL (Black's are drawn differently: frontend/bw1.h changes the corner panel made
            // here into its own, STRIP among them; Black 2 has no STRIP, which left out the party's
            // balls and did not look good). A battle with two or three Pokemon on each side has
            // as many HP boxes down the right, the lowest one ending at row 145, which the corner
            // panel would cover: it always has the panel, in the message box's band below them.
            int style = bw1.on || !wideView || !screens ? 0 : cfg.battleButtons;
            if (wideView && screens && !bw1.on && kind == 2) style = 2;
            if ((moves || command || target) && style == 2)
            {
                // PANEL: the corner panel's piece as tall as the message box (rows 147-189),
                // against the view's right edge.
                Element c = moves ? Crop(1, 0, 30, 256, 98) : target ? Crop(1, 0, 22, 256, 110) : Crop(1, 0, 78, 256, 114);
                c.scale = 43.0f / c.sh;
                c.dx = viewRight - 2 - c.sw * c.scale;
                c.dy = 147;
                c.border = true;
                sc.items.push_back(c);
            }
            else if (moves)
                cornerPanel(Crop(1, 0, 30, 256, 98), 0.5f);   // the four moves, two by two (49 high)
            else if (command)
                cornerPanel(Crop(1, 0, 78, 256, 114), 0.44f); // FIGHT above BAG, RUN and POKEMON (50 high)
            else if (target)
                cornerPanel(Crop(1, 0, 22, 256, 110), 0.45f); // the targets (50 high)
        }
        else if (funcWatch.Ran(bw2.save, 8) || (funcWatch.Ran(bw2.saveWrite, 8) && !strcmp(lastKnownBw2.name, "save")))
        {
            // Saving from the X menu: the question, YES / NO, the card of the saved game and
            // the progress of the save are all on the touch screen (the top one keeps the
            // overworld, with a save icon over the player, and the top of a message box with an
            // arrow pointing down). Shown as the overworld with the message box along its
            // bottom, where the game's other messages are, and the rest of the touch screen as a
            // panel in the upper right corner. (While the save is written the game runs nothing
            // else for more than a second: the layout stays, rather than the two screens side
            // by side popping up for that time, as they did.)
            only("save", 0);
            sc.wide = worldWide;
            sc.weatherObj = weatherParticles();
            if (worldWide) sc.items[0].drop = LAYER_BG1; // the strip pointing at the other screen (as in the X menu)
            SaveScreenPieces(sc, wideView, viewRight, screens);
        }
        else if (funcWatch.Ran(bw2.fieldMenu, 8)) // (it skips a few frames while the menu opens)
        {
            // The menu's buttons at the right edge, mostly beside the overworld, in the game's
            // own grid of two columns, so that the D-pad moves the highlight where it looks
            // like it should.
            only("start-menu", 0);
            sc.wide = worldWide;
            sc.weatherObj = weatherParticles();
            // The strip along the bottom of the top screen (BG1, with an arrow down) only says
            // to look at the other screen; without it the overworld shows there instead (only where
            // the world is widened: a 4:3 view has nothing under it, and showed a black band).
            if (worldWide) sc.items[0].drop = LAYER_BG1;
            // The touch screen holds up to six buttons, two to a row, in a fixed grid: 126 x 44
            // pixels each, rows 48 apart from y = 22. A slot is used when its button's left
            // edge (a light frame) is there; the menu fills the slots row by row.
            struct Slot { Element crop; int row, col; };
            std::vector<Slot> buttons;
            int rows = 0;
            for (int row = 0; row < 3; row++)
                for (int col = 0; col < 2; col++)
                {
                    const int bx = col ? 130 : 2, by = 22 + row * 48;
                    const uint32_t c = screens[1].pixels[(by + 20) * 256 + bx + 2];
                    const int lum = (((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF)) / 3;
                    if (lum > 100)
                    {
                        buttons.push_back({ Crop(1, bx, by, 126, 44), row, col });
                        rows = row + 1;
                    }
                }
            // (None drawn: the menu is opening or closing. The overworld alone then.)
            if (!buttons.empty())
            {
                const float scale = wideView ? 0.45f : 0.4f, gap = 2, pad = 3;
                const float bw = 126 * scale, bh = 44 * scale;
                const float w = 2 * bw + gap, h = rows * bh + (rows - 1) * gap;
                const float x = (wideView ? 128 + viewWidth / 2 : 256.0f) - w - pad - 2;
                const float y = (192 - h) / 2;
                sc.items.push_back(FillRect(x - pad, y - pad, (int)(w + 2 * pad), (int)(h + 2 * pad), 0x14141C));
                sc.items.back().border = true;
                for (Slot b : buttons)
                {
                    b.crop.dx = x + b.col * (bw + gap);
                    b.crop.dy = y + b.row * (bh + gap);
                    b.crop.scale = scale;
                    sc.items.push_back(b.crop);
                }
            }
        }
        else if (funcWatch.Ran(bw2.field, 16))
        {
            only("top", 0);
            sc.wide = worldWide;
            sc.weatherObj = weatherParticles();
        }
        else if (funcWatch.Ran(bw2.bag, 2))
            sc = BagScene(viewWidth, screens);
        else if (funcWatch.Ran(bw2.options, 2))
            // The explanation of the chosen option (a box near the bottom of the other screen)
            // above the list of options.
            sc = Stack("options", { Crop(0, 0, 146, 256, 44), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (funcWatch.Ran(bw2.summary, 2))
            // Both pages (memo and details; stats and moves) use both screens.
            sc = Stack("summary", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (funcWatch.Ran(bw2.box, 2))
            // The chosen Pokemon's card (moves, ability, item) beside the box.
            sc = Stack("pc-box", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (funcWatch.Ran(bw2.dexOpen, 2) ||
                 (funcWatch.Ran(bw2.dexApp, 2) && !funcWatch.Ran(bw2.dexList, 2) && !funcWatch.Ran(bw2.dexEntry, 2)))
            // The opening: only the Poke Ball, filling the view, until the list takes over.
            Bw2DexCover(sc, viewWidth, screens);
        else if (funcWatch.Ran(bw2.dexEntry, 2))
            only("pokedex-entry", 1); // the other screen is an empty grid
        else if (funcWatch.Ran(bw2.dexList, 2))
        {
            // The list runs on from the top screen into the bottom one: one column, as on the DS,
            // with the background carried on to the edges of a wide view.
            sc = Stack("pokedex-list", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
            if (viewWidth > 256) Bw2DexSides(sc, viewWidth);
        }
        else if (funcWatch.Ran(bw2.townMap, 2))
            // The map (the place's name is on its own banner); the other screen's card of
            // flavour text is one press away (the escape hatch above).
            only("town-map", 1);
        else if (funcWatch.Ran(bw2.party, 2))
            only("party", 1);         // the top screen only has a backdrop
        else if (funcWatch.Ran(bw2.trainerCard, 2))
            only("trainer-card", 1);  // likewise
        else if (funcWatch.Ran(bw2.startMain, 2) && !funcWatch.Ran(bw2.startContinue, 2))
        {
            // The start menu: its list (the top screen) beside the saved game's cards (the
            // bottom one), across the whole view on the dark grey of the menu's own background
            // (merged.h, CleanMenu): the list's buttons without the Poke Ball and stripes behind
            // them (BG3), the cards without the stripes (BG2). The list goes on below the screen
            // (the DS shows its eighth entry cut in half), and so does the lower card: both are
            // drawn on below the screens (belowscreen.h). (After CONTINUE, the screens with the
            // C-Gear's questions are shown whole, below.)
            // The list: eight entries 24 rows apart from row 16 (x 33-223), the last one below
            // the screen. The cards: the saved game's (rows 15-114) and the key system's (from
            // row 117), which runs off the bottom of the screen and is never drawn further: it
            // is cut below its text and closed with the saved game's card's bottom edge.
            const int extra = 16;
            const bool regionalMenu = RegionalProfiles::Find(gameCode.c_str()) != nullptr || gameCode == "IRBS" || gameCode == "IRES" || gameCode == "IRDS"; // (Spanish Gen 5: as when they had profiles)
            // Keep complete rows for the new profiles: German labels exceed the English crop.
            Element list = Crop(0, regionalMenu ? 0 : 32, 15, regionalMenu ? 256 : 194, 193);
            Element cards = Crop(1, regionalMenu ? 0 : 22, 14, regionalMenu ? 256 : 214, 166);
            Element closing = Crop(1, regionalMenu ? 0 : 22, 109, regionalMenu ? 256 : 214, 6);
            list.drop = cards.drop = closing.drop = LAYER_BACKDROP;
            sc = CleanMenu("launch-menu", { list, cards }, viewWidth, 0x1c1c1c);
            // The key system's card is only there once the game has it to show (not in a new
            // save): without it there is nothing to close, and the closing edge would stand
            // alone under the saved game's card. It is there when anything other than the
            // background's own stripes (each row's colour at the screen's left edge) is drawn
            // where the card would be.
            bool keyCard = false;
            if (screens)
                for (int y = 120; y < 166 && !keyCard; y += 2)
                    for (int x = 30; x < 226; x += 4)
                        if (screens[1].pixels[y * 256 + x] != screens[1].pixels[y * 256 + 4]) { keyCard = true; break; }
            if (keyCard)
            {
                const Element& c = sc.items.back();
                closing.scale = c.scale;
                closing.dx = c.dx;
                closing.dy = c.dy + c.sh * c.scale;
                closing.crisp = true;
                sc.items.push_back(closing);
            }
            sc.extraRows[0] = extra;
            sc.redrawSkip[0] = 1 << 3;   // the list without the Poke Ball and stripes (BG3)
            sc.redrawUnscroll[0] = 2;     // the list whole, also when the game has scrolled it
            sc.redrawSkip[1] = 1 << 2;   // the cards without the stripes (BG2)
        }
        else if (funcWatch.Ran(bw2.nameEntry, 2))
            // The keyboard, below the question it answers ("Your name?", in the message box at
            // the bottom of the other screen).
            sc = Stack("naming", { Crop(0, 0, 144, 256, 48), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (funcWatch.Ran(bw2.intro, 2))
        {
            // A new game's introduction: everything (the professor, the questions, the choice
            // between the two characters) is on the top screen; the other only has a pattern.
            only("intro", 0);
            sc.softBars = true;
        }
        else
        {
            int blueScr = -1;
            if (pt.on && isRoyalBluePrompt(screens, blueScr))
            {
                only("delete-save", blueScr);
                if (wideView) { sc.bgScreen = blueScr; sc.bgX = 1; sc.bgY = 8; }
                lastKnownBw2 = sc;
                lastKnownBw2Frame = funcWatch.CurrentFrame();
                return sc;
            }
            // Nothing recognised. Mostly a moment between screens (a fade, a button pressed in
            // battle) in which none of the watched functions runs: the last layout stays for
            // up to 45 frames. After that this is a screen without a layout of its own, and
            // both screens are shown side by side, so nothing is hidden.
            if (lastKnownBw2Frame && funcWatch.CurrentFrame() - lastKnownBw2Frame <= 45)
                return lastKnownBw2;
            // Both screens one colour (a fade to black or white between two screens, however
            // long): the last layout stays, rather than the two screens side by side popping up.
            const bool topBlank = screens && AutoFocus::Blank(screens[0].pixels);
            const bool bottomBlank = screens && AutoFocus::Blank(screens[1].pixels);
            if (lastKnownBw2Frame && topBlank && bottomBlank)
                return lastKnownBw2;
            if (topBlank && bottomBlank)
            {
                // (Both one colour before any known screen, as the game starts: that colour
                // over the whole view.)
                only("one-screen", 0);
                sc.bgScreen = 0;
                return sc;
            }
            // One screen with nothing on it (one colour), as in the logos and the opening
            // before the title screen: the other one alone at full size, the bars beside it
            // in soft colours from its edges (white beside a white logo). A change between that and both screens waits until
            // it has lasted 6 frames, so that a screen fading out first does not flash a layout.
            static int shownAlone = -1, wantAlone = -1;
            static uint32_t wantSince = 0;
            const int alone = topBlank == bottomBlank ? -1 : topBlank ? 1 : 0;
            const uint32_t now = funcWatch.CurrentFrame();
            if (alone != wantAlone)
            {
                wantAlone = alone;
                wantSince = now;
            }
            if (wantAlone != shownAlone && now - wantSince >= 6) shownAlone = wantAlone;
            if (shownAlone >= 0)
            {
                only("one-screen", shownAlone);
                // Soft bars from its edges where those are plain (a logo on white or black);
                // beside a picture (the opening's painted movie) they would be streaks of its
                // edge colours: black bars there, as around any film.
                bool plainEdges = true;
                if (screens && screens[shownAlone].pixels)
                    for (int side = 0; side < 2 && plainEdges; side++)
                    {
                        int lo = 255 * 3, hi = 0;
                        for (int y = 0; y < 192; y++)
                        {
                            const uint32_t c = screens[shownAlone].pixels[y * 256 + (side ? 255 : 0)];
                            const int l = ((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF);
                            lo = std::min(lo, l);
                            hi = std::max(hi, l);
                        }
                        plainEdges = hi - lo <= 90;
                    }
                sc.bgScreen = plainEdges ? shownAlone : -1;
                sc.bgX = 0;
                sc.bgY = 0;
                sc.softBars = plainEdges;
                return sc;
            }
            // (Platinum: a moment of an event in the overworld in which its own function stops for
            // a little longer, a fade with only a message on the top screen: the last layout up
            // to 2 seconds after the overworld last ran.)
            if (pt.on && lastKnownBw2Frame && funcWatch.Ran(pt.field, 120))
                return lastKnownBw2;
            sc = Stack("spread", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
            return sc;
        }
        lastKnownBw2 = sc;
        lastKnownBw2Frame = funcWatch.CurrentFrame();
        return sc;
    };

    auto pickScene = [&](bool cursorInUse, float viewWidth, const ScreenImage* screens) {
        Scene sc;
        g_dexShown = 0;
        auto only = [&](const char* name, int screen) {
            sc.name = name;
            sc.items = { FullScreen(screen) };
        };
        if (singleView())
        {
            // The game has put everything on the visible screen: the world is widened on a wide
            // view, a battle's edges are continued, and any other screen's bars take its colours.
            only("single", 0);
            if (sectionActive("OVY_12"))
            {
                sc.name = "battle";
                // The bag and party screens are 4:3 pages: no scene to continue past their edges.
                sc.edgeFill = viewWidth >= 300 && !singleScreenFlag[3];
                // The ROM says which command panel is up (1 main, 2 fight only, 4 moves) and what
                // is chosen. On a wide view they stand as a strip along the bottom, as in the
                // recomp of the original game, with the scene above left alone.
                const int menu = singleScreenFlag[1], sel = singleScreenFlag[2];
                if (menu != stripPubMenu || sel != stripPubSel) { stripPubMenu = menu; stripPubSel = sel; stripSel = sel; }
                // Same moves as the ROM's main menu: left/right along the row, up/down between rows of 2.
                if (menu == 1 || menu == 2)
                    for (char k : stripNav)
                        stripSel = k == 'L' ? std::max(0, stripSel - 1) : k == 'R' ? std::min(3, stripSel + 1)
                                 : k == 'U' ? (stripSel >= 2 ? stripSel - 2 : stripSel)
                                            : (stripSel < 2 ? stripSel + 2 : stripSel);
                stripNav.clear();
                const int shown = (menu == 1 || menu == 2) ? stripSel : sel;
                if (viewWidth >= 300 && (menu == 1 || menu == 2 || menu == 4))
                {
                    const float L = 128 - viewWidth / 2;
                    sc.name = menu == 4 ? "battle-moves" : "battle-cmd";
                    sc.items.push_back(FillRect(L, 137, (int)viewWidth + 1, 55, 0x20242C));
                    sc.items.push_back(FillRect(L, 137, (int)viewWidth + 1, 1, 0x5A6270));
                    Element label = { 0, 16, 153, 62, 16, L + 4.5f, 139.5f, 1.0f, 0, 255, false };
                    Element label2 = { 0, 16, 169, 80, 16, L + 64.5f, 139.5f, 1.0f, 0, 255, false };
                    if (menu != 4) {
                        sc.items.push_back(FillRect(L + 4, 139, 141, 16, 0xFFFFFF));
                        sc.items.push_back(label);
                        sc.items.push_back(label2);
                    }
                    const size_t firstButton = sc.items.size();
                    const float gap = 6;
                    const bool moves = menu == 4;
                    const int bw = moves ? 78 : 50, bh = moves ? 22 : 18;
                    const float sb = std::min(33.0f / bh, (viewWidth - 8 - 3 * gap) / (4 * bw));
                    float x = 128 - (4 * bw * sb + 3 * gap) / 2;
                    const float y = 156.5f + (33 - bh * sb) / 2;
                    for (int i = 0; i < 4; i++)
                    {
                        const int sx = moves ? 5 + (i & 1) * 80 : 133 + (i & 1) * 52;
                        const int sy = moves ? 141 + (i >> 1) * 24 : 149 + (i >> 1) * 20;
                        Element b = { 0, sx, sy, bw, bh, x, y, sb, 0, 255, false };
                        b.border = true;
                        b.borderColor = i == shown ? 0xF04040 : 0x101218;
                        b.borderWidth = i == shown ? 16 : 6;
                        sc.items.push_back(b);
                        x += bw * sb + gap;
                    }
                    (void)firstButton;
                }
            }
            else
            {
                if (sectionActive("field")) singleFieldFrame = rc_current_frame();
                sc.wide = viewWidth > 256.5f && (fieldActive() || (singleFieldFrame && rc_current_frame() - singleFieldFrame < 20));
                if (sc.wide && screens) sc.weatherObj = MergedParticleWeather(screens[0]);
            }
            return sc;
        }
        auto startMenu = [&]() {
            // (SAVE chosen: its screen, the saved game's orange card, is up on the touch screen
            // while the start menu's task still runs, for a second or two before the save's own
            // functions do: that screen whole, not cut to the menu's panel.)
            if (screens && screens[1].pixels)
            {
                auto orange = [&](int x, int y) {
                    const uint32_t c = screens[1].pixels[y * 256 + x];
                    const int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
                    return r > 200 && g > 100 && g < 190 && b < 110;
                };
                if (orange(40, 20) && orange(20, 60) && orange(236, 20))
                {
                    only("save", 1);
                    return;
                }
            }
            only("start-menu", 0);
            // (Not while the touch screen is black, the menu closing into an application or
            // the save: it was a black box over the world for a few frames.)
            if (screens && screens[1].pixels && AutoFocus::Blank(screens[1].pixels)) return;
            // On a wide view the panel stands at the right edge, mostly beside the overworld.
            const float menuScale = viewWidth >= 300 ? 0.8f : 0.75f;
            const float menuX = viewWidth >= 300 ? 128 + viewWidth / 2 - 161 * menuScale - 2 : 131;
            sc.items.push_back({ 1, 4, 0, 161, 192, menuX, (192 - 192 * menuScale) / 2, menuScale, 0, 255, false });
            sc.items.back().border = !AutoFocus::Blank(screens[1].pixels);
        };

        // The safety net below must not flash up for the few frames in which the field map is
        // not running during a door transition, so its condition has to hold for a while.
        static int spreadFrames = 0;
        const auto topFading = [&]() { return screens && screens[0].pixels && AutoFocus::Blank(screens[0].pixels); };
        // Fly lands with the X menu's task gone quiet and the field map not yet running for about a
        // second, the world already drawn on the top screen: that is not a screen without a layout
        // (the two screens joined at 4:3 flashed up for a second after every Fly).
        static unsigned lastMenuTask = 0;
        if (probeActive(probeStartMenu)) lastMenuTask = rc_current_frame();
        const bool worldAfterMenu = lastMenuTask && rc_current_frame() - lastMenuTask < 900 && screens && screens[0].flags &&
            LayerClass(screens[0].flags[60 * 256 + 128]) == LAYER_3D && LayerClass(screens[0].flags[100 * 256 + 20]) == LAYER_3D;
        if (std::any_of(std::begin(probeTouch), std::end(probeTouch), probeActive) && !fieldActive() && !worldAfterMenu && !topFading() &&
            !appActive("Battle") && !appActive("TitleScreen") && !appActive("IntroMovie") && !appActive("Credits"))
            spreadFrames++;
        else
            spreadFrames = 0;
        if (focus.manualFlip)
            only("manual", focus.wantBottom ? 0 : 1);
        else if (appActive("MainMenu") && viewWidth >= 300)
        {
            // The start menu (CONTINUE with the saved game, NEW GAME, ...) is all on the touch
            // screen; the top one is black. That screen at full height, its plain blue continued
            // to the view's edges instead of black bars.
            only("launch-menu", 1);
            sc.bgScreen = 1;
            sc.bgX = 2;
            sc.bgY = 96;
        }
        else if (appActive("DeleteSave") || appActive("CheckSave"))
        {
            // DeleteSave (UP+SELECT+B) and CheckSave draw the prompt and YES/NO on the top
            // screen over a solid royal-blue backdrop while the bottom screen is plain blue.
            const int scr = (screens && AutoFocus::Blank(screens[0].pixels) && !AutoFocus::Blank(screens[1].pixels)) ? 1 : 0;
            only("delete-save", scr);
            if (viewWidth >= 300) { sc.bgScreen = scr; sc.bgX = 1; sc.bgY = 8; }
        }
        else if (!fieldActive() && !appBottomNow && !appActive("TitleScreen") && !appActive("IntroMovie") && !sectionActive("OVY_12") &&
                 [&]() { int bs = -1; if (!isRoyalBluePrompt(screens, bs)) return false; only("delete-save", bs); if (viewWidth >= 300) { sc.bgScreen = bs; sc.bgX = 1; sc.bgY = 8; } return true; }())
        {
            // Fallback for save-erase/warning sub-tasks whose royal-blue prompt stays on one screen.
        }
        else if (appActive("TitleScreen") && !AutoFocus::Blank(screens[0].pixels) && !AutoFocus::Blank(screens[1].pixels))
            // The title screen (the logo above, Ho-Oh or Lugia flying below): the two side by
            // side, as the other games show theirs, instead of the logo alone. (Not the opening
            // movie: its two screens are one tall picture, the sky above the sea.)
            sc = Stack("title", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (appActive("IntroMovie") && !AutoFocus::Blank(screens[1].pixels))
            // The opening movie: its two screens are one tall picture (the night sky above, the
            // sea with the moon and the legendary bird below, where most of it happens), shown
            // as on a DS, one above the other; the bottom one alone while the top is one colour.
            sc = AutoFocus::Blank(screens[0].pixels) ? Stack("movie", { Crop(1, 0, 0, 256, 192) }, false, viewWidth)
                                                      : Stack("movie", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (appActive("PokemonSummary") && AutoFocus::Blank(screens[0].pixels))
            // Fading in or out: black, not the card's empty frames on black.
            only("summary", 0);
        else if (appActive("PokemonSummary"))
        {
            // The page's card is one tall card split across the screens; its two halves stand
            // side by side after the column with the page's name and the Pokemon's name,
            // picture and item, on the page's colour. The page tabs and the party grid are
            // left out; the D-pad does both. The game frames the card on its right only (it
            // runs off the screen on the left), so the halves are cut from inside that frame
            // and each gets an even frame of its own, with what is drawn on it centred (the
            // moves list, for one, stands left of the middle).
            const uint32_t page = screens[0].pixels[100 * 256 + 1] & 0xFFFFFF;
            const uint32_t frame = 0x414141;
            Element side = Crop(0, 152, 8, 104, 184), upper = Crop(0, 0, 22, 147, 170), lower = Crop(1, 0, 0, 147, 160);
            // The lower half keeps the EXP bar, which overlaps the frame's bottom edge: the
            // edge's shading and its rounded corner are left out around it.
            lower.keys[0] = screens[1].pixels[158 * 256 + 1] & 0xFFFFFF;
            lower.keyRing = 2;
            lower.cutX = 143;
            lower.cutY = 154;
            // A move chosen on the moves page: its category, power, accuracy and description
            // come up beside the list on the lower screen, where the page tabs and the party
            // grid were (GitHub #11). They run off the screen at the right. The stats stay;
            // the details are a fourth panel. On a wide view the four sit in one row, shrunk
            // to fit. On a narrow view two rows are larger: the Pokemon and its stats above,
            // the moves and the details below.
            const uint32_t* lpx = screens[1].pixels;
            const bool moveDetails = (lpx[5 * 256 + 140] & 0xFFFFFF) == frame &&
                (lpx[6 * 256 + 200] & 0xFFFFFF) == frame && (lpx[161 * 256 + 140] & 0xFFFFFF) == frame;
            // Choosing a move to forget for a new one (a TM, a level-up): the new move has a
            // panel of its own below the list and the details have a Cancel button under them,
            // both beyond the card's usual bottom edge.
            const bool learning = moveDetails && (lpx[185 * 256 + 60] & 0xFFFFFF) == frame &&
                (lpx[185 * 256 + 10] & 0xFFFFFF) == frame;
            if (moveDetails)
                lower.sw = 130; // the list and its right edge, not the details beside it
            if (learning)
                lower.sh = 190;
            const float pad = 4, gap = 6, margin = 6, h = 189;
            const int cardW = upper.sw;
            const float card = cardW + 2 * pad;
            const int rowCards = moveDetails ? 3 : 2;
            const float rowW = side.sw + rowCards * card + rowCards * gap;
            const float rowScale = std::min((192 - 2 * margin) / h, (viewWidth - 2 * margin) / rowW);
            const float gridW = card + gap + card;
            const float gridH = h + gap + h;
            const float gridScale = std::min((192 - 2 * margin) / gridH, (viewWidth - 2 * margin) / gridW);
            const bool grid = moveDetails && gridScale > rowScale;
            const float scale = grid ? gridScale : rowScale;
            const float spanW = grid ? gridW : rowW;
            const float spanH = grid ? gridH : h;
            const float left = 128 - spanW * scale / 2;
            const float top = 96 - spanH * scale / 2;
            const float sideX = grid ? left + (card - side.sw) * scale / 2.0f : left;
            const float statsX = grid ? left + (card + gap) * scale : left + (side.sw + gap) * scale;
            const float movesX = grid ? left : statsX + (card + gap) * scale;
            const float detailsX = grid ? statsX : movesX + (card + gap) * scale;
            const float row2 = grid ? top + (h + gap) * scale : top;
            float x = sideX;
            float y = top;
            sc.name = "summary";
            {
                // The name and item boxes run off the screen at the right, and the item box
                // off its bottom too: they are closed with mirrored copies of their left and
                // top edges, and the column's shaded strip at the right is painted over
                // beside them, as is the header's shaded end.
                const uint32_t* px = screens[0].pixels;
                const uint32_t column = px[100 * 256 + 154] & 0xFFFFFF;
                Element back = FillRect(x, y, side.sw, (int)h, column);
                back.scale = scale;
                back.border = true;
                back.borderColor = frame;
                back.borderRadius = 3;
                sc.items.push_back(back);
                auto at = [&](Element e, int sx, int sy) {
                    e.scale = scale;
                    e.dx = x + (sx - 152) * scale;
                    e.dy = y + (sy - 8) * scale;
                    sc.items.push_back(e);
                };
                at(side, 152, 8);
                at(FillRect(0, 0, 10, 16, px[15 * 256 + 153] & 0xFFFFFF), 246, 8);
                auto inBox = [&](int sy) {
                    for (int sx = 156; sx <= 158; sx++)
                        if ((px[sy * 256 + sx] & 0xFFFFFF) == frame) return true;
                    return false;
                };
                for (int sy = 26; sy < 192;)
                {
                    int end = sy;
                    while (end < 192 && inBox(end) == inBox(sy)) end++;
                    if (!inBox(sy)) at(FillRect(0, 0, 4, end - sy, column), 246, sy);
                    sy = end;
                }
                Element right = Crop(0, 152, 26, 6, 166);
                right.flipX = true;
                at(right, 250, 26);
                Element bottom = Crop(0, 152, 156, 98, 2);
                bottom.flipY = true;
                at(bottom, 152, 192);
                Element corner = Crop(0, 152, 156, 6, 2);
                corner.flipX = corner.flipY = true;
                at(corner, 250, 192);
            }
            const float cardX[2] = { statsX, movesX };
            const float cardY[2] = { top, row2 };
            Element* halves[2] = { &upper, &lower };
            for (int half = 0; half < 2; half++)
            {
                Element* e = halves[half];
                x = cardX[half];
                y = cardY[half];
                Element back = FillRect(x, y, cardW + 2 * (int)pad, (int)h, page);
                back.scale = scale;
                back.border = true;
                back.borderColor = frame;
                back.borderRadius = 3;
                sc.items.push_back(back);
                // What is drawn on the card comes in blocks, one above the other with the page's
                // colour between them; each block is centred across the panel, and all of them
                // together top to bottom.
                const uint32_t* px = screens[e->screen].pixels;
                const uint32_t edge = e->keys[0];
                auto drawn = [&](int sx, int sy) {
                    const uint32_t c = px[sy * 256 + sx] & 0xFFFFFF;
                    return c != page && !(sy >= e->sy + e->sh - e->keyRing && c == edge) &&
                        !e->Skips(sx, sy);
                };
                struct Block { int y0, y1, x0, x1; };
                std::vector<Block> blocks;
                int blank = 2;
                for (int sy = e->sy; sy < e->sy + e->sh; sy++)
                {
                    int r0 = cardW, r1 = -1;
                    for (int sx = 0; sx < e->sw; sx++)
                        if (drawn(sx, sy))
                        {
                            r0 = std::min(r0, sx);
                            r1 = sx;
                        }
                    if (r1 < 0)
                    {
                        blank++;
                        continue;
                    }
                    if (blank >= 2 || blocks.empty())
                        blocks.push_back({ sy, sy, r0, r1 });
                    Block& bl = blocks.back();
                    bl.y1 = sy;
                    bl.x0 = std::min(bl.x0, r0);
                    bl.x1 = std::max(bl.x1, r1);
                    blank = 0;
                }
                if (!blocks.empty())
                {
                    const float top = y + (pad + (h - 2 * pad - (blocks.back().y1 + 1 - blocks[0].y0)) / 2.0f) * scale;
                    for (const Block& bl : blocks)
                    {
                        Element piece = *e;
                        piece.sx = bl.x0;
                        piece.sw = bl.x1 - bl.x0 + 1;
                        piece.sy = bl.y0;
                        piece.sh = bl.y1 - bl.y0 + 1;
                        piece.scale = scale;
                        piece.dx = x + (pad + (cardW - piece.sw) / 2.0f) * scale;
                        piece.dy = top + (bl.y0 - blocks[0].y0) * scale;
                        sc.items.push_back(piece);
                        // A box the game runs off the screen or into the card's frame (the
                        // ability, the number of ribbons) gets sides of its own.
                        if (bl.x0 == 0 || bl.x1 == cardW - 1)
                            for (float bx : { piece.dx - 2 * scale, piece.dx + piece.sw * scale })
                            {
                                Element side = FillRect(bx, piece.dy, 2, piece.sh, frame);
                                side.scale = scale;
                                sc.items.push_back(side);
                            }
                    }
                }
            }
            if (moveDetails)
            {
                x = detailsX;
                y = row2;
                Element back = FillRect(x, y, cardW + 2 * (int)pad, (int)h, page);
                back.scale = scale;
                back.border = true;
                back.borderColor = frame;
                back.borderRadius = 3;
                sc.items.push_back(back);
                Element details = Crop(1, 128, 5, 128, learning ? 186 : 158);
                details.scale = scale;
                details.dx = x + (pad + (cardW - details.sw - 2) / 2.0f) * scale;
                details.dy = y + (h - details.sh) / 2.0f * scale;
                sc.items.push_back(details);
                // The panel's right edge is past the screen, so the card closes it.
                Element edge = FillRect(details.dx + details.sw * scale, details.dy, 2, details.sh, frame);
                edge.scale = scale;
                sc.items.push_back(edge);
            }
            sc.bgScreen = 0;
            sc.bgX = 1;
            sc.bgY = 100;
        }
#ifdef VITA_GAME_SGP
        else if (appActive("OptionsMenu") || probeActive(probeSgpSettingsInit) || probeActive(probeSgpGuideInit))
        {
            // Sacred Gold Plus: Plus Options draws exclusively on the top screen (bottom blank/touch off),
            // whereas the Field Guide draws on both top and bottom screens (bottom has touch scrolling).
            const unsigned guideLast = rc_probe_last_frame(probeSgpGuideInit);
            const unsigned settingsLast = rc_probe_last_frame(probeSgpSettingsInit);
            if (guideLast > settingsLast)
                sc = Stack("sgp-guide", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
            else
                only("sgp-settings", 0);
        }
#endif
        else if (appActive("Bag"))
            // The bag screen with the description of the chosen item above it (the box at the
            // bottom of the other screen, rows 142-191; the picture of the bag above it is left
            // out).
            sc = Stack("bag", { Crop(0, 0, 142, 256, 50), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (appActive("PCBox"))
            // The selected Pokemon's info card from the other screen beside the box.
        {
            sc = SideBySide("pc-box", Crop(0, 0, 34, 216, 156), Crop(1, 0, 0, 256, 192), viewWidth);
            sc.bgScreen = 0;
            sc.bgX = 236;
            sc.bgY = 100;
        }
        else if (appActive("Pokedex"))
        {
            // Every Pokedex page fills both screens, so they are joined into one page: as one
            // tall picture for the closed cover (red at both left edges), otherwise as a spread
            // with the entry on the left and the list or controls on the right.
            auto red = [&](int screen) {
                uint32_t c = screens[screen].pixels[100 * 256 + 10];
                return ((c >> 16) & 0xFF) > 180 && ((c >> 8) & 0xFF) < 100 && (c & 0xFF) < 100;
            };
            bool cover = red(0) && red(1);
            uint32_t title = screens[0].pixels[8 * 256 + 200];
            auto light = [](uint32_t c) { return ((c >> 16) & 0xFF) > 235 && ((c >> 8) & 0xFF) > 235 && (c & 0xFF) > 235; };
            // The list page has a red title bar and, once the cover has slid away, bare paper
            // between the picture and the description.
            int bare = 0;
            for (int y = 127; y < 131; y++)
                for (int x = 4; x < 96; x++) bare += light(screens[0].pixels[y * 256 + x]);
            bool listPage = ((title >> 16) & 0xFF) > 200 && ((title >> 8) & 0xFF) < 90 && (title & 0xFF) < 90 && bare > 280;
            // The detail pages have a coloured title bar on the top screen and a blue tab bar
            // at the foot of the bottom screen.
            uint32_t tab = screens[1].pixels[176 * 256 + 63];
            bool tabPage = !light(title) && (tab & 0xFF) > 150 && ((tab >> 16) & 0xFF) < 120 && !listPage &&
                (((title >> 16) & 0xFF) < 200 || ((title >> 8) & 0xFF) > 90);
            // The cover is one picture over both screens that slides away to the left as the
            // Pokedex opens (and back as it closes, the screens fading out meanwhile). While it
            // is still at the bottom screen's left edge the tall picture stays: as a spread its
            // two halves beside the pages looked like the Pokedex twice (GitHub #12).
            {
                static uint32_t coverFrame = 0;
                const uint32_t now = rc_current_frame();
                const uint32_t e = screens[1].pixels[100 * 256 + 10];
                const int er = (e >> 16) & 0xFF, eg = (e >> 8) & 0xFF, eb = e & 0xFF;
                const bool coverEdge = er >= 60 && er * 2 > eg * 5 && er * 2 > eb * 5; // (red, or darkened by a fade)
                if (cover)
                    coverFrame = now;
                else if (!listPage && !tabPage && coverEdge && coverFrame && now - coverFrame < 40)
                    cover = true;
            }
            auto put = [&](Element e, float x, float y, float scale) {
                e.dx = x;
                e.dy = y;
                e.scale = scale;
                sc.items.push_back(e);
            };
            const float W = viewWidth, L = 128 - W / 2;
            // The list as one page: the pieces of the entry on the top screen are laid out
            // again around the number grid. A title bar runs across the top; on the left are
            // the name, the picture and the type and size card; on the right the description
            // sits above the grid and its buttons. From screens `top` and `bot`, moved right by
            // `off`.
            auto listPieces = [&](int top, int bot, float off) {
                auto putKeyed = [&](Element e, float x, float y, float scale) {
                    for (size_t k = 0; k < 4 && k < g_dexRuling.size(); k++) e.keys[k] = g_dexRuling[k];
                    put(e, x, y, scale);
                };
                const float l = L + off, t = 0.77f, barH = 17 * t;
                for (float x = l; x < l + W; x += 100 * t) put(Crop(top, 140, 0, 100, 17), x, 0, t);
                put(Crop(top, 0, 0, 80, 17), l, 0, t);
                const float leftW = W * 0.43f, rightW = W - leftW, rx = l + leftW;
                const float nameW = 156 * t;
                putKeyed(Crop(top, 100, 21, 156, 39), l + (leftW - nameW) / 2, barH + 3, t);
                const float statsY = 192 - 64 * t - 2;
                putKeyed(Crop(top, 100, 62, 156, 64), l + (leftW - nameW) / 2, statsY, t);
                const float picTop = barH + 3 + 39 * t, picS = std::min((statsY - picTop) / 102, leftW / 96);
                putKeyed(Crop(top, 4, 24, 96, 102), l + (leftW - 96 * picS) / 2, picTop + (statsY - picTop - 102 * picS) / 2, picS);
                const float descS = std::min(t, (rightW - 4) / 248), descH = 56 * descS;
                putKeyed(Crop(top, 4, 132, 248, 56), rx + (rightW - 248 * descS) / 2, barH + 2, descS);
                const float gridTop = barH + 2 + descH + 1, gridS = std::min((192 - gridTop) / 192, rightW / 256);
                put(Crop(bot, 0, 0, 256, 192), rx + (rightW - 256 * gridS) / 2, 192 - 192 * gridS, gridS);
            };
            // The screens show a strip of the cover 256 pixels wide followed by the pages,
            // scrolled left by `shift` as the Pokedex opens (8 pixels a frame) and back as it
            // closes. It is found by matching the kept cover, allowing for the fade that ends
            // the closing.
            const auto& unit = topUnitOf() == 0 ? nds->GPU.GPU2D_A : nds->GPU.GPU2D_B;
            const int fadeMode = (unit.MasterBrightness >> 14) & 3;
            const int fade = (fadeMode == 1 || fadeMode == 2) ? std::min<int>(unit.MasterBrightness & 0x1F, 16) : 0;
            auto faded = [&](uint32_t c) {
                uint32_t out = 0;
                for (int sh = 0; sh < 24; sh += 8)
                {
                    int v = (c >> sh) & 0xFF;
                    v = fadeMode == 1 ? v + (255 - v) * fade / 16 : v - v * fade / 16;
                    out |= (uint32_t)v << sh;
                }
                return out;
            };
            auto alike = [&](uint32_t a, uint32_t b) {
                if (!fade) return (a & 0xFFFFFF) == (b & 0xFFFFFF);
                for (int sh = 0; sh < 24; sh += 8)
                    if (std::abs((int)((a >> sh) & 0xFF) - (int)((b >> sh) & 0xFF)) > 12) return false;
                return true;
            };
            int shift = -1;
            for (int d = 0; g_dexCoverKept && d <= 240 && shift < 0; d++)
            {
                bool same = true;
                for (int y : { 20, 150 })
                    for (int x = 0; x + d < 256 && same; x += 3)
                        same = alike(screens[0].pixels[y * 256 + x], faded(g_dexCover[0][y * 256 + x + d]));
                if (same) shift = d;
            }
            // Kept while it is shown closed (red at both left edges, the green slot in its
            // circle, no fade), unless it has already started to move.
            const uint32_t slot = screens[0].pixels[95 * 256 + 128];
            const bool closedNow = !fade && (screens[0].pixels[100 * 256 + 10] & 0xFFFFFF) == 0xEB3030 &&
                (screens[1].pixels[100 * 256 + 10] & 0xFFFFFF) == 0xEB3030 && ((slot >> 8) & 0xFF) > 180 && ((slot >> 16) & 0xFF) < 100;
            if (closedNow && shift <= 0)
            {
                memcpy(g_dexCover[0], screens[0].pixels, sizeof g_dexCover[0]);
                memcpy(g_dexCover[1], screens[1].pixels, sizeof g_dexCover[1]);
                g_dexCoverKept = true;
                shift = 0;
            }
            if (W >= 300 && (shift >= 0 || cover))
            {
                // A wide view: the cover fills it, the edge of the pages under it (a dark line
                // and an arrow) at the view's right edge and its button bar continued to both
                // edges, and it slides across the whole view in step with the screens, the
                // pages coming in behind it where the screens show them (GitHub #12).
                const int d = std::max(shift, 0);
                const bool live = d == 0; // (the screens show the whole cover)
                const int st = live ? 0 : 2, sb = live ? 1 : 3;
                const float k = 0.5f, T = d / 256.0f * W, right = L + W - T;
                sc.name = "pokedex-cover";
                sc.items.clear();
                if (live) g_dexShown = 1;
                auto add = [&](Element e, float x, float y, float stretch) {
                    e.dx = x;
                    e.dy = y;
                    e.scale = k;
                    e.stretchX = stretch;
                    sc.items.push_back(e);
                };
                if (!live)
                {
                    // The list page beside it, joined to its edge: as last shown, or before
                    // it has been, the part that the screens show (the pages stay still under
                    // the sliding cover, so that is their right `d` columns; while it closes
                    // the bottom screen's are not quite the list page's).
                    sc.items.push_back(FillRect(L - 1, -1, (int)W + 3, 194, g_dexPaper));
                    if (g_dexPagesKept) listPieces(4, 5, right - L);
                    const size_t first = sc.items.size();
                    if (!g_dexPagesKept && !fade) listPieces(0, 1, right - L);
                    for (size_t i = first; i < sc.items.size();)
                    {
                        Element& e = sc.items[i];
                        const int cut = 256 - d - e.sx;
                        if (cut >= e.sw)
                        {
                            sc.items.erase(sc.items.begin() + i);
                            continue;
                        }
                        if (cut > 0)
                        {
                            e.sx += cut;
                            e.sw -= cut;
                            e.dx += cut * e.scale;
                        }
                        i++;
                    }
                }
                const uint32_t red = live ? screens[0].pixels[100 * 256 + 10] & 0xFFFFFF : 0xEB3030;
                sc.items.push_back(FillRect(L - 1, -1, (int)std::ceil(right - L) + 1, 194, red));
                add(Crop(st, 0, 0, 240, 192), 64 - T, 0, 1);
                add(Crop(sb, 0, 0, 240, 20), 64 - T, 96, 1);
                add(Crop(sb, 0, 20, 256, 132), 64 - T, 96 + 20 * k, 1);
                add(Crop(sb, 0, 189, 256, 3), 64 - T, 96 + 189 * k, 1);
                // The pages' edge: the line down the top screen and the arrow at the top of the
                // bottom one (the rest of the bottom screen's right edge is the cover's red).
                add(Crop(st, 240, 0, 16, 192), right - 8, 0, 1);
                add(Crop(sb, 240, 0, 16, 20), right - 8, 96, 1);
                // (The bar's end columns are plain: they are stretched to the view's edges.)
                add(Crop(sb, 0, 152, 1, 37), L - T, 96 + 152 * k, (64 - L) / k);
                add(Crop(sb, 0, 152, 256, 37), 64 - T, 96 + 152 * k, 1);
                add(Crop(sb, 255, 152, 1, 37), 192 - T, 96 + 152 * k, (L + W - 192) / k);
                if (!live && fade)
                {
                    // The kept cover and page have no fade of their own.
                    Element f = FillRect(L - 1, -1, (int)W + 3, 194, fadeMode == 1 ? 0xFFFFFF : 0);
                    f.alpha = (uint8_t)(fade * 255 / 16);
                    sc.items.push_back(f);
                }
            }
            else if (cover || W < 300)
            {
                sc = Stack(cover ? "pokedex-cover" : "pokedex", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, !cover, viewWidth);
                if (cover) g_dexShown = 1;
                // The view beside the tall cover in its red, not black bars: from wherever the
                // cover is in a row of the bottom screen (its edge, light at times, moves while
                // it slides; the red darkens with a fade).
                for (int x = 0; cover && x < 256; x++)
                {
                    const uint32_t c = screens[1].pixels[100 * 256 + x];
                    const int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
                    if (r >= 60 && r * 2 > g * 5 && r * 2 > b * 5)
                    {
                        sc.bgScreen = 1;
                        sc.bgX = x;
                        sc.bgY = 100;
                        break;
                    }
                }
            }
            else if (listPage)
            {
                sc.name = "pokedex-list";
                sc.items.clear();
                // The page is drawn on plain paper: the two most common colours in an empty
                // strip of the top screen are the paper and its ruling, and the ruling is
                // left out of the rearranged pieces so that they do not show as patches.
                // The saved page contains the exact pixels used by the last
                // histogram. Cursor and cry animation often change only the
                // touch screen. Reuse the result only after comparing its input.
                static bool rulingMatchesSavedPage = false;
                const bool samePaper = rulingMatchesSavedPage &&
                    !memcmp(g_dexPages[0] + 24 * 256, screens[0].pixels + 24 * 256, 107 * 256 * sizeof(uint32_t));
                uint32_t paper = g_dexPaper;
                std::vector<std::pair<int, uint32_t>> ruling;
                if (!samePaper)
                {
                    // Fast flat open-addressed histogram (avoids ~10k std::map RB-tree allocations/frame).
                    struct ColorHist
                    {
                        enum : uint32_t { kCap = 1024, kMask = kCap - 1 };
                        uint32_t keys[kCap];
                        int vals[kCap];
                        uint16_t used[kCap];
                        int nUsed = 0;
                        void Clear()
                        {
                            for (int i = 0; i < nUsed; i++) vals[used[i]] = 0;
                            nUsed = 0;
                        }
                        void Add(uint32_t c)
                        {
                            uint32_t h = (c * 2654435761u) >> 22;
                            for (uint32_t probe = 0; probe < kCap; probe++)
                            {
                                const uint32_t s = (h + probe) & kMask;
                                if (vals[s] == 0)
                                {
                                    keys[s] = c;
                                    vals[s] = 1;
                                    used[nUsed++] = (uint16_t)s;
                                    return;
                                }
                                if (keys[s] == c)
                                {
                                    vals[s]++;
                                    return;
                                }
                            }
                        }
                    };
                    static ColorHist hist;
                    // Sampled from the empty area between the picture and the description.
                    hist.Clear();
                    for (int y = 113; y < 131; y++)
                    {
                        const uint32_t* prow = screens[0].pixels + y * 256;
                        for (int x = 4; x < 96; x++) hist.Add(prow[x] & 0xFFFFFFu);
                    }
                    int best = 0;
                    for (int i = 0; i < hist.nUsed; i++)
                    {
                        const uint32_t s = hist.used[i];
                        if (hist.vals[s] > best) { best = hist.vals[s]; paper = hist.keys[s]; }
                    }
                    uint32_t line = paper;
                    int lineCount = 0;
                    for (int i = 0; i < hist.nUsed; i++)
                    {
                        const uint32_t s = hist.used[i];
                        if (hist.keys[s] != paper && hist.vals[s] > lineCount)
                        {
                            lineCount = hist.vals[s];
                            line = hist.keys[s];
                        }
                    }
                    // The ruling also has lighter greys where lines cross; those are between
                    // the line colour and the paper, and losing one inside a picture would
                    // hardly show.
                    hist.Clear();
                    for (int y = 24; y < 126; y++)
                    {
                        const uint32_t* prow = screens[0].pixels + y * 256;
                        for (int x = 4; x < 100; x++) hist.Add(prow[x] & 0xFFFFFFu);
                    }
                    for (int i = 0; i < hist.nUsed; i++)
                    {
                        const uint32_t s = hist.used[i];
                        const uint32_t k = hist.keys[s];
                        uint32_t r = (k >> 16) & 0xFF, g = (k >> 8) & 0xFF, bl = k & 0xFF;
                        if (r == g && g == bl && r > (line & 0xFF) && r < (paper & 0xFF))
                            ruling.push_back({ -hist.vals[s], k });
                    }
                    std::sort(ruling.begin(), ruling.end());
                    if (ruling.size() > 3) ruling.resize(3);
                    if (line != paper) ruling.push_back({ 0, line });
                    g_dexRuling.clear();
                    for (auto& r : ruling) g_dexRuling.push_back(r.second);
                }
                {
                    sc.bgScreen = 0;
                    for (int i = 127 * 256 + 4; i < 131 * 256; i++)
                        if ((screens[0].pixels[i] & 0xFFFFFF) == paper)
                        {
                            sc.bgX = i % 256;
                            sc.bgY = i / 256;
                            break;
                        }
                }
                g_dexPaper = paper;
                rulingMatchesSavedPage = !fade && shift < 0;

                if (rulingMatchesSavedPage)
                {
                    memcpy(g_dexPages[0], screens[0].pixels, sizeof g_dexPages[0]);
                    memcpy(g_dexPages[1], screens[1].pixels, sizeof g_dexPages[1]);
                    g_dexPagesKept = true;
                }
                g_dexShown = 2;
                listPieces(0, 1, 0);
            }
            else if (!tabPage)
            {
                // Search and anything else: both screens as the two columns of a page.
                sc = Stack("pokedex", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
                if (light(screens[0].pixels[2 * 256 + 250]))
                {
                    sc.bgScreen = 0;
                    sc.bgX = 250;
                    sc.bgY = 2;
                }
            }
            else
            {
                // The other pages (area, size, forms): the title bar of the top screen and the
                // tab bar of the bottom screen frame the whole view, with the two bodies as
                // the columns of one page between them.
                sc.name = "pokedex-page";
                sc.items.clear();
                for (int i = 24 * 256; i < 192 * 256; i++)
                {
                    uint32_t c = screens[0].pixels[i];
                    if (((c >> 16) & 0xFF) > 235 && ((c >> 8) & 0xFF) > 235 && (c & 0xFF) > 235)
                    {
                        sc.bgScreen = 0;
                        sc.bgX = i % 256;
                        sc.bgY = i / 256;
                        break;
                    }
                }
                const float headH = 18, footH = 28, room = 192 - headH - footH;
                const float b = std::min(W / 512, room / 170);
                put(Crop(0, 0, 21, 256, 169), L + (W / 2 - 256 * b) / 2, headH + (room - 169 * b) / 2, b);
                put(Crop(1, 0, 0, 256, 162), 128 + (W / 2 - 256 * b) / 2, headH + (room - 162 * b) / 2, b);
                for (float x = L + 200; x < L + W; x += 40) put(Crop(0, 100, 0, 40, 18), x, 0, 1);
                put(Crop(0, 0, 0, 220, 18), L, 0, 1);
                for (float x = L; x < L + W; x += 6)
                    if (x < 0 || x + 6 > 256)
                        put(Crop(1, 61, 162, 6, 28), x, 192 - footH, 1);
                put(Crop(1, 0, 162, 256, 28), 0, 192 - footH, 1);
            }
        }
        else if (appActive("GearMap") || appActive("TownMap"))
        {
        {
            // The game's panel runs from the top screen (region, place, description) on into
            // the bottom one (the map and the prompt): the info above the map, as one panel,
            // fits any width (side by side, neither filled the height at 16:9). Fly's map
            // leaves out the marking bars (only the Pokegear map edits them; they are empty
            // here unless the player made notes, and cost a third of the size).
            const int infoRows = appActive("TownMap") ? 82 : 128;
            sc = Stack("map", { Crop(0, 0, 64, 256, infoRows), Crop(1, 0, 3, 256, 189) }, false, viewWidth);
            // The panel's own blue at the sides (taken from its left edge, so it follows fades)
            // instead of the grey around other scenes.
            if (screens[1].pixels)
                sc.items.insert(sc.items.begin(), FillRect(128 - viewWidth / 2 - 1, -1, (int)std::ceil(viewWidth) + 3, 194,
                                                           screens[1].pixels[100 * 256 + 4] & 0xFFFFFF));
        }
            sc.bgScreen = 0;
            sc.bgX = 128;
            sc.bgY = 58;
        }
        else if (appActive("GearRadio"))
            // The radio: who is speaking and what they say are in a box at the foot of the other
            // screen (rows 120 to 191); shown above the radio, as the phone's clock is.
            sc = Stack("radio", { Crop(0, 0, 120, 256, 72), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (appActive("GearPhone") && screens[1].flags &&
            LayerClass(screens[1].flags[170 * 256 + 30]) == LAYER_OBJ)
            // A call in progress (the contact list is inactive and a sprite panel covers its
            // tab bar): the caller's words are in a box on the top screen.
            only("call", 0);
        else if (appActive("GearPhone"))
            // The clock and call text from the other screen above the contact list.
            sc = Stack("phone", { Crop(0, 0, 16, 256, 58), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (appActive("ChooseStarter"))
        {
            // The Pokemon preview and the professor's text, with the Poke Balls from the
            // other screen inset in a corner.
            only("starter", 0);
            Element balls = Crop(1, 0, 0, 256, 150);
            if (viewWidth >= 300)
            {
                // Wide view: the preview moves to the left edge and the tray of Poke Balls
                // stands in the space that frees up on the right.
                const float L = 128 - viewWidth / 2, R = 128 + viewWidth / 2;
                sc.items[0].dx = L;
                balls.scale = std::min(0.62f, (viewWidth - 256 + 36) / 256);
                balls.dx = R - 256 * balls.scale;
                balls.dy = 72 - 75 * balls.scale;
            }
            else
            {
                balls.dx = 3;
                balls.dy = 3;
                balls.scale = 0.42f;
            }
            balls.border = viewWidth >= 300 && !AutoFocus::Blank(screens[1].pixels);
            sc.items.push_back(balls);
        }
        else if (appActive("NamingScreen"))
            only("naming", 1);
#ifdef __vita__
        else if ([&]() {
            static int s_oakDiagState = -1;
            const bool oak = appActive("OakSpeech");
            const int st = !oak ? 0 : ((AutoFocus::Blank(screens[0].pixels) && !AutoFocus::Blank(screens[1].pixels)) ? 1 : 2);
            if (st != s_oakDiagState)
            {
                s_oakDiagState = st;
                if (st > 0)
                {
                    fprintf(stderr, "[vita-diag] OakSpeech state=%d viewW=%.1f\n", st, (double)viewWidth);
                    fflush(stderr);
                }
            }
            return oak && st == 1;
        }())
            // Pages of the intro that use the bottom screen alone.
            only("bottom", 1);
#else
        else if (appActive("OakSpeech") && AutoFocus::Blank(screens[0].pixels) && !AutoFocus::Blank(screens[1].pixels))
            // Pages of the intro that use the bottom screen alone.
            only("bottom", 1);
#endif
        else if (appActive("OakSpeech"))
        {
            // The professor on the top screen; choices from the bottom screen (its backdrop art
            // dropped) are placed where they hide the least text.
            only("intro", 0);
            Element el;
            const uint8_t drop = LAYER_BG3 | LAYER_BACKDROP;
            if (viewWidth >= 300)
            {
                // Wide view: the professor's screen moves to the left edge and its backdrop,
                // which is the same all the way across, is continued to the right edge. The
                // choices from the bottom screen (buttons, the boy and the girl) stand in
                // that extra space instead of on top of the professor.
                const float L = 128 - viewWidth / 2, R = 128 + viewWidth / 2, free = viewWidth - 256;
                // Everything on the bottom screen that is not its plain background colour is a
                // choice: buttons, or the cards of the boy and the girl. The cards and the red
                // frame around the selected one are part of the background layer, so the
                // pieces are found and cut out by colour rather than by layer.
                const uint32_t plain = screens[1].pixels[96 * 256 + 2] & 0xFFFFFF;
                // A faint Poke Ball is sometimes drawn into that background in nearly the
                // same blue; it counts as background too.
                int bx0 = 256, by0 = 192, bx1 = -1, by1 = -1;
#if defined(__vita__) && defined(__ARM_NEON)
                {
                    const uint8x16_t pB = vdupq_n_u8((uint8_t)(plain & 0xFF));
                    const uint8x16_t pG = vdupq_n_u8((uint8_t)((plain >> 8) & 0xFF));
                    const uint8x16_t pR = vdupq_n_u8((uint8_t)((plain >> 16) & 0xFF));
                    const uint8x16_t t56 = vdupq_n_u8(56);
                    auto diffMask = [&](const uint8_t* ptr) -> uint64x2_t {
                        const uint8x16x4_t px = vld4q_u8(ptr);
                        const uint8x16_t okB = vcleq_u8(vabdq_u8(px.val[0], pB), t56);
                        const uint8x16_t okG = vcleq_u8(vabdq_u8(px.val[1], pG), t56);
                        const uint8x16_t okR = vcleq_u8(vabdq_u8(px.val[2], pR), t56);
                        return vreinterpretq_u64_u8(vmvnq_u8(vandq_u8(vandq_u8(okB, okG), okR)));
                    };
                    for (int y = 8; y < 184; y++)
                    {
                        const uint8_t* row = reinterpret_cast<const uint8_t*>(screens[1].pixels + y * 256);
                        int left = 256, leftBlock = 16;
                        for (int b = 0; b < 16; b++)
                        {
                            const uint64x2_t m = diffMask(row + b * 64);
                            const uint64_t lo = vgetq_lane_u64(m, 0), hi = vgetq_lane_u64(m, 1);
                            if (lo | hi)
                            {
                                left = b * 16 + (lo ? (__builtin_ctzll(lo) >> 3) : (8 + (__builtin_ctzll(hi) >> 3)));
                                leftBlock = b;
                                break;
                            }
                        }
                        if (left == 256) continue;
                        int right = left;
                        for (int b = 15; b >= leftBlock; b--)
                        {
                            const uint64x2_t m = diffMask(row + b * 64);
                            const uint64_t lo = vgetq_lane_u64(m, 0), hi = vgetq_lane_u64(m, 1);
                            if (lo | hi)
                            {
                                right = b * 16 + (hi ? (15 - (__builtin_clzll(hi) >> 3)) : (7 - (__builtin_clzll(lo) >> 3)));
                                break;
                            }
                        }
                        bx0 = std::min(bx0, left);
                        bx1 = std::max(bx1, right);
                        by0 = std::min(by0, y);
                        by1 = y;
                    }
                }
#else
                auto nearPlain = [&](uint32_t c) {
                    return std::abs((int)((c >> 16) & 0xFF) - (int)((plain >> 16) & 0xFF)) <= 56 &&
                        std::abs((int)((c >> 8) & 0xFF) - (int)((plain >> 8) & 0xFF)) <= 56 &&
                        std::abs((int)(c & 0xFF) - (int)(plain & 0xFF)) <= 56;
                };
                for (int y = 8; y < 184; y++)
                {
                    const uint32_t* row = screens[1].pixels + y * 256;
                    int left = 0;
                    while (left < 256 && nearPlain(row[left] & 0xFFFFFF)) ++left;
                    if (left == 256) continue;
                    int right = 255;
                    while (right > left && nearPlain(row[right] & 0xFFFFFF)) --right;
                    bx0 = std::min(bx0, left);
                    bx1 = std::max(bx1, right);
                    by0 = std::min(by0, y);
                    by1 = y;
                }
#endif
                // Alone in the lower right corner there is only a "touch to continue" hint.
                const bool found = bx1 >= bx0 && bx1 - bx0 < 250 && !(bx0 >= 144 && by0 >= 128);
                // The box around the choices only ever grows while they are up: a button that
                // flashes when pressed must not make the whole group jump about.
                static int cx0, cy0, cx1, cy1, cedge;
                static unsigned choiceSeen = 0;
                const unsigned now = rc_current_frame();
                const bool fresh = !choiceSeen || now - choiceSeen > 40;
                if (found)
                {
                    int edge = 0;
                    if (screens[0].flags)
                    {
#if defined(__vita__) && defined(__ARM_NEON)
                        const uint8x16_t maskD0 = vdupq_n_u8(0xD0), mask08 = vdupq_n_u8(0x08), mask07 = vdupq_n_u8(0x07);
                        const uint8x16_t zero = vdupq_n_u8(0);
                        for (int y = 8; y < 140 && edge < 255; y++)
                        {
                            const uint8_t* frow = screens[0].flags + y * 256;
                            const int minBlock = edge >> 4;
                            for (int b = 15; b >= minBlock; b--)
                            {
                                const uint8x16_t f = vld1q_u8(frow + b * 16);
                                const uint8x16_t keep = vorrq_u8(vtstq_u8(f, maskD0),
                                    vandq_u8(vceqq_u8(vandq_u8(f, mask08), zero), vtstq_u8(f, mask07)));
                                const uint64x2_t k64 = vreinterpretq_u64_u8(keep);
                                const uint64_t lo = vgetq_lane_u64(k64, 0), hi = vgetq_lane_u64(k64, 1);
                                if (lo | hi)
                                {
                                    const int x = b * 16 + (hi ? (15 - (__builtin_clzll(hi) >> 3)) : (7 - (__builtin_clzll(lo) >> 3)));
                                    if (x > edge) edge = x;
                                    break;
                                }
                            }
                        }
#else
                        for (int y = 8; y < 140; y++)
                            for (int x = 255; x > edge; x--)
                                if (!(LayerClass(screens[0].flags[y * 256 + x]) & drop))
                                {
                                    edge = x;
                                    break;
                                }
#endif
                    }
                    cx0 = fresh ? bx0 : std::min(cx0, bx0);
                    cy0 = fresh ? by0 : std::min(cy0, by0);
                    cx1 = fresh ? bx1 : std::max(cx1, bx1);
                    cy1 = fresh ? by1 : std::max(cy1, by1);
                    cedge = fresh ? edge : std::max(cedge, edge);
                    choiceSeen = now;
                }
                const bool showing = choiceSeen && now - choiceSeen <= 40;
                // While he only talks, his screen is in the middle. For a choice it slides to
                // the left edge and the choices stand in the space that frees up beside him,
                // instead of on top of him. His backdrop is the same all the way across, so it
                // is continued to both edges of the view.
                static float slide = 0;
                static unsigned slideFrame = 0;
                if (now != slideFrame)
                {
                    slide += std::clamp((showing ? 1.0f : 0.0f) - slide, -1.0f / 14, 1.0f / 14);
                    slideFrame = now;
                }
                const float ease = slide * slide * (3 - 2 * slide);
                const float picX = L * ease;
                sc.items[0].dx = picX;
#ifdef __vita__
                const uint32_t topPx = screens[0].pixels ? (screens[0].pixels[0] & 0xFFFFFF) : 0;
                bool uniformSolid = screens[0].pixels != nullptr;
                if (uniformSolid)
                {
                    for (int sy = 0; sy < 192; sy += 8)
                    {
                        if ((screens[0].pixels[sy * 256] & 0xFFFFFF) != topPx ||
                            (screens[0].pixels[sy * 256 + 1] & 0xFFFFFF) != topPx)
                        {
                            uniformSolid = false;
                            break;
                        }
                    }
                }
                auto addSide = [&](float dx, float w) {
                    if (uniformSolid)
                    {
                        Element fill = FillRect(dx, 0, 1, 192, topPx);
                        fill.stretchX = w;
                        sc.items.push_back(fill);
                    }
                    else
                    {
                        // Stretch a single 2x192 strip (columns 0..1, outside the dialogue box at x>=2)
                        // instead of 42 separate strips (~25 ms -> ~1 ms compose).
                        Element strip = Crop(0, 0, 0, 2, 192);
                        strip.dx = dx;
                        strip.crisp = true;
                        strip.stretchX = w / 2.0f;
                        sc.items.push_back(strip);
                    }
                };
                if (picX > L + 0.25f)
                    addSide(L, picX - L);
                if (R > picX + 256.0f + 0.25f)
                    addSide(picX + 256.0f, R - (picX + 256.0f));
#else
                for (float x = picX - 2; x > L - 2; x -= 2)
                {
                    Element strip = Crop(0, 0, 0, 2, 192);
                    strip.dx = x;
                    strip.crisp = true;
                    sc.items.push_back(strip);
                }
                for (float x = picX + 256; x < R; x += 2)
                {
                    Element strip = Crop(0, 0, 0, 2, 192);
                    strip.dx = x;
                    strip.crisp = true;
                    sc.items.push_back(strip);
                }
#endif
                if (showing)
                {
                    int x0 = std::max(0, cx0 - 2), y0 = std::max(0, cy0 - 2);
                    el = Crop(1, x0, y0, std::min(255, cx1 + 2) - x0 + 1, std::min(191, cy1 + 2) - y0 + 1);
                    el.keys[0] = plain;
                    el.keyTolerance = 56;
                    // They may reach over the right of the professor's screen as far as
                    // there is nothing but backdrop there (above the message box).
                    float room = R - 3 - (L + cedge + 6);
                    if (room < free) room = free;
                    el.scale = std::min({ 1.25f, room / el.sw, 136.0f / el.sh });
                    float w = el.sw * el.scale, h = el.sh * el.scale;
                    el.dx = R - 3 - room + (room - w) / 2;
                    el.dy = 4 + (136 - h) / 2;
                    el.alpha = (uint8_t)(255 * ease);
                    sc.items.push_back(el);
                }
            }
            else if (SmartOverlay(screens, 1, 160, 144, drop, 180, 120, LAYER_BG0, 255, el) &&
                SmartOverlay(screens, 1, 200, 152, drop, 180, 120, LAYER_BG0, 255, el))
                // The lower right corner only ever holds a "touch to continue" hint.
                sc.items.push_back(el);
        }
        else if (std::any_of(std::begin(probeSave), std::end(probeSave), probeActive) &&
                 // Closing, the X menu's save step runs on for a few frames after the save
                 // screen is gone and the menu is back.
                 (sectionActive("touch_save_app") || !probeActive(probeStartMenu)))
            only("save", 1);
        else if (probeActive(probeMart))
            // Poke Mart: the item's description from the other screen above the list of goods.
        {
            sc = Stack("mart", { Crop(0, 0, 141, 256, 51), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
            sc.bgScreen = 1;
            sc.bgX = 6;
            sc.bgY = 100;
        }
        else if (std::any_of(std::begin(probeChoice), std::end(probeChoice), probeActive) ||
                 (probeActive(probeListMenu) && fieldActive() && !probeActive(probeStartMenu)))
        {
            // A question asked in the overworld: the answer buttons are on the bottom screen.
            // They are drawn, without that screen's background, at the right above the message box.
            only("choice", 0);
            Element el;
            if (SmartOverlay(screens, 1, 256, 192, LAYER_BG2 | LAYER_BG3 | LAYER_BACKDROP, 168, 136, 0, 255, el))
            {
                // Keep the piece the same while the question is up, growing it if needed, so
                // that a button flashing does not move or resize the group.
                static Element held;
                static unsigned heldAt = 0;
                const unsigned now = rc_current_frame();
                if (heldAt && now - heldAt <= 8)
                {
                    int x0 = std::min(held.sx, el.sx), y0 = std::min(held.sy, el.sy);
                    int x1 = std::max(held.sx + held.sw, el.sx + el.sw), y1 = std::max(held.sy + held.sh, el.sy + el.sh);
                    el.sx = x0;
                    el.sy = y0;
                    el.sw = x1 - x0;
                    el.sh = y1 - y0;
                    el.scale = std::min({ 1.0f, 168.0f / el.sw, 136.0f / el.sh });
                }
                held = el;
                heldAt = now;
                el.dx = (viewWidth >= 300 ? 128 + viewWidth / 2 - 3 : 252) - el.sw * el.scale;
                el.dy = 142 - el.sh * el.scale;
                sc.items.push_back(el);
            }
        }
        else if (athlonNow)
        {
            // The Pokeathlon: both screens side by side, as the SIDE layout shows them (the
            // announcer and the scores are on the top screen while the events are played on
            // the touch screen; one of them alone always hid something).
            sc = Stack("pokeathlon", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        }
        else if (menuReturn > 0)
            startMenu();
        else if (probeActive(probeStartMenuWait) && !appBottomNow)
        {
            // An application chosen in the start menu is loading (the field prepares it for a
            // while before it starts): the menu while it fades, then the bottom screen,
            // where these applications appear, instead of the top screen and both.
            if (!AutoFocus::Blank(screens[1].pixels))
                startMenu();
            else
                only("bottom", 1);
        }
        else if (focus.wantBottom || appBottomNow)
            only("bottom", 1);
        else if ((battleSubmenuLast && battleSubmenuLast + 3 >= rc_current_frame()) ||
                 // (Opening, the Bag or the party pauses for about 5 frames after it has started,
                 // with neither it nor the battle running: without this the battle would flash
                 // up at 4:3 in between.)
                 (battleSubmenuLast && battleSubmenuLast + 12 >= rc_current_frame() && !sectionActive("OVY_12")))
            // In-battle bag and party screens (overlay 8) fill the bottom screen.
            only("battle-submenu", 1);
        else if (probeActive(probeBattleInput) ||
            // While the commands slide out and the moves in, the game stops reading the touch
            // screen for a few frames; the strip stays up meanwhile (see battleStripUntil).
            (frame < battleStripUntil && sectionActive("OVY_12") && !AutoFocus::Blank(screens[1].pixels)))
        {
            // Battle, choosing a command or a move. On a wide view the buttons are taken off
            // the touch screen one by one and laid out as a strip along the bottom, in place
            // of the message box (which only says "What will X do?" at that point): nothing
            // of the scene is covered. Which menu is up is read from the colours of its
            // buttons; while they slide in or out neither is recognised and no buttons are
            // shown. Anything else the battle asks on the touch screen (a target, yes or no)
            // has no strip of its own and is shown whole, as a card at the lower left.
            sc = gen4BattleInput(viewWidth, screens);
        }
        else if (probeActive(probeStartMenu) && fieldActive())
            startMenu();
        else if (spreadFrames >= 40)
            // Safety net for screens without a layout of their own: something is waiting for a
            // touch, so both screens are shown joined as one spread rather than hiding either.
            sc = Stack("spread", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (cursorInUse)
            // Nothing on screen maps to the touchscreen, so show it while the cursor is out.
            only("bottom", 1);
        else
        {
            only("top", 0);
            if (sectionActive("OVY_12"))
            {
                // A battle outside its menus: messages and animations.
                sc.name = "battle";
                sc.edgeFill = true;
            }
            else if (probeActive(probeEvolution))
            {
                // An evolution (from a Rare Candy in the Bag it runs with no battle overlay):
                // its bars are the scene's colours too, and its text box reaches across the view.
                sc.edgeFill = true;
                int y0, y1;
                if (screens && screens[0].pixels && WideBoxFind(screens[0], y0, y1))
                {
                    sc.wideBox[0] = y0;
                    sc.wideBox[1] = y1;
                }
            }
        }
        // The overworld is drawn across the whole wide view by the widescreen 3D renderer.
        sc.wide = viewWidth > 256.5f && (fieldActive() || menuReturn > 0) && !sc.items.empty() && sc.items[0].screen == 0 &&
            sc.items[0].sw == 256 && sc.items[0].sh == 192 && sc.items[0].dx == 0 && sc.items[0].scale == 1.0f;
        // Snow, rain and sand are sprites. Repeat them beside the screen, as Platinum and the
        // Black games do from their weather functions (see Scene::weatherObj).
        if (sc.wide && screens) sc.weatherObj = MergedParticleWeather(screens[0]);
        return sc;
    };
    Scene scene;
    scene.items = { FullScreen(0) };
    std::vector<uint32_t> mergedImage;
    SDL_Texture* mergedTex = nullptr;
    GpuCompositor* gpuCompose = nullptr;
    BattleWide battleWide;
    const bool cpuCompose = getenv("SSR_CPU_COMPOSE") != nullptr;
    int mergedTexW = 0, mergedTexH = 0;

    // Test navigator (--nav): walks the player to a list of tiles, learning which moves
    // are blocked as it goes and routing around them.
    struct NavState
    {
        std::vector<std::pair<int, int>> way;
        std::vector<int> push;
        int pushDir = -1;
        size_t idx = 0;
        std::set<std::tuple<int, int, int>> blocked;
        int dir = -1, lastDir = -1, fromX = -1, fromZ = -1, map = -1;
        uint32_t since = 0, started = 0;
        bool active = false;
        bool outdoor = true; // the permission grid only describes the overworld matrix
    } navState;
    {
        std::istringstream ss(opt.nav);
        std::string item;
        while (std::getline(ss, item, ';'))
        {
            int x, z;
            char push = 0;
            // "x,z" or "x,z,U|D|L|R": on arriving, keep walking that way until the map changes (a door).
            int n = sscanf(item.c_str(), "%d,%d,%c", &x, &z, &push);
            if (n >= 2)
            {
                navState.way.push_back({ x, z });
                const char* dirs = "UDLR";
                const char* p = n == 3 ? strchr(dirs, push) : nullptr;
                navState.push.push_back(p ? (int)(p - dirs) : -1);
            }
        }
        navState.active = !navState.way.empty();
    }
    auto readRam = [&](uint32_t a) -> uint32_t {
        if (a < 0x02000000 || a >= 0x02400000) return 0;
        uint32_t v;
        memcpy(&v, nds->MainRAM + (a & nds->MainRAMMask), 4);
        return v;
    };
    // sFieldSysPtr -> location (map id) and playerAvatar -> mapObject -> current tile.
    auto playerPos = [&](int& map, int& x, int& z) {
        uint32_t fs = readRam(0x021D4158), loc = readRam(fs + 0x20), obj = readRam(readRam(fs + 0x40) + 0x30);
        map = (int)readRam(loc);
        x = (int)readRam(obj + 0x64);
        z = (int)readRam(obj + 0x6C);
        return obj != 0;
    };
    // Movement permissions of the overworld, if given: lets the navigator plan around
    // walls and one-way ledges instead of discovering them.
    struct NavGrid { int w = 0, h = 0; std::vector<uint16_t> cells; };
    auto loadNavGrid = [](const std::string& path) {
        NavGrid g;
        std::ifstream f(path, std::ios::binary);
        uint16_t dims[2] = {};
        f.read((char*)dims, 4);
        g.w = dims[0];
        g.h = dims[1];
        g.cells.resize((size_t)g.w * g.h);
        f.read((char*)g.cells.data(), g.cells.size() * 2);
        return g;
    };
    NavGrid navOverworld;
    std::map<int, NavGrid> navInterior;
    if (!opt.navMap.empty()) navOverworld = loadNavGrid(opt.navMap);
    for (auto& e : opt.navMapIds) navInterior[e.first] = loadNavGrid(e.second);
    static const int navDX[4] = { 0, 0, -1, 1 }, navDZ[4] = { -1, 1, 0, 0 };
    // Where a step in direction d from (x, z) ends up; false if it cannot be made.
    auto navMove = [&](int x, int z, int d, int& ox, int& oz) -> bool {
        if (navState.blocked.count({ x, z, d })) return false;
        ox = x + navDX[d];
        oz = z + navDZ[d];
        const NavGrid* grid = &navOverworld;
        if (!navState.outdoor)
        {
            auto it = navInterior.find(navState.map);
            grid = it == navInterior.end() ? nullptr : &it->second;
        }
        if (!grid || grid->cells.empty() || navState.map < 0) return true;
        auto perm = [&](int px, int pz) -> uint16_t {
            return px < 0 || pz < 0 || px >= grid->w || pz >= grid->h ? 0x8000 : grid->cells[(size_t)pz * grid->w + px];
        };
        if (navState.idx < navState.way.size() && navState.way[navState.idx] == std::make_pair(ox, oz)) return true; // doors
        uint16_t p = perm(ox, oz);
        int b = p & 0xFF;
        // Ladders, stairs and door mats warp: only step on one when it is the waypoint.
        if ((b >= 0x3C && b <= 0x3F) || (b >= 0x5E && b <= 0x6F)) return false;
        if (b >= 0x38 && b <= 0x3B)
        {
            // Ledge: 0x38 jumps right, 0x39 left, 0x3A up, 0x3B down, landing on the far side.
            static const int ledgeDir[4] = { 3, 2, 0, 1 };
            if (ledgeDir[b - 0x38] != d) return false;
            ox += navDX[d];
            oz += navDZ[d];
            return !(perm(ox, oz) & 0x8000);
        }
        return !(p & 0x8000);
    };
    // Next direction (0 up, 1 down, 2 left, 3 right) on a shortest path.
    auto navStep = [&](int x, int z, int tx, int tz) -> int {
        const int R = 64;
        if (x < 0 || z < 0 || x > 4096 || z > 4096) return -1; // not a position (mid-warp)
        int x0 = std::min(x, tx) - R, z0 = std::min(z, tz) - R;
        int w = std::abs(x - tx) + 2 * R + 1, h = std::abs(z - tz) + 2 * R + 1;
        std::vector<int8_t> first((size_t)w * h, -1);
        std::deque<std::pair<int, int>> q;
        q.push_back({ x, z });
        first[(size_t)(z - z0) * w + (x - x0)] = 4;
        while (!q.empty())
        {
            auto [cx, cz] = q.front();
            q.pop_front();
            int8_t f = first[(size_t)(cz - z0) * w + (cx - x0)];
            if (cx == tx && cz == tz) return f;
            for (int d = 0; d < 4; d++)
            {
                int nx, nz;
                if (!navMove(cx, cz, d, nx, nz)) continue;
                if (nx < x0 || nz < z0 || nx >= x0 + w || nz >= z0 + h) continue;
                int8_t& slot = first[(size_t)(nz - z0) * w + (nx - x0)];
                if (slot != -1) continue;
                slot = f == 4 ? (int8_t)d : f;
                q.push_back({ nx, nz });
            }
        }
        return -1;
    };
    uint32_t scriptClock = frame; // equals frame unless --battle-mash holds it during battles

    PokeDsActions pokeActions(nds.get(),gameCode,companionRevision);
    int pokeActionJob=0;
    NuzlockeTracker nuzlocke;nuzlocke.Load(opt.save+".nuzlocke");
    bool nuzlockeWriteFailed=false;
    Companion::Snapshot companionSnapshot;
    CompanionPanel companionPanel,mapPanel;
    bool companionFingerDown=false;
    bool overlayFinger=false,overlayMouse=false;
    SDL_FingerID overlayFingerId=0;
    SDL_Texture* companionTexture=nullptr;
    int companionDiagnosticReady=-1,companionDiagnosticCount=-1;
    auto liveCompanionWanted = [&]() {return cfg.liveCompanion||cfg.companionOverlay||cfg.partyHud||cfg.statusBar||nuzlocke.Enabled()||DsDisplayState::Mode(secondDisplay.State())==4;};
    // The live companion (COMPANION WINDOW, HUD, STATUS BAR): its picture from the latest read, the
    // window's tab (Battle while a battle runs, then back) and where it was drawn, for taps.
    Menu::CompanionView liveView; unsigned liveViewVersion = ~0u;
    // (The second screen's companion, Android's COMPANION mode: the Companion Window filling it, over
    // the blurred game; drawn again when the game's data or the tab changes, else twice a second.)
    Canvas secondCanvas;
    int secondTabRects[6][4] = {};
    unsigned secondDrawnVersion = ~0u;
    int secondDrawnTab = -1;
    uint32_t secondSince = 0;
    int liveTab = 0, liveTabBeforeBattle = -1, liveTabRects[6][4] = {}, livePanel[4] = {};
    bool liveWasInBattle = false;
    // A tap or click at (x, y) on the screen: on a tab, that tab; anywhere on the window, kept from the game.
    auto liveTouch = [&](float x, float y) {
        if (livePanel[2] <= 0 || x < livePanel[0] || y < livePanel[1] || x >= livePanel[0] + livePanel[2] || y >= livePanel[1] + livePanel[3]) return false;
        for (int i = 0; i < 6; i++)
            if (x >= liveTabRects[i][0] && x < liveTabRects[i][0] + liveTabRects[i][2] && y >= liveTabRects[i][1] && y < liveTabRects[i][1] + liveTabRects[i][3])
            { liveTab = i; liveTabBeforeBattle = -1; }
        return true;
    };
    unsigned companionVersion = 0; // (counts the reads: the live companion redraws its picture when it changes)
    auto readCompanion = [&](bool requested=false) {
        if(!requested&&!liveCompanionWanted())
        {
            companionSnapshot={};companionSnapshot.supported=companionProfile.supported;
            companionSnapshot.message="OPEN COMPANION TO READ DATA, OR ENABLE LIVE COMPANION IN OPTIONAL FEATURES.";
            return;
        }
        companionSnapshot = Companion::Read(companionProfile, [&](uint32_t at, void* out, size_t count) {
            if (!Companion::MainRange(at,count) || !nds->MainRAM) return false;
            // Called between emulated frames, before the worker is kicked. Do not sample on the UI thread.
            const size_t offset = at - 0x02000000;
            if (offset + count > (size_t)nds->MainRAMMask + 1) return false;
            memcpy(out, nds->MainRAM + offset, count);
            return true;
        });
        // (A Pokemon the game is changing as it was read, its friendship as you walk, its HP in a
        // battle, fails its checksum for that moment and is left out: the party as last read is kept
        // then, so no slot drops out and comes back on the HUD and the window.)
        {
            static std::vector<Companion::Mon> lastParty;
            auto& snap = companionSnapshot;
            if (snap.ready && snap.invalidSlots > 0 && lastParty.size() == snap.party.size() + (size_t)snap.invalidSlots)
            { snap.party = lastParty; snap.invalidSlots = 0; }
            else if (snap.ready && snap.invalidSlots == 0) lastParty = snap.party;
        }
        companionVersion++;
        if(!opt.noSave && !nuzlocke.Observe(companionSnapshot))nuzlockeWriteFailed=true;
        static int companionDiagnosticLive=-1;
        if(getenv("SSR_COMPANION_DIAGNOSTICS") && (companionDiagnosticReady!=(int)companionSnapshot.ready || companionDiagnosticCount!=(int)companionSnapshot.party.size() || companionDiagnosticLive!=(int)companionSnapshot.locationLive))
        {
            companionDiagnosticReady=companionSnapshot.ready;companionDiagnosticCount=(int)companionSnapshot.party.size();companionDiagnosticLive=(int)companionSnapshot.locationLive;
            fprintf(stderr,"[companion] ready=%d party=%lu invalid=%d bag=%lu dex=%d map=%d (%s) money=%lld badges=%d live=%d battlers=%lu first=%s Lv%d %s\n",companionDiagnosticReady,(unsigned long)companionSnapshot.party.size(),companionSnapshot.invalidSlots,(unsigned long)companionSnapshot.items.size(),companionSnapshot.dexReady,
                    companionSnapshot.map,companionMetadata.PlaceName(companionSnapshot.map).c_str(),(long long)companionSnapshot.money,companionSnapshot.badges,(int)companionSnapshot.locationLive,(unsigned long)companionSnapshot.battlers.size(),
                    companionSnapshot.party.empty()?"-":companionMetadata.Species(companionSnapshot.party[0].species).c_str(),companionSnapshot.party.empty()?0:companionSnapshot.party[0].level,companionSnapshot.message.c_str());
        }
    };
    // COMPANION's pictures (Menu::CompanionView) from the latest read: the pause menu's previews and the
    // live companion (the window beside the game, the HUD, the status bar).
    auto fillCompanionView = [&](Menu::CompanionView& cv) {
#ifdef __vita__
        std::vector<uint32_t> savedMap;
        int savedMapW = cv.mapW, savedMapH = cv.mapH;
        if (!cv.map.empty()) savedMap.swap(cv.map);
#endif
        cv = Menu::CompanionView();
        const auto& snap = companionSnapshot;
        if (!snap.ready) return;
        auto title = [](const std::string& t) { return CleanFont::Title(t); };
        for (const auto& mon : snap.party)
        {
            Menu::CompanionView::Mon m;
            const std::string sp = companionMetadata.Species(mon.species);
            // (A name the game gave in capitals, as all of them are until renamed: title case.)
            bool caps = true;
            for (char ch : mon.nickname) if (ch >= 'a' && ch <= 'z') caps = false;
            m.name = mon.nickname.empty() ? title(sp) : caps ? title(mon.nickname) : mon.nickname;
            m.level = mon.level; m.hp = mon.hp; m.maxHp = mon.maxHp; m.status = (int)mon.status; m.egg = mon.egg;
            if (mon.item) m.item = title(companionMetadata.ItemName(mon.item));
            if (companionMetadata.MonIcon(mon.species, mon.egg, m.icon)) m.iconW = m.iconH = 32; // (from the ROM)
            if (!mon.egg)
            {
                static const char* const natures[25] = { "Hardy", "Lonely", "Brave", "Adamant", "Naughty", "Bold", "Docile",
                    "Relaxed", "Impish", "Lax", "Timid", "Hasty", "Serious", "Jolly", "Naive", "Modest", "Mild", "Quiet",
                    "Bashful", "Rash", "Calm", "Gentle", "Sassy", "Careful", "Quirky" };
                m.type1 = companionMetadata.Type(mon.species, 0);
                m.type2 = companionMetadata.Type(mon.species, 1);
                if (m.type2 == m.type1) m.type2 = -1;
                if (mon.nature >= 0 && mon.nature < 25) m.nature = natures[mon.nature];
                if (mon.ability > 0 && mon.ability < (int)companionMetadata.abilities.size()) m.ability = title(companionMetadata.abilities[mon.ability]);
                for (int i = 0; i < 6; i++) { m.stats[i] = mon.stats[i]; m.iv[i] = mon.iv[i]; m.ev[i] = mon.ev[i]; }
                for (int i = 0; i < 4; i++)
                {
                    if (mon.moves[i] <= 0) continue;
                    Menu::CompanionView::Mon::Move mv;
                    mv.name = title(companionMetadata.Move(mon.moves[i]));
                    const auto info = companionMetadata.MoveData(mon.moves[i]);
                    if (info.ready) mv.type = info.type;
                    mv.pp = mon.pp[i]; mv.maxPp = std::max(info.ready ? info.pp : 0, mon.pp[i]);
                    m.moves.push_back(mv);
                }
                for (const auto& up : companionMetadata.Upcoming(mon))
                    m.upcoming.push_back("Lv " + std::to_string(up.level) + " " + title(companionMetadata.Move(up.move)));
            }
            cv.party.push_back(m);
        }
        for (size_t pk = 0; pk < companionProfile.pockets.size(); pk++)
        {
            Menu::CompanionView::Pocket pocket;
            pocket.name = title(Companion::PocketName(companionProfile, (int)pk));
            if (pocket.name == "TMS / HMS") pocket.name = "TMs / HMs";
            for (const auto& item : snap.items) if (item.pocket == (int)pk) { pocket.stacks++; pocket.total += item.quantity; }
            cv.pockets.push_back(pocket);
        }
        for (bool b : snap.seen) cv.seen += b;
        for (bool b : snap.caught) cv.caught += b;
        cv.dexTotal = companionProfile.maxSpecies;
        cv.badges = snap.badges;
        cv.place = snap.map > 0 ? title(companionMetadata.PlaceName(snap.map)) : std::string(); // (map 0: none yet, as before a game is loaded)
        cv.area = snap.locationLive ? "" : "Where you last went through a door";
        if (companionMetadata.regionMap.Ready())
        {
#ifdef __vita__
            if (savedMapW == companionMetadata.regionMap.width &&
                savedMapH == companionMetadata.regionMap.height &&
                savedMap.size() == companionMetadata.regionMap.pixels.size())
                cv.map.swap(savedMap);
            else
                cv.map = companionMetadata.regionMap.pixels;
#else
            cv.map = companionMetadata.regionMap.pixels;
#endif
            cv.mapW = companionMetadata.regionMap.width;
            cv.mapH = companionMetadata.regionMap.height;
            const auto marker = companionMetadata.PlayerMarker(snap);
            if (marker.ready) { cv.markerX = (marker.x + 0.5f) / cv.mapW; cv.markerY = (marker.y + 0.5f) / cv.mapH; }
        }
        if (snap.money >= 0 && snap.money <= 9999999) cv.money = snap.money;
        // (Poke Balls: Gen 4's BALLS pocket; Gen 5 keeps them among ITEMS: items 1 to 16, the Master
        // Ball to the Cherish Ball, and 576, the Dream Ball.)
        if (!companionProfile.gen5 && cv.pockets.size() > 6) cv.balls = cv.pockets[6].total;
        if (companionProfile.gen5)
        {
            cv.balls = 0;
            for (const auto& item : snap.items) if ((item.id >= 1 && item.id <= 16) || item.id == 576) cv.balls += item.quantity;
        }
        // (A battle: the foe first, then yours, and how the types match up.)
        if (snap.battlers.size() >= 2 && snap.battlers[1].species)
        {
            for (int i : { 1, 0 })
            {
                const auto& b = snap.battlers[i];
                if (!b.species) continue;
                Menu::CompanionView::Mon m;
                m.name = title(companionMetadata.Species(b.species));
                m.level = b.level; m.hp = b.hp; m.maxHp = b.maxHp;
                if (CompanionTypes::Valid(b.type1))
                    m.item = title(std::string(CompanionTypes::Name(b.type1)) + (b.type2 != b.type1 && CompanionTypes::Valid(b.type2) ? std::string(" / ") + CompanionTypes::Name(b.type2) : ""));
                if (companionMetadata.MonIcon(b.species, false, m.icon)) m.iconW = m.iconH = 32;
                cv.battle.push_back(m);
            }
            cv.battleLines = CompanionBattle::Lines(snap, companionMetadata);
        }
    };
    const auto companionGuide=Companion::GuideFor(gameCode);
    int companionGuideChoice=0;bool companionGuideReveal=false;
    std::set<int> companionGuideShown; // (GUIDE: the answers the player chose to show)
    readCompanion();
    int companionMon=0, companionSpecies=1, companionPocket=-1, companionDexFilter=0, companionItem=0;
    std::set<int> companionRevealed; // (POKEDEX: entries not yet seen that the player chose to show)
    bool companionDexMoves = false;  // (POKEDEX: the preview showing moves, not the entry; Enter switches)
    Canvas canvas;
    Menu menu;
    // The pause menu's items (menuIds: the item in each row) and its pages (menuPage): the menu
    // itself, then DISPLAY, GRAPHICS and CONTROLS, and in CONTROLS the keys and buttons
    // (PAGE_KEYS, controls.h). Items a platform does not have are left out of its pages.
    enum
    {
        M_RESUME, M_LAYOUT, M_LARGE, M_FPS60, M_FULLSCREEN, M_SMOOTH, M_WIDE, M_WIDEMAP, M_BATTLEBUTTONS,
        M_WIDELINES, M_AUTODETAIL, M_WIDEGPU, M_GPU3D, M_SHOWFPS, M_BUTTONS, M_PADTOUCH, M_EMULATION,
        M_CONTROLS, M_TOUCHLAYOUT, M_STARTBTN, M_FAST, M_FFLOWRES, M_SAVESTATE, M_LOADSTATE, M_RESET, M_QUIT,
        M_DISPLAY, M_LANGUAGE, M_SOUND, M_GRAPHICS, M_CONTROLMENU, M_BACK, M_CHEATS, M_NOTHING,
        M_VOLUME, M_MUSIC, M_EFFECTS, M_MUSICQUIET, M_SONGNAMES, M_FFMUTE, M_ASPECT, M_RA, M_RA_ON, M_RA_ACCOUNT, M_RA_GAME, M_RA_LOGIN, M_RA_TYPED, M_RA_CANCEL, M_BOTHVER,
        M_RA_LIST, M_ACH_POINTS, M_ACH_STATUS, M_ACH_RARITY,
        M_CSEARCH, M_SEARCH_LETTER, M_SEARCH_DELETE, M_SEARCH_SPACE, M_SEARCH_CLEAR, M_SEARCH_DONE,
        M_CDETAIL_TOGGLE, M_CINFO, M_BACKUPS, M_RESTORE_CONFIRM, M_LOAD_CONFIRM,
        M_MATCHUPS, M_TYPE1, M_TYPE2, M_SECOND_SCREEN,
        M_COMPANION, M_CPARTY, M_CBAG, M_CDEX, M_CLOCATION, M_CMAP, M_CENCOUNTERS, M_REFERENCE, M_REFERENCE_KIND, M_REFERENCE_QUERY, M_CPOCKET, M_CDEX_FILTER, M_CBATTLE, M_CGUIDE, M_CGUIDE_REVEAL, M_NUZLOCKE, M_RUN_ENABLED, M_RUN_RESET, M_RUN_RESET_CONFIRM, M_QUICK_ACTIONS, M_OPEN_PC, M_HUB_SAVE, M_HUB_LOAD, M_HUB_CHEATS, M_HUB_FAST, M_HUB_SETTINGS, M_HUB_QUIT,
        M_QUIT_YES, M_RESET_YES, // (QUIT GAME / RESET GAME asked first: PAGE_QUIT_CONFIRM)
        M_SHORTCUTS, // (CONTROLS: Fulldex's own four shortcuts, opening KEYS AND BUTTONS at them)
        M_EXTRAS, M_EXTRA0=92000, M_EXTRA_END=92006, M_PLAYBACK=93000, M_FAST_SPEED, M_SMART_FAST, M_SLOW_MOTION, M_REWIND_MB, M_REWIND, M_TURBO_A, M_SCREEN_FILTER, M_COMPANION_OVERLAY, M_PARTY_HUD, M_STATUS_BAR, M_FAST_BUTTON,
        M_STATES, M_SLOT_SAVE, M_SLOT_LOAD, M_SLOT_PREVIOUS, M_UNDO_LOAD,
        M_KEY0=94000, M_KEY_LAYER=94900, M_KEY_SPACE, M_KEY_DEL, M_KEY_DONE, M_KEY_SYMBOLS, // (the keyboard's keys, Menu::keyGrid: SEARCH, the log in)
        M_CPARTY0=80000, M_CDEX0=81000, M_CITEM0=83000, M_RRESULT0=86000, M_SLOT0=90000, M_GUIDE0=91000,
        M_BACKUP0 = 70000,
        M_CHEAT0 = 1000, // (M_CHEAT0 + i: cheat i, CHEATS)
        M_ACH0 = 30000,  // (M_ACH0 + i: achievement i, ACHIEVEMENTS)
        M_CHEAT_ON = 49000, // ON NOW: every cheat that is on, from any folder
        M_CFOLDER0 = 50000  // (M_CFOLDER0 + i: folder i of the cheat database)
    };
    enum { PAGE_MAIN, PAGE_KEYS, PAGE_DISPLAY, PAGE_GRAPHICS, PAGE_CONTROLS, PAGE_CHEATS, PAGE_RA, PAGE_SOUND, PAGE_RA_LIST, PAGE_RA_DETAIL, PAGE_CSEARCH, PAGE_CDETAIL, PAGE_CINFO, PAGE_BACKUPS, PAGE_RESTORE_CONFIRM, PAGE_LOAD_CONFIRM, PAGE_MATCHUPS, PAGE_COMPANION, PAGE_CPARTY, PAGE_CMON, PAGE_CBAG, PAGE_CDEX, PAGE_CDEXDETAIL, PAGE_CLOCATION, PAGE_PLAYBACK, PAGE_STATES, PAGE_SLOT, PAGE_CBATTLE, PAGE_CGUIDE, PAGE_CGUIDEENTRY, PAGE_NUZLOCKE, PAGE_RUN_CONFIRM, PAGE_QUICK_ACTIONS, PAGE_EXTRAS, PAGE_CITEM, PAGE_REFERENCE, PAGE_RSEARCH, PAGE_RDETAIL, PAGE_CMAP, PAGE_CENCOUNTERS, PAGE_HUB_SAVE, PAGE_HUB_LOAD, PAGE_HUB_CHEATS, PAGE_HUB_SETTINGS, PAGE_HUB_QUIT, PAGE_QUIT_CONFIRM, PAGE_SLOT_REPLACE, PAGE_COUNT };
    int companionType1 = 0, companionType2 = CompanionTypes::None;
    // ACHIEVEMENTS (RETROACHIEVEMENTS' list): read from the set as the page opens.
    std::vector<Achievements::Row> achList;
    int achDetail = -1; // the one ACHIEVEMENTS' details are shown for (A on it)
    // RETROACHIEVEMENTS' LOG IN: the user name typed (raTyping 1), then the password (2), on the
    // keyboard or a phone's on-screen one (SDL's text input). The password goes to the server once
    // and is then forgotten.
    int raTyping = 0;
    int sliderTap = -1; // a tap on a slider's bar (Menu::SliderAt): the value, for its row's action
    std::string raTyped, raUser;
    std::vector<int> menuIds;
    bool fastLock = cfg.fastLock;
    FastForwardButton fastButton;
    bool fastInputFocused = true;
    double ffFrameMs = 0; // emulation time of one frame while fast forwarding (see speed)
    // (The same in two parts: the frame that is shown, which draws its screens, and each of the
    // hidden ones before it, which cost a third of that.)
    double ffShownMs = 0, ffHiddenMs = 0;
    // Fast forward's pictures are shown this many refreshes of the screen apart (see speed): 1,
    // or more where the frames of one picture take longer than a refresh.
    int ffRefreshes = 1;
    // World detail choices: the most lines the widescreen 3D is drawn at (192 is the DS's own).
#ifdef __vita__
    static const int detailLines[] = { 192, 288, 384, 544 };
#else
    static const int detailLines[] = { 192, 288, 384, 540, 720, 1080, 1440, 2160 };
#endif
    const int detailCount = (int)(sizeof(detailLines) / sizeof(detailLines[0]));
    auto detailIndex = [&]() {
        int i = 0;
        while (i + 1 < detailCount && detailLines[i + 1] <= cfg.wideLines) i++;
        return i;
    };
    // CONTROLS (controls.h): a page of the pause menu with each action's key or button. Choosing
    // one waits for the key or button to give it (capturing, until captureUntil; a controller's
    // buttons must all be let go first, captureReleased); ESC, or 5 seconds, leaves it as it was.
    // CHANGING says which is shown and changed, the keyboard's keys or a controller's buttons.
    int menuPage = 0; // PAGE_*
    // CHEATS. -2: the folders (or every code, when there is no folder to open). -3: ON NOW.
    // 0 and up: that folder of the database, so its codes are listed on their own.
    int cheatWhere = -2; // -4: search results across all folders
    std::vector<char> cheatOpen; // CHEATS: which folders are open (1), as the list shows them
    std::string cheatQuery,companionQuery;
    int companionReferenceKind=0,companionReferenceId=0;
    bool companionReferenceReturn=false;
    int searchLetter = 0, cheatDetail = -1;
    int keyLayer = 0; // (the keyboard's letters: 0 capitals, 1 small, 2 signs)
    const std::string searchLetters = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::vector<SaveBackups::Entry> saveBackups;
    int restoreChoice = -1;
    auto cheatBrowse = [&]() {
        if (cheats.folders.size() > 1) return true;
        if (cheats.folders.empty()) return false;
        for (const Cheats::Cheat& c : cheats.items)
            if (c.category.empty()) return true;
        return false;
    };
#if defined(__SWITCH__) || defined(__vita__)
    const bool ctlHasKeyboard = false; // (Switch & PS Vita: controller only)
#else
    const bool ctlHasKeyboard = true;
#endif
    bool ctlKeyboard = false;
    int capturing = -1;
    // (A key or button another action has, pressed once while choosing: pressed again, the two
    // swap; the prompt says so first. A scancode or a Controls::IN_* input; -1 none.)
    int capturePending = -1;
    int resAtOpen = -1; // (3D RESOLUTION as the menu opened: the setting the paused picture was drawn at)
    uint32_t captureUntil = 0;
    bool captureReleased = false;
    bool navHoldOff = false; // (the button just given: ignored by the menu until let go)
    PadState physPad, prevPhysPad; // the controller as it is, before RemapPad
    bool saveEdge = false, loadEdge = false; // (SAVE STATE / LOAD STATE: the button just pressed)
    const int ctlRow0 = ctlHasKeyboard ? 1 : 0; // the first action's row
    const int ctlRowReset = ctlRow0 + Controls::COUNT, ctlRowBack = ctlRowReset + 1;
    // KEYS AND BUTTONS as a settings page: what each row is (an action, 0 and up, or KR_*), as the
    // headings move the rows down.
    enum { KR_CHANGING = -10, KR_RESET = -11, KR_BACK = -12, KR_SECTION = -13 };
    std::vector<int> keyRole;
    bool ctlResetAsk = false; // (RESET ALL chosen once: the next choice of it resets, anything else not)
    (void)ctlRowBack;
    bool confirmReset = false; // PAGE_QUIT_CONFIRM asks about RESET GAME (else QUIT GAME)
    int loadFromSlot = -1;     // PAGE_LOAD_CONFIRM opened from LOAD's grid: that slot (back returns to it)
#ifndef __SWITCH__
    // SCREEN LAYOUT's eight choices: MERGED, HYBRID with the large screen chosen automatically, the
    // top or the bottom (LARGE SCREEN, which only HYBRID uses), SIDE, VERTICAL, TOP and BOTTOM.
    auto layoutChoice = [&]() {
        switch (layout.mode)
        {
        case LayoutMode::Merged: return 0;
        case LayoutMode::Hybrid: return focus.mode == 1 ? 2 : focus.mode == 2 ? 3 : 1;
        case LayoutMode::Side: return 4;
        case LayoutMode::Vertical: return 5;
        case LayoutMode::Top: return 6;
        default: return 7;
        }
    };
    auto setLayoutChoice = [&](int c) {
        static const LayoutMode modes[] = { LayoutMode::Merged, LayoutMode::Hybrid, LayoutMode::Hybrid, LayoutMode::Hybrid,
                                            LayoutMode::Side, LayoutMode::Vertical, LayoutMode::Top, LayoutMode::Bottom };
        c = (c % 8 + 8) % 8;
        layout.mode = modes[c];
        if (c >= 1 && c <= 3) focus.mode = c - 1; // (AUTO, TOP, BOTTOM)
        focus.manualFlip = false;
    };
#endif
    TouchPad* touchPadForMenu = nullptr; // (the on-screen controls, for CONTROLS' preview: set once they exist)
    auto buildMenu = [&]() {
#ifdef __vita__
        menu.columns = menuPage == PAGE_MAIN ? 3 : 0; // (the first page: six glass tiles in a 3x2 grid)
#else
        menu.columns = menuPage == PAGE_MAIN ? 4 : 0; // (the first page: eight glass tiles)
#endif
        menu.style = 0; // (a list; settings pages set 1 below)
        menu.pageIcon = -1;
        menu.padLabels.clear();
        menu.padNote.clear();
        menu.headerNote.clear();
        menu.listShare = 0.605f;
        menu.tallRows = false;
        menu.rowTall = 1.0f;     // (BAG, POKEDEX and the rest of COMPANION's pages set their own)
        menu.slotGrid = false;   // (SAVE and LOAD)
        menu.keyGrid = false;    // (SEARCH, the log in)
        menu.keySecret = false;
        #ifdef SSR_PHONE
        menu.touchRows = 1.5f; // (settings rows big enough for a finger)
        #endif
        if (menuPage == PAGE_KEYS)
        {
            // A settings page (ui_settings.h): KEYBOARD / CONTROLLER, the DS's buttons, Fulldex's own
            // actions, RESET ALL. A row's key or button shows on the right and, large, in the preview.
            menuIds.clear();
            keyRole.clear();
            menu.items.clear();
            menu.style = 1;
            menu.pageIcon = Glass::I_PAD;
            // (The preview wider than other pages': the controller with what each button does beside it.)
            if (!ctlKeyboard)
            {
                menu.listShare = 0.5f;
#ifdef __vita__
                static const char* const shortName[Controls::COUNT] = { "Confirm", "Cancel", "Menu", "Item", "L", "R", "START", "SELECT", "UP", "DOWN", "LEFT", "RIGHT",
                                                                        "MENU", "FAST", "SWAP", "SAVE", "LOAD" };
#else
                static const char* const shortName[Controls::COUNT] = { "A", "B", "X", "Y", "L", "R", "START", "SELECT", "UP", "DOWN", "LEFT", "RIGHT",
                                                                        "MENU", "FAST", "SWAP", "SAVE", "LOAD" };
#endif
                menu.padLabels.assign(Controls::IN_COUNT, std::string());
                for (int a = 0; a < Controls::COUNT; a++)
                {
                    const int in = cfg.controls.Pad(a, cfg.byLabel);
                    if (in < 0 || in >= Controls::IN_COUNT) continue;
                    std::string& l = menu.padLabels[in];
                    l += (l.empty() ? "" : " / ") + CleanFont::Title(shortName[a]);
                }
                // (How else a controller opens the menu, main.cpp's comboMenu and START BUTTON.)
                const int startIn = cfg.controls.Pad(Controls::START, cfg.byLabel), selectIn = cfg.controls.Pad(Controls::SELECT, cfg.byLabel);
                if (cfg.startMenu)
                {
                    if (startIn >= 0 && startIn < Controls::IN_COUNT) menu.padLabels[startIn] = "Menu";
                    menu.padNote = "START opens the menu: Controls > Start Button";
                }
                else
                {
                    const int style = Controls::StyleOf(pads.Current());
                    menu.padNote = startIn >= 0 && selectIn >= 0
                        ? std::string(Controls::InputName(startIn, style)) + " + " + Controls::InputName(selectIn, style) + " together also open the menu"
                        : std::string();
                }
            }
            // (The names on the first controller connected: Xbox's, PlayStation's or Nintendo's.)
            const int padStyle = Controls::StyleOf(pads.Current());
            auto row = [&](int role, const std::string& label, const std::string& value, int kind, int icon, const std::string& desc, const std::string& tip) {
                menu.items.push_back({ label, value });
                MenuItem& it = menu.items.back();
                it.kind = kind;
                it.icon = icon;
                it.desc = desc;
                it.tip = tip;
                keyRole.push_back(role);
                menuIds.push_back(M_NOTHING);
            };
            row(KR_BACK, "BACK", "", Menu::K_BACK, -1, "", "");
            if (ctlHasKeyboard)
            {
                row(KR_CHANGING, "CHANGING", ctlKeyboard ? "KEYBOARD" : "CONTROLLER", Menu::K_TOGGLE, ctlKeyboard ? Glass::I_GRID : Glass::I_PAD,
                    "Which to change below: the keyboard's keys or a controller's buttons.",
                    pads.Current() ? "Showing the " + std::string(Controls::KindName(Controls::KindOf(pads.Current()))) + ": the one used last. Each keeps its own buttons."
                                   : std::string("Each keeps its own; both work at once."));
                menu.items.back().choices = { "KEYBOARD", "CONTROLLER" };
                menu.items.back().choice = ctlKeyboard ? 0 : 1;
            }
            const std::string how = ctlKeyboard ? "Choose it, then press the key to use. Esc leaves it as it was."
                                                : "Choose it, then press the button to use. Wait 5 seconds to leave it as it was.";
            for (int a = 0; a < Controls::COUNT; a++)
            {
                if (a == 0) row(KR_SECTION, "DS BUTTONS", "", Menu::K_SECTION, Glass::I_PAD, "", "");
                if (a == Controls::MENU) row(KR_SECTION, "FULLDEX", "", Menu::K_SECTION, Glass::I_SPARKLE, "", "");
                std::string v = capturing == a ? (ctlKeyboard ? "PRESS A KEY" : "PRESS A BUTTON")
                              : ctlKeyboard ? Controls::KeyName(cfg.controls.Key(a))
                                            : Controls::InputName(cfg.controls.Pad(a, cfg.byLabel), padStyle);
                static const int extra[] = { Glass::I_GEAR, Glass::I_FAST, Glass::I_SCREENS, Glass::I_SAVE, Glass::I_LOAD };
                const int icon = a >= Controls::MENU ? extra[a - Controls::MENU] : a >= Controls::UP ? Glass::I_PAD : -1;
                const char* hint = Controls::ActionHint(a);
                std::string desc = hint ? std::string(hint) : a == Controls::MENU ? std::string(cfg.startMenu ? "OPENS AND CLOSES THIS MENU. A CONTROLLER'S START DOES TOO (CONTROLS > START BUTTON)." : "OPENS AND CLOSES THIS MENU. ON A CONTROLLER, START AND SELECT TOGETHER DO TOO.")
                                 : "THE DS'S " + std::string(Controls::ActionName(a)) + (a < Controls::UP ? " BUTTON" : "");
                row(a, Controls::ActionName(a), v, Menu::K_PLAIN, icon, desc, how);
                // (The preview: the controller with this action's button lit, or the key.)
                MenuItem& it = menu.items.back();
                it.preview = ctlKeyboard ? Menu::P_KEY : Menu::P_PAD;
                it.choices = { v };
                it.choice = 0;
                it.art = { ctlKeyboard || capturing == a ? -1 : cfg.controls.Pad(a, cfg.byLabel) };
            }
            if (ctlResetAsk)
                row(KR_RESET, "RESET ALL", "PRESS AGAIN", Menu::K_PLAIN, Glass::I_REWIND,
                    "Choose it again to put every key and button back as Fulldex first had them. Anything else leaves them as they are.",
                    "Both the keyboard's and the controllers'.");
            else
                row(KR_RESET, "RESET ALL", "", Menu::K_PLAIN, Glass::I_REWIND, "Put every key and button back as Fulldex first had them. Asks first.",
                    "Both the keyboard's and the controllers'.");
            return;
        }
#ifndef __SWITCH__
        static const char* large[] = { "AUTO", "TOP", "BOTTOM" };
#endif
        menu.items.clear();
        menuIds.clear();
        auto add = [&](int id, const char* label, const std::string& value, bool info = false) {
            menu.items.push_back({ label, value, info });
            menuIds.push_back(id);
        };
        auto onOff = [](bool on) { return std::string(on ? "ON" : "OFF"); };
        // (An achievement's title as RetroAchievements writes it, apostrophes and all, cut at 44.)
        auto raTitle = [](const std::string& t) {
            if (t.size() <= 44) return t;
            size_t n = 41;
            while (n > 0 && ((unsigned char)t[n] & 0xC0) == 0x80) n--;
            return t.substr(0, n) + "...";
        };
        // Settings pages (ui_settings.h, Menu::style 1): Back in the header, rows in sections, and a
        // preview of the chosen row (a picture of each choice, made from the paused game).
        auto settingsPage = [&](int icon) {
            menu.style = 1;
            menu.pageIcon = icon;
            add(M_BACK, "BACK", "");
            menu.items.back().kind = Menu::K_BACK;
        };
        // A keyboard page (Menu::keyGrid): the text and four rows of keys, then SPACE, DELETE and
        // done (full: capitals, small letters and signs in turn, as a log in needs; else the
        // capitals and figures SEARCH looks for).
        auto keyboard = [&](const std::string& text, bool secret, const char* prompt, bool full, const char* done) {
            menu.keyGrid = true;
            menu.keyText = text;
            menu.keySecret = secret;
            menu.keyPrompt = prompt;
            static const char* const searchRows[4] = { "1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" };
            static const char* const layers[3][4] = {
                { "1234567890", "QWERTYUIOP", "ASDFGHJKL-", "ZXCVBNM_.@" },
                { "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm_.@" },
                { "1234567890", "!#$%&*()+=", "[]{}<>/\\|~", ";:'\",?^`.@" } };
            const char* const* rows = full ? layers[std::clamp(keyLayer, 0, 2)] : searchRows;
            auto key = [&](int id, const std::string& label, int row, int col, int span) {
                menu.items.push_back({ label, "" });
                menuIds.push_back(id);
                MenuItem& it = menu.items.back();
                it.kind = Menu::K_KEY;
                it.keyRow = row;
                it.keyCol = col;
                it.keySpan = span;
            };
            for (int r = 0; r < 4; r++)
            {
                const int m = (int)strlen(rows[r]);
                for (int i = 0; i < m; i++) key(M_KEY0 + r * 16 + i, std::string(1, rows[r][i]), r, 10 - m + i * 2, 2);
            }
            if (full)
            {
                key(M_KEY_LAYER, keyLayer == 0 ? "abc" : "ABC", 4, 0, 3);
                key(M_KEY_SYMBOLS, keyLayer == 2 ? "abc" : "#+=", 4, 3, 3);
                key(M_KEY_SPACE, "Space", 4, 6, 6);
                key(M_KEY_DEL, "Delete", 4, 12, 4);
                key(M_KEY_DONE, done, 4, 16, 4);
            }
            else
            {
                key(M_KEY_SPACE, "Space", 4, 0, 8);
                key(M_KEY_DEL, "Delete", 4, 8, 6);
                key(M_KEY_DONE, done, 4, 14, 6);
            }
        };
        auto section = [&](const char* label, int icon) {
            add(M_NOTHING, label, "", true);
            menu.items.back().kind = Menu::K_SECTION;
            menu.items.back().icon = icon;
        };
        // (choices: as the preview names them; the value shown is the one on now.)
        auto picker = [&](int id, const char* label, int icon, int preview, const std::vector<std::string>& choices, int choice,
                          const char* desc, const char* tip, const std::vector<int>& art = {}) {
            const bool known = choice >= 0 && choice < (int)choices.size();
            add(id, label, known ? choices[choice] : std::string("-"));
            MenuItem& it = menu.items.back();
            it.kind = Menu::K_PICKER;
            it.icon = icon;
            it.preview = preview;
            it.choices = choices;
            it.choice = choice;
            it.art = art;
            it.desc = desc;
            it.tip = tip;
        };
        auto toggle = [&](int id, const char* label, int icon, int preview, bool on, const char* desc, const char* tip) {
            picker(id, label, icon, preview, { "OFF", "ON" }, on ? 1 : 0, desc, tip);
            menu.items.back().kind = Menu::K_TOGGLE;
        };
        if (menuPage == PAGE_MAIN)
        {
            // Eight glass tiles (ui.h, Menu::DrawTiles). Everything the old list had is one step in:
            // RESUME, SAVE / LOAD (states, slots, backups), CHEATS (and other-version Pokemon), COMPANION
            // (its own page), SETTINGS (display, graphics, playback with fast forward, sound, controls,
            // optional features, quick actions, type matchups) and QUIT GAME (quit, reset).
            auto tile = [&](int id, const char* label, const std::string& value, int icon, bool off = false) {
                add(id, label, value);
                menu.items.back().icon = icon;
                menu.items.back().disabled = off;
            };
            tile(M_RESUME, "RESUME", "", Glass::I_PLAY);
#ifndef __vita__
            tile(M_HUB_SAVE, "SAVE", "", Glass::I_SAVE);
            tile(M_HUB_LOAD, "LOAD", "", Glass::I_LOAD);
#endif
            tile(M_CHEATS, "CHEATS", cheats.On() ? std::to_string(cheats.On()) + " ON" : "", Glass::I_CHEATS); // (straight to CHEATS: OTHER VERSION POKEMON is on its page)
            tile(M_COMPANION, "COMPANION", "", Glass::I_POKEBALL);
            tile(M_RA, "ACHIEVEMENTS", Achievements::Available() && cfg.ra.on ? "ON" : "", Glass::I_TROPHY, !Achievements::Available());
            tile(M_HUB_SETTINGS, "SETTINGS", "", Glass::I_GEAR);
            tile(M_HUB_QUIT, "QUIT GAME", "", Glass::I_POWER);
        }
        else if (menuPage == PAGE_HUB_SAVE || menuPage == PAGE_HUB_LOAD)
        {
            // SAVE and LOAD: a settings page as a grid (Menu::slotGrid): (LOAD: UNDO LAST LOAD,) SAVE BACKUPS and THUMBNAILS as pills, then the ten slots as cards,
            // each with the game's top screen as it was saved and when.
            const bool saving = menuPage == PAGE_HUB_SAVE;
            settingsPage(saving ? Glass::I_SAVE : Glass::I_LOAD);
            menu.slotGrid = true;
            auto pill = [&](int id, const char* label, int icon) {
                add(id, label, "");
                menu.items.back().kind = Menu::K_LINK;
                menu.items.back().icon = icon;
            };
            // (The quick slot is the SAVE STATE / LOAD STATE shortcuts' alone: not shown here.)
            if (!saving && StateSlots::Exists(undoLoadState)) pill(M_UNDO_LOAD, "UNDO LAST LOAD", Glass::I_REWIND);
            if (!opt.noSave) pill(M_BACKUPS, "SAVE BACKUPS", Glass::I_LOAD);
            add(M_EXTRA0 + 2, "THUMBNAILS", "");
            menu.items.back().kind = Menu::K_TOGGLE;
            menu.items.back().icon = Glass::I_GRID;
            menu.items.back().choice = cfg.statePreviews ? 1 : 0;
            for (int slot = 0; slot < 10; slot++)
            {
                const std::string path = StateSlots::Path(quickState, slot);
                add(M_SLOT0 + slot, ("SLOT " + std::to_string(slot + 1)).c_str(), StateSlots::Friendly(path), true);
                MenuItem& it = menu.items.back();
                it.kind = Menu::K_SLOT;
                // (Its picture: the top screen of the two saved beside the state, if it is the
                // state's own and not an older one's.)
                if (cfg.statePreviews && !it.value.empty() && StateSlots::PreviewCurrent(path))
                    if (SDL_Surface* bmp = SDL_LoadBMP((path + ".bmp").c_str()))
                    {
                        if (SDL_Surface* argb = SDL_ConvertSurfaceFormat(bmp, SDL_PIXELFORMAT_ARGB8888, 0))
                        {
                            const int w = std::min(argb->w, 256), h = std::min(argb->h, 192);
                            it.thumb.resize((size_t)w * h);
                            for (int y = 0; y < h; y++) memcpy(&it.thumb[(size_t)y * w], (const uint8_t*)argb->pixels + (size_t)y * argb->pitch, (size_t)w * 4);
                            it.thumbW = w; it.thumbH = h;
                            SDL_FreeSurface(argb);
                        }
                        SDL_FreeSurface(bmp);
                    }
            }
        }
        else if (menuPage == PAGE_SLOT_REPLACE)
        {
            // (A slot with a state in it, chosen on SAVE: asked first.)
            add(M_SLOT_SAVE, "REPLACE", "");
            add(M_BACK, "CANCEL", "");
            menu.style = 2;
            menu.dialogIcon = Glass::I_SAVE;
        }
        else if (menuPage == PAGE_HUB_CHEATS)
        {
            add(M_CHEATS, "CHEATS", cheats.On() ? std::to_string(cheats.On()) + " ON" : "");
            if (exclusives.Supported()) add(M_BOTHVER, "OTHER VERSION POKEMON", onOff(exclusives.on));
            add(M_BACK, "BACK", "");
        }
        else if (menuPage == PAGE_HUB_SETTINGS)
        {
            // (A settings page of five tall rows (Menu::tallRows): each page's icon, a line on what is
            // in it, and what it is set to now; the chosen one's icon large in the preview.
            // OPTIONAL FEATURES is gone from here: LIVE UPDATES, QUICK ACTIONS and TYPE MATCHUPS are in
            // COMPANION, STATE THUMBNAILS in SAVE and LOAD; the rest work in the game list only.)
            settingsPage(Glass::I_GEAR);
            menu.tallRows = true;
            auto link = [&](int id, const char* label, int icon, const std::string& value, const char* sub, const char* desc) {
                add(id, label, value, true);
                MenuItem& it = menu.items.back();
                it.kind = Menu::K_LINK;
                it.icon = icon;
                it.sub = sub;
                it.desc = desc;
            };
#ifdef __vita__
            link(M_DISPLAY, "DISPLAY", Glass::I_MONITOR, "", "FPS counter, screen filter",
                 "Show the frames per second counter or a retro screen filter over the picture.");
            link(M_PLAYBACK, "PLAYBACK", Glass::I_FAST, fastLock ? "FAST FORWARD ON" : std::to_string(cfg.fastSpeed) + "X", "Fast forward, reset",
                 "Fast forward and its speed, slow motion, turbo A, and resetting the game.");
            link(M_SOUND, "SOUND", Glass::I_SPEAKER, cfg.volume == 0 ? std::string("OFF") : std::to_string(cfg.volume) + "%", "Volume, music, effects",
                 "The game's volume, its music and sound effects each on their own.");
#else
            static const char* const layouts[] = { "WIDESCREEN", "BIG + SMALL", "BIG TOP", "BIG BOTTOM", "SIDE BY SIDE", "STACKED", "TOP ONLY", "BOTTOM ONLY" };
#ifndef __SWITCH__
            const int lc = layoutChoice();
#else
            const int lc = -1; // (the Switch has its own layouts, under DISPLAY)
#endif
            link(M_DISPLAY, "DISPLAY", Glass::I_MONITOR, lc >= 0 && lc < 8 ? layouts[lc] : "", "Screen layout, language, overlays",
                 "How the two screens are shown, the language, the shape of the picture and what shows over the game: battle buttons, FPS, the companion window and party HUD.");
#ifdef __SWITCH__
            static const char* const res[] = { "192", "288", "384", "540", "720", "1080", "1440", "2160" };
#else
            static const char* const res[] = { "192P", "288P", "384P", "540P", "720P", "1080P", "1440P", "2160P" };
#endif
            const int ri = detailIndex();
            link(M_GRAPHICS, "GRAPHICS", Glass::I_SPARKLE, std::string(ri >= 0 && ri < detailCount ? res[ri] : "") + "  \xC2\xB7  " + (cfg.fps60 ? "60 FPS" : "30 FPS"),
                 "Frame rate, widescreen, 3D resolution", "How the game is drawn: its frame rate, the widescreen world, how sharp the 3D is and what does the work.");
            link(M_PLAYBACK, "PLAYBACK", Glass::I_FAST, fastLock ? "FAST FORWARD ON" : std::to_string(cfg.fastSpeed) + "X", "Fast forward, rewind, reset",
                 "Fast forward and its speed, slow motion, turbo A, rewind, and resetting the game.");
            link(M_SOUND, "SOUND", Glass::I_SPEAKER, cfg.volume == 0 ? std::string("OFF") : std::to_string(cfg.volume) + "%", "Volume, music, your own music",
                 "The game's volume, its music and sound effects each on their own, and how it plays alongside your own music.");
            std::string padName = pads.Current() ? Controls::KindName(Controls::KindOf(pads.Current())) : "KEYBOARD";
            if (padName.size() > 11 && padName.compare(padName.size() - 11, 11, " CONTROLLER") == 0) padName.resize(padName.size() - 11);
            link(M_CONTROLMENU, "CONTROLS", Glass::I_PAD, padName, "Keys and buttons, shortcuts, touch",
                 "Your keys and controller buttons, Fulldex's shortcuts, the START button and the touch controls.");
#endif
        }
        else if (menuPage == PAGE_HUB_QUIT)
        {
            add(M_QUIT, "QUIT GAME", "");
            add(M_RESET, "RESET GAME", "");
            add(M_BACK, "BACK", "");
        }
        else if (menuPage == PAGE_QUIT_CONFIRM)
        {
            // (Asked first: either loses what was played since the last save in the game.)
            add(confirmReset ? M_RESET_YES : M_QUIT_YES, confirmReset ? "RESET GAME" : "QUIT GAME", "");
            add(M_BACK, "CANCEL", "");
            menu.style = 2; // (a card with two buttons: Menu::DrawDialog)
            menu.dialogIcon = confirmReset ? Glass::I_REWIND : Glass::I_POWER;
        }
        else if(menuPage==PAGE_EXTRAS)
        {
            settingsPage(Glass::I_SPARKLE);
            section("OPTIONAL FEATURES", Glass::I_SPARKLE);
            static const int icons[] = { Glass::I_POKEBALL, Glass::I_FAST, Glass::I_SAVE, Glass::I_LOAD, Glass::I_SCREENS, Glass::I_SCREENS };
            size_t count;const auto* options=OptionalFeatures::Options(count);
            // (From 1: LIVE COMPANION, the first, is in COMPANION as LIVE UPDATES.)
            for(size_t i=1;i<count;i++)
                toggle(M_EXTRA0+(int)i,options[i].name,icons[std::min<size_t>(i,5)],Menu::P_NONE,cfg.*options[i].value,options[i].help,
                       "Live updates are in Companion; the HUD, companion window and filters in Display; speed, rewind and turbo in Playback.");
        }
        else if (menuPage == PAGE_DISPLAY)
        {
            // A settings page (ui_settings.h): Back in the header, the rows in two sections, and a
            // preview of the chosen row with a picture of each choice made from the paused game.
            settingsPage(Glass::I_MONITOR);
#ifndef __vita__
            section("SCREEN & LAYOUT", Glass::I_MONITOR);
#if defined(__ANDROID__) && defined(SSR_PC_LAUNCHER)
            picker(M_SECOND_SCREEN, "SECOND SCREEN", Glass::I_SCREENS, Menu::P_SECOND,
                   { "OFF", "EXTRA TOUCH", "DS SPLIT", "DS SWAPPED", "COMPANION" }, DsDisplayState::Mode(secondDisplay.State()),
                   "What a second display shows, on dual-screen phones and handhelds.",
                   "DS Split puts the bottom screen on the second display, like a real DS.");
#endif
            picker(M_LANGUAGE, "LANGUAGE", Glass::I_GLOBE, Menu::P_NONE, {}, -1,
                   "The language of Fulldex's menus.", "The game's own text comes from your ROM and is not changed here.");
            menu.items.back().value = UiLang::ChoiceName();
            picker(M_ASPECT, "ASPECT RATIO", Glass::I_RATIO, Menu::P_ASPECT, { "AUTO", "16:9", "16:10", "3:2", "4:3" }, std::clamp(cfg.aspect, 0, 4),
                   "The shape of the picture. Auto fills the screen; the others keep their shape.",
                   "Narrower than your screen: bars at the sides.");
#ifndef __SWITCH__
            // (The Switch always shows the one wide screen these layouts are built around.)
            // One setting: LARGE SCREEN only ever changed HYBRID (layout.h, Layout::swapped), so its
            // three choices are HYBRID's here. (layoutChoice: LayoutMode and focus.mode as one.)
            picker(M_LAYOUT, "SCREEN LAYOUT", Glass::I_LAYOUT, Menu::P_LAYOUT,
                   { "WIDESCREEN", "BIG + SMALL (AUTO)", "BIG TOP", "BIG BOTTOM", "SIDE BY SIDE", "STACKED", "TOP ONLY", "BOTTOM ONLY" }, layoutChoice(),
                   "How the DS's two screens are shown. Widescreen is Fulldex's own wide view.",
                   "Big + Small (Auto) brings the touch screen forward while you use it.", { 0, 7, 1, 6, 2, 3, 4, 5 });
#if !defined(SSR_PHONE) && !defined(__vita__)
            // (Always full screen on the Switch, PS Vita and phones. Borderless: a window the size of the
            // screen, so other windows come up at once.)
            toggle(M_FULLSCREEN, "BORDERLESS FULLSCREEN", Glass::I_FULLSCREEN, Menu::P_FULLSCREEN, cfg.fullscreen,
                   "Fill the whole screen, with no window border.", "Borderless, so other windows still come up at once.");
#endif
#endif
#endif
            toggle(M_SMOOTH, "SMOOTH SCALING", Glass::I_GRID, Menu::P_SMOOTH, cfg.smooth,
                   "Soften the pixels when the picture is made larger.", "Off keeps every pixel sharp, as the DS drew it.");
            section("OVERLAYS & INFORMATION", Glass::I_LAYERS);
#ifndef __vita__
            // (Black and Black 2; SoulSilver has a layout of its own. Black 2 has no STRIP.)
            {
                const bool none = !funcWatchOn || pt.on;
                const std::vector<std::string> names = bw1.on ? std::vector<std::string>{ "CORNER", "STRIP", "PANEL" } : std::vector<std::string>{ "CORNER", "PANEL" };
                const std::vector<int> art = bw1.on ? std::vector<int>{ 0, 1, 2 } : std::vector<int>{ 0, 2 };
                const int on = cfg.battleButtons == 2 ? (int)names.size() - 1 : cfg.battleButtons == 0 || !bw1.on ? 0 : 1;
                picker(M_BATTLEBUTTONS, "BATTLE BUTTONS", Glass::I_PAD, Menu::P_BATTLE, names, none ? -1 : on,
                       none ? "Where the on-screen battle buttons go. This game keeps its own." : "Where the on-screen battle buttons go in Black, White, Black 2 and White 2.",
                       "Platinum, HeartGold and SoulSilver keep their own buttons.", art);
                menu.items.back().disabled = none;
            }
#endif
            toggle(M_SHOWFPS, "FPS COUNTER", Glass::I_GAUGE, Menu::P_FPS, cfg.showFps,
                   "Show the frames per second in a corner of the screen.", "Shows 60 when the game runs at full speed.");
            // (COMPANION WINDOW, HUD and STATUS BAR: at the top of COMPANION, as WHILE YOU PLAY.)
            picker(M_SCREEN_FILTER, "SCREEN FILTER", Glass::I_SPARKLE, Menu::P_FILTER, { "OFF", "SCANLINES", "LCD GRID" }, std::clamp(cfg.screenFilter, 0, 2),
                   "A retro look over the picture.", "LCD Grid looks like the DS's own screen up close.");
        }
        else if (menuPage == PAGE_SOUND)
        {
            settingsPage(Glass::I_SPEAKER);
            section("SOUND", Glass::I_SPEAKER);
            picker(M_VOLUME, "VOLUME", Glass::I_SPEAKER, Menu::P_NONE, {}, -1, "How loud the game is overall.", "Left and right change it in steps of 10%.");
            menu.items.back().value = cfg.volume == 0 ? std::string("OFF") : std::to_string(cfg.volume) + "%";
            menu.items.back().slider = cfg.volume / 10;
            picker(M_MUSIC, "MUSIC", Glass::I_NOTE, Menu::P_NONE, {}, -1, "How loud the game's music is, on its own.", "Turn it down to play your own music over the game and still hear its sounds.");
            menu.items.back().value = cfg.music == 0 ? std::string("OFF") : std::to_string(cfg.music) + "%";
            menu.items.back().slider = cfg.music / 10;
            picker(M_EFFECTS, "SOUND EFFECTS", Glass::I_SPEAKER, Menu::P_NONE, {}, -1, "How loud everything else is: footsteps, menus, moves and cries.", "Left and right change it in steps of 10%.");
            menu.items.back().value = cfg.effects == 0 ? std::string("OFF") : std::to_string(cfg.effects) + "%";
            menu.items.back().slider = cfg.effects / 10;
#ifdef __ANDROID__
            // (Android shows other apps' songs only to an app given notification access.)
            add(M_SONGNAMES, "SHOW SONG NAMES", NowPlaying::Now().needAccess ? "OFF" : "ON", true);
            {
                MenuItem& it = menu.items.back();
                it.kind = Menu::K_LINK;
                it.icon = Glass::I_NOTE;
                it.desc = "Show the song your music app is playing in the pause menu. Android asks you to allow Fulldex in its Notification access settings.";
                it.tip = "Fulldex reads no notifications: this only lets it see your music app's song.";
            }
#endif
            if (NowPlaying::Supported())
                toggle(M_MUSICQUIET, "QUIET GAME MUSIC", Glass::I_NOTE, Menu::P_NONE, cfg.musicQuiet,
                       "While your own music app is playing, turn the game's music off and keep its sound effects.", "Its music comes back when yours stops or pauses.");
            toggle(M_FFMUTE, "FAST FORWARD SOUND", Glass::I_FAST, Menu::P_NONE, !cfg.ffMute,
                   "Keep the sound on while fast forwarding.", "Off keeps fast forward silent.");
        }
        else if (menuPage == PAGE_GRAPHICS)
        {
            settingsPage(Glass::I_SPARKLE);
            section("PICTURE", Glass::I_SPARKLE);
            // (The DS shows 60 pictures a second, but these games draw their 3D only every other one:
            // 60 adds the in-between 3D picture, GPU3D.InterpolationEnabled. The FPS counter counts the
            // screen, which is 60 either way, hence the tip.)
            toggle(M_FPS60, "FPS", Glass::I_GAUGE, Menu::P_MOTION, cfg.fps60,
                   "How smoothly the game moves. The original games run at 30 frames a second. 60 adds an extra frame between each one, so walking, the camera and battles look twice as smooth.",
#ifdef __vita__
                   "30 is recommended on PS Vita for locked 60 Hz pacing. 60 doubles 3D geometry work on heavy scenes.");
#else
                   "The extra frame is drawn from the game's own 3D, halfway between two real frames. The FPS counter shows 60 either way.");
#endif
            menu.items.back().choices = { "30", "60" };
            menu.items.back().value = cfg.fps60 ? "60" : "30";
            toggle(M_WIDE, "WIDESCREEN WORLD", Glass::I_RATIO, Menu::P_WIDE, cfg.wide,
                   "Draw the 3D world wider than the DS could, to fill a wide screen.", "Off shows the DS's own 4:3 picture.");
#ifndef __vita__
            // (Black, White, Black 2 and White 2. The game sets its memory up for it as it
            // starts, so a change waits for the next start.)
            toggle(M_WIDEMAP, "WIDE MAP LOADING", Glass::I_GLOBE, Menu::P_NONE, cfg.wideMap,
                   bw2map.Supported() ? "Load more of the map at the sides, so the wide picture has no empty edges." : "Load more of the map at the sides. Not needed in this game.",
                   "Black, White, Black 2 and White 2. Applies the next time the game starts.");
            if (!bw2map.Supported()) { menu.items.back().disabled = true; menu.items.back().value = "-"; menu.items.back().choice = -1; }
            else if (cfg.wideMap != bw2map.on) menu.items.back().tip = "Changed: applies the next time the game starts.";
#endif
#ifdef __SWITCH__
            picker(M_WIDELINES, "WORLD DETAIL", Glass::I_GRID, Menu::P_RES, { "192", "288", "384", "540", "720", "1080", "1440", "2160" }, detailIndex(),
                   "How many lines the 3D world is drawn with. 192 is the DS's own.", "More lines look sharper but need more power.");
            menu.items.back().art.clear();
            for (int i = 0; i < detailCount; i++) menu.items.back().art.push_back(i == 0 ? 0 : i == resAtOpen ? 100 : 200);
            toggle(M_AUTODETAIL, "LOWER DETAIL WHEN BUSY", Glass::I_EXPAND, Menu::P_NONE, cfg.autoDetail,
                   "Draw fewer lines for a moment when a scene is too busy to keep up.", "So the game never slows down in big moves.");
#elif defined(__vita__)
            picker(M_WIDELINES, "3D RESOLUTION", Glass::I_GRID, Menu::P_RES, { "192P (DS)", "288P", "384P", "544P (VITA)" }, detailIndex(),
                   "Software 3D fallback resolution. With vitaGL GPU 3D active, the world renders natively at PS Vita 960x544.",
                   "192P is fastest for software fallback; vitaGL hardware 3D always uses full 544P.");
            menu.items.back().art.clear();
            for (int i = 0; i < detailCount; i++) menu.items.back().art.push_back(i == 0 ? 0 : i == resAtOpen ? 100 : 200);
            toggle(M_AUTODETAIL, "LOWER RES WHEN BUSY", Glass::I_EXPAND, Menu::P_NONE, cfg.autoDetail,
                   "Drop software 3D lines for a moment when a scene is busy.", "Helps keep 60 FPS during heavy effects.");
#else
            // (The same setting, named as on a PC's other games: the lines the 3D world is drawn
            // with, as a screen resolution.)
            picker(M_WIDELINES, "3D RESOLUTION", Glass::I_GRID, Menu::P_RES, { "192P (DS)", "288P", "384P", "540P", "720P", "1080P", "1440P (2K)", "2160P (4K)" }, detailIndex(),
                   "How sharp the 3D world is drawn. 192P is the DS's own; characters, text and menus stay as the DS drew them.",
                   "Higher looks sharper but needs a faster graphics card.");
            // (Its preview: the DS's own picture beside the one drawn when the menu opened; another
            // setting's can only be seen once the game runs again.)
            menu.items.back().art.clear();
            for (int i = 0; i < detailCount; i++) menu.items.back().art.push_back(i == 0 ? 0 : i == resAtOpen ? 100 : 200);
            toggle(M_AUTODETAIL, "LOWER RES WHEN BUSY", Glass::I_EXPAND, Menu::P_NONE, cfg.autoDetail,
                   "Drop the resolution for a moment when a scene is too busy to keep up.", "So the game never slows down in big moves.");
#endif
#if (SSR_WORLD_ON_GPU && !defined(__SWITCH__)) || SSR_MENU_GPU3D || (!defined(__SWITCH__) && !defined(SSR_PHONE) && !defined(__vita__)) || SSR_MENU_EMULATION
            section("PERFORMANCE", Glass::I_CHIP);
#endif
#if SSR_WORLD_ON_GPU && !defined(__SWITCH__)
            // ON: the widescreen world drawn by the graphics card (OpenGL), not the processor.
            toggle(M_WIDEGPU, "WORLD ON GPU", Glass::I_CHIP, Menu::P_NONE, cfg.wideGpu,
                   "Draw the widescreen world with the graphics card instead of the processor.", "Turn off if the picture looks wrong.");
            if (cfg.wideGpu && !melonDS::WideGpuCurrent) menu.items.back().tip = "Not available on this device right now: game.log says why.";
#endif
#if SSR_MENU_GPU3D
            // ON: the 3D scene drawn by the graphics chip instead of the processor.
            toggle(M_GPU3D, "3D ON GPU", Glass::I_CHIP, Menu::P_NONE, cfg.gpu3d,
                   "Draw the DS's 3D with the graphics card instead of the processor.", "Turn off if the picture looks wrong.");
            if (cfg.gpu3d && !UseGpu3D) menu.items.back().tip = "Not available on this device right now: game.log says why.";
#endif
#if !defined(__SWITCH__) && !defined(SSR_PHONE) && !defined(__vita__)
            // ON: 360 lines while fast forwarding, for more frames a second.
            toggle(M_FFLOWRES, "FAST FORWARD LOW RES", Glass::I_FAST, Menu::P_NONE, cfg.ffLowRes,
                   "Draw the 3D at 360 lines while fast forwarding.", "More frames a second in fast forward.");
#endif
#if SSR_MENU_EMULATION
            // Read when the game starts (SwitchPlatform::Start); a change waits for the next start.
            picker(M_EMULATION, "EMULATION", Glass::I_CHIP, Menu::P_NONE, { "FAST JIT", "JIT", "INTERPRETER" }, !cfg.jit ? 2 : cfg.fastMem ? 0 : 1,
                   "How the DS's processors are run. Fast JIT is the quickest.", "Applies the next time the game starts.");
            if (cfg.jit != UseJit || (cfg.jit && cfg.fastMem != UseFastMem)) menu.items.back().value += " (NEXT START)";
#endif
        }
        else if(menuPage==PAGE_QUICK_ACTIONS)
        {
            add(M_OPEN_PC,"OPEN PC","");
            add(M_NOTHING,"ONLY WHILE THE FIELD IS FREE","",true);
            add(M_NOTHING,"OTHER ACTIONS NEED FURTHER MAPPING","",true);
            add(M_BACK,"BACK","");
        }
        else if(menuPage==PAGE_NUZLOCKE)
        {
            // NUZLOCKE TRACKER, a settings page: tracking on or off, reset, then what it has noted:
            // the Pokemon that fainted and the first wild one met in each area.
            settingsPage(Glass::I_POWER);
            auto noted=[&](const std::string& label,const std::string& value){
                add(M_NOTHING,label.c_str(),value,true);
                menu.items.back().kind=Menu::K_PLAIN;
            };
            section("RUN",Glass::I_POWER);
            toggle(M_RUN_ENABLED,"TRACKING",Glass::I_POWER,Menu::P_NONE,nuzlocke.Enabled(),
                   "Notes a Nuzlocke run as you play: the first wild Pok\xC3\xA9mon met in each area, and each one that faints.",
                   "A record only: the rules are not enforced, and loading a state does not undo it.");
            if(nuzlockeWriteFailed)noted("HISTORY COULD NOT BE SAVED","");
            add(M_RUN_RESET,"RESET RUN","");
            menu.items.back().kind=Menu::K_LINK;
            menu.items.back().icon=Glass::I_REWIND;
            menu.items.back().desc="Clear what the tracker has noted, to start a new run.";
            menu.items.back().tip="Your game and its save are not changed.";
            section(("FAINTED  ("+std::to_string(nuzlocke.Deaths().size())+")").c_str(),Glass::I_PEOPLE);
            for(auto entry:nuzlocke.Deaths())noted(Cheats::Fit(companionMetadata.Species(entry.second),30),"OUT");
            if(nuzlocke.Deaths().empty())noted("NONE YET","");
            section(("FIRST ENCOUNTERS  ("+std::to_string(nuzlocke.Encounters().size())+")").c_str(),Glass::I_POKEBALL);
            for(auto entry:nuzlocke.Encounters())noted("MAP "+std::to_string(entry.first),Cheats::Fit(companionMetadata.Species(entry.second),22));
            if(nuzlocke.Encounters().empty())noted("NONE YET","");
        }
        else if(menuPage==PAGE_RUN_CONFIRM)
        {
            // (A card with two buttons, as QUIT GAME?: Menu::DrawDialog.)
            add(M_RUN_RESET_CONFIRM,"RESET","");
            add(M_BACK,"CANCEL","");
            menu.style = 2;
            menu.dialogIcon = Glass::I_REWIND;
        }
        else if (menuPage == PAGE_PLAYBACK)
        {
            settingsPage(Glass::I_FAST);
            section("SPEED", Glass::I_FAST);
            toggle(M_FAST, "FAST FORWARD", Glass::I_FAST, Menu::P_NONE, fastLock,
                   "Keep the game fast forwarding until you turn it off.", "The fast forward button follows the Hold / Toggle setting below.");
            picker(M_FAST_BUTTON, "FAST FORWARD BUTTON", Glass::I_PAD, Menu::P_NONE, { "HOLD", "TOGGLE" }, cfg.fastButtonToggle ? 1 : 0,
                   "Hold: release to stop. Toggle: press once to start and again to stop.", "Applies to the keyboard, controller and on-screen fast forward button.");
            {
#ifdef __vita__
                static const int speeds[] = { 2, 3, 4 };
                int i = 0;
                while (i < 2 && speeds[i] < cfg.fastSpeed) i++;
                picker(M_FAST_SPEED, "FAST SPEED", Glass::I_GAUGE, Menu::P_NONE, { "2X", "3X", "4X" }, i,
                       "How much faster fast forward runs.", "Toggle with L + R during gameplay.");
#else
                static const int speeds[] = { 2, 3, 4, 8 };
                int i = 0;
                while (i < 3 && speeds[i] < cfg.fastSpeed) i++;
                picker(M_FAST_SPEED, "FAST SPEED", Glass::I_GAUGE, Menu::P_NONE, { "2X", "3X", "4X", "8X" }, i,
                       "How much faster fast forward runs.", "Higher speeds need a faster device.");
#endif
            }
            toggle(M_SMART_FAST, "SMART FAST", Glass::I_SPARKLE, Menu::P_NONE, cfg.smartFast,
                   "Fast forward only while walking around and through battle animations, not while text is shown or you choose.",
                   "So text and menus never fly past.");
            picker(M_SLOW_MOTION, "SLOW MOTION", Glass::I_GAUGE, Menu::P_NONE, { "OFF", "1/2", "1/4" }, cfg.slowDivisor == 4 ? 2 : cfg.slowDivisor == 2 ? 1 : 0,
                   "Run the game at half or a quarter of its speed.", "Handy for tricky timing.");
            section("ASSIST", Glass::I_REWIND);
            toggle(M_TURBO_A, "TURBO A", Glass::I_PAD, Menu::P_NONE, cfg.turboA,
                   "Holding A presses it again and again.", "Speeds through text and repeated choices.");
#ifndef __vita__
            picker(M_REWIND_MB, "REWIND MEMORY", Glass::I_REWIND, Menu::P_NONE, { "OFF", "64 MB", "128 MB" }, cfg.rewindMb == 128 ? 2 : cfg.rewindMb == 64 ? 1 : 0,
                   "Keep recent moments in memory so you can step back.", "More memory goes further back.");
            if (rewindHistory.Size())
            {
                add(M_REWIND, "REWIND", std::to_string(rewindHistory.Size()) + " SNAPSHOTS", true);
                MenuItem& it = menu.items.back();
                it.kind = Menu::K_LINK;
                it.icon = Glass::I_REWIND;
                it.desc = "Step back to the most recent moment kept in memory.";
                it.tip = "Your in-game save is kept as it is.";
            }
#endif
            // (RESET GAME: here now that the QUIT GAME tile asks only "are you sure?".)
            section("GAME", Glass::I_POWER);
            add(M_RESET, "RESET GAME", "");
            {
                MenuItem& it = menu.items.back();
                it.kind = Menu::K_LINK;
                it.icon = Glass::I_REWIND;
                it.desc = "Start the game again from its title screen, as turning a DS off and on.";
                it.tip = "Asks first. Progress since your last save in the game is lost.";
            }
        }
        else if (menuPage == PAGE_STATES)
        {
            for(int slot=0;slot<10;slot++)add(M_SLOT0+slot,("SLOT "+std::to_string(slot+1)).c_str(),StateSlots::Date(StateSlots::Path(quickState,slot)),true);
            if(StateSlots::Exists(undoLoadState))add(M_UNDO_LOAD,"UNDO LAST LOAD","");
            add(M_BACK,"BACK","");
        }
        else if (menuPage == PAGE_SLOT)
        {
            const std::string path=StateSlots::Path(quickState,stateSlot);
            add(M_NOTHING,("SLOT "+std::to_string(stateSlot+1)).c_str(),StateSlots::Date(path),true);
            add(M_SLOT_SAVE,"SAVE HERE",StateSlots::Exists(path)?"REPLACES SLOT":"");
            if(StateSlots::Exists(path))add(M_SLOT_LOAD,"LOAD","");
            if(StateSlots::Exists(path+".previous"))add(M_SLOT_PREVIOUS,"LOAD PREVIOUS","");
            add(M_BACK,"BACK","");
        }
        else if ((menuPage >= PAGE_COMPANION && menuPage <= PAGE_CLOCATION) || menuPage==PAGE_CBATTLE || menuPage==PAGE_CGUIDE || menuPage==PAGE_CGUIDEENTRY || menuPage==PAGE_CITEM || menuPage==PAGE_REFERENCE || menuPage==PAGE_RDETAIL || menuPage==PAGE_CMAP || menuPage==PAGE_CENCOUNTERS)
        {
            auto info = [&](const std::string& text, const char* shortLabel = nullptr) {
                // (On a settings page one row (shortLabel, else the words), the words in the preview;
                // on an old list, lines.)
                if (menu.style == 1) { add(M_NOTHING,shortLabel?shortLabel:text.c_str(),"",true); menu.items.back().kind = Menu::K_PLAIN; menu.items.back().desc = text; return; }
                for (const auto& line : Cheats::Lines(text,38)) add(M_NOTHING,line.c_str(),"",true);
            };
            auto species = [&](int id) { return companionMetadata.Species(id); };
            // (POKEDEX's entry for one Pokemon, P_CDEXMON, as POKEDEX and LOCATION list them: not seen
            // and not chosen yet, hidden.)
            auto dexEntry = [&](int id) {
                auto title = [](const std::string& t) { return CleanFont::Title(t); };
                const auto& snap = companionSnapshot;
                const bool seen = snap.dexReady && id < (int)snap.seen.size() && snap.seen[id];
                const bool caught = snap.dexReady && id < (int)snap.caught.size() && snap.caught[id];
                Menu::CompanionView::DexEntry e;
                e.id = id; e.seen = seen; e.caught = caught;
                e.hidden = !seen && !companionRevealed.count(id);
                e.name = title(species(id));
                companionMetadata.MonIcon(id, false, e.icon);
                if (!e.hidden)
                {
                    e.type1 = companionMetadata.Type(id, 0);
                    e.type2 = companionMetadata.Type(id, 1);
                    if (id < (int)companionMetadata.descriptions.size()) e.desc = companionMetadata.descriptions[id];
                    for (char& ch : e.desc) if (ch == '\n' || ch == '\r') ch = ' ';
                    if (id < (int)companionMetadata.personal.size() && companionMetadata.personal[id].size() >= 6)
                        for (int i = 0; i < 6; i++) e.base[i] = companionMetadata.personal[id][i];
                    for (const auto& detail : companionMetadata.AbilityDetails(id))
                    {
                        const bool hiddenAbility = detail.rfind("HIDDEN ", 0) == 0;
                        const size_t colon = detail.find(": ");
                        const std::string name = title(colon == std::string::npos ? detail : detail.substr(colon + 2));
                        e.abilities.push_back(hiddenAbility ? name + " (hidden)" : name);
                    }
                    for (const auto& move : companionMetadata.LearnedMoves(id))
                    {
                        if (move.move <= 0) continue;
                        Menu::CompanionView::DexEntry::Learn l;
                        l.level = move.level; l.move = title(companionMetadata.Move(move.move));
                        const auto info = companionMetadata.MoveData(move.move);
                        if (info.ready) l.type = info.type;
                        e.learns.push_back(l);
                    }
                    std::stable_sort(e.learns.begin(), e.learns.end(), [](const auto& a, const auto& b) { return a.level < b.level; });
                    for (const auto& detail : companionMetadata.EvolutionDetails(id))
                    {
                        // ("EVOLVES TO QUILAVA: LEVEL 14" as "Evolves into Quilava: Level 14")
                        std::string line = title(detail);
                        const size_t to = line.find(' ');
                        const size_t name = line.find(' ', to + 1);
                        if (to != std::string::npos && name != std::string::npos) line = "Evolves into" + line.substr(name);
                        e.evolutions.push_back(line);
                    }
                }
                return e;
            };
            if (menuPage == PAGE_COMPANION)
            {
                // A settings page (ui_settings.h): YOUR GAME, HELP and OPTIONS, each row's preview
                // showing what the game holds now (Menu::companion: P_CPARTY, P_CBAG, P_CDEX,
                // P_CPLACE). PokeDaisy credited in the header.
                settingsPage(Glass::I_POKEBALL);
                menu.headerNote = "BASED ON POKEDAISY";
                auto link = [&](int id, const char* label, int icon, int preview, const std::string& value, const char* desc, const char* tip = "") {
                    add(id, label, value, true);
                    MenuItem& it = menu.items.back();
                    it.kind = Menu::K_LINK;
                    it.icon = icon;
                    it.preview = preview;
                    it.desc = desc;
                    it.tip = tip;
                };
                fillCompanionView(menu.companion);
                const Menu::CompanionView& cv = menu.companion;
                const auto& snap = companionSnapshot;
                int itemsTotal = 0;
                for (const auto& pocket : cv.pockets) itemsTotal += pocket.total;
                // (The live companion, on or off: first, as the thing most often changed here.)
                section("WHILE YOU PLAY", Glass::I_WINDOW);
                toggle(M_PARTY_HUD, "HUD", Glass::I_PEOPLE, Menu::P_NONE, cfg.partyHud,
                       "Your party's levels and HP, and a small map with you on it, in a corner while you play.", "Hidden while the Companion Window is on.");
                toggle(M_STATUS_BAR, "STATUS BAR", Glass::I_GLOBE, Menu::P_NONE, cfg.statusBar,
                       "A slim strip at the top of the game: where you are, your Poke Balls, the time and the battery.", "As PokeDaisy's.");
                toggle(M_COMPANION_OVERLAY, "COMPANION WINDOW", Glass::I_WINDOW, Menu::P_NONE, cfg.companionOverlay,
                       "Made for dual screens: party, bag, map, Pokedex, battle and guide beside the game, or in a corner card. Tap a tab or click the left stick to change it. A custom left-stick button binding takes priority.",
                       "Battle opens by itself when a battle starts. The HUD and status bar are hidden while this is on.");
                section("YOUR GAME", Glass::I_POKEBALL);
                if (snap.ready)
                {
                    link(M_CPARTY, "PARTY", Glass::I_PEOPLE, Menu::P_CPARTY, std::to_string(snap.party.size()),
                         "Your team as it is now. Open it for each one's stats, moves, nature and what it learns next.");
                    link(M_CBAG, "BAG", Glass::I_LOAD, Menu::P_CBAG, std::to_string(itemsTotal) + " ITEMS",
                         "Every pocket of your bag. Open an item for what the game says about it.", "View only: use items through the game.");
                    link(M_CDEX, "POKEDEX", Glass::I_INFO, snap.dexReady ? Menu::P_CDEX : Menu::P_NONE, snap.dexReady ? std::to_string(cv.caught) + " CAUGHT" : "NOT READY",
                         "Seen and caught, with each Pokemon's evolutions, base stats and abilities.");
                    link(M_CLOCATION, "LOCATION", Glass::I_GLOBE, Menu::P_CPLACE, Cheats::Fit(companionMetadata.PlaceName(snap.map), 16),
                         "Where you are on the region's map, and what can be caught here.");
                    link(M_CBATTLE, "BATTLE INFO", Glass::I_SPARKLE, cv.battle.empty() ? Menu::P_NONE : Menu::P_CBATTLE, cv.battle.empty() ? "" : "IN BATTLE",
                         "During a battle: the Pokemon on the field and how types match up.", "Type matchups only: abilities and items are not counted.");
                }
                else
                {
                    add(M_NOTHING, snap.message.empty() ? "START OR LOAD A GAME" : snap.message.c_str(), "", true);
                    menu.items.back().disabled = true;
                    menu.items.back().desc = "The companion reads your party, bag and Pokedex from the game once it is running.";
                }
                section("HELP", Glass::I_INFO);
                if (!companionGuide.empty())
                    link(M_CGUIDE, "GUIDE", Glass::I_CHEATS, Menu::P_NONE, std::to_string(companionGuide.size()) + " PAGES",
                         "Hints for each part of the game, the answer hidden until you ask for it.", "From PokeDaisy's guides.");
                link(M_NUZLOCKE, "NUZLOCKE TRACKER", Glass::I_POWER, Menu::P_NONE, onOff(nuzlocke.Enabled()),
                     "Keeps the rules of a Nuzlocke run: one catch per area, and fainted Pokemon count as gone.");
                link(M_REFERENCE, "SEARCH REFERENCE", Glass::I_GLOBE, Menu::P_NONE, "",
                     "Look up any Pokemon, item, move, place or trainer's team in your game.", "Includes things you have not seen yet.");
                link(M_MATCHUPS, "TYPE MATCHUPS", Glass::I_GRID, Menu::P_NONE, "",
                     "How well each type of attack does against one or two types.");
                section("OPTIONS", Glass::I_GEAR);
                toggle(M_EXTRA0 + 0, "LIVE UPDATES", Glass::I_SPARKLE, Menu::P_NONE, cfg.liveCompanion,
                       "Keep these pages up to date as you play.", "Off: they are read when you open them.");
                toggle(M_EXTRA0 + 1, "QUICK ACTIONS", Glass::I_FAST, Menu::P_NONE, cfg.quickActions,
                       "Game actions from here, as opening the PC, in versions they have been checked with.", "Each one still asks you to choose it.");
                if (cfg.quickActions && pokeActions.Supported() && !opt.lockstep)
                    link(M_OPEN_PC, "OPEN PC", Glass::I_CHIP, Menu::P_NONE, "", "Open the PC's boxes from here.");
            }
            else if(menuPage==PAGE_REFERENCE)
            {
                // SEARCH REFERENCE, a settings page: what to look in and the search, then the results,
                // each opening its entry.
                settingsPage(Glass::I_GLOBE);
                section("FIND",Glass::I_GLOBE);
                picker(M_REFERENCE_KIND,"LOOK IN",Glass::I_GRID,Menu::P_NONE,{"POKEMON","ITEMS","MOVES","PLACES","TRAINER TEAMS"},companionReferenceKind,
                       "What to look through: everything in your game, including what you have not seen yet.","");
                add(M_REFERENCE_QUERY,"SEARCH",companionQuery.empty()?"EVERYTHING":Cheats::Fit(companionQuery,18),true);
                menu.items.back().kind=Menu::K_LINK;
                menu.items.back().icon=Glass::I_GLOBE;
                menu.items.back().desc="Type part of a name to narrow the list.";
                auto entries=companionMetadata.ReferenceEntries(companionReferenceKind,companionQuery);
                section(("RESULTS  ("+std::to_string(entries.size())+")").c_str(),Glass::I_INFO);
                for(const auto& entry:entries)
                {
                    add(M_RRESULT0+entry.first,Cheats::Fit(entry.second,32).c_str(),companionReferenceKind==0?std::to_string(entry.first):std::string(),true);
                    menu.items.back().kind=Menu::K_LINK;
                    menu.items.back().desc="Open its full entry.";
                }
                if(entries.empty())info("NO MATCHES. CHANGE OR CLEAR THE SEARCH.","NO MATCHES");
            }
            else if(menuPage==PAGE_RDETAIL)
            {
                // A reference entry (a move, a trainer's team or a place), a settings page of rows.
                settingsPage(Glass::I_GLOBE);
                const char* refTip="Reference values from your game: what happens in play can change them.";
                auto row=[&](const std::string& label,const std::string& value,const std::string& desc=""){
                    add(M_NOTHING,label.c_str(),value,true);
                    MenuItem& it=menu.items.back();
                    it.kind=Menu::K_PLAIN;
                    it.desc=desc;
                    it.tip=refTip;
                };
                if(companionReferenceKind==2)
                {
                    const std::string name=companionMetadata.Move(companionReferenceId);
                    section("MOVE",Glass::I_PLAY);
                    auto move=companionMetadata.MoveData(companionReferenceId);
                    if(move.ready)
                    {
                        row(name,CompanionTypes::Name(move.type));
                        row("CATEGORY",move.category==0?"PHYSICAL":move.category==1?"SPECIAL":"STATUS");
                        row("POWER",move.power>0?std::to_string(move.power):std::string("-"));
                        row("ACCURACY",move.accuracy?std::to_string(move.accuracy)+"%":std::string("NEVER MISSES"));
                        row("PP",std::to_string(move.pp));
                    }
                    else row(name,"","No checked record of this move in your game.");
                }
                else if(companionReferenceKind==4)
                {
                    const std::string trainer=Companion::Metadata::Name(companionMetadata.trainerNames,companionReferenceId,"TRAINER");
                    menu.headerNote=trainer;
                    auto team=companionMetadata.TrainerTeam(companionReferenceId);
                    if(team.empty()){section("TEAM",Glass::I_PEOPLE);row("NO CHECKED TEAM RECORD","","Your game's data has no checked team for this trainer.");}
                    int n=0;
                    for(const auto& mon:team)
                    {
                        section((std::to_string(++n)+".  "+companionMetadata.Species(mon.species)).c_str(),Glass::I_POKEBALL);
                        std::string moves;
                        for(int move:mon.moves)if(move)moves+=(moves.empty()?"":", ")+CleanFont::Title(companionMetadata.Move(move));
                        const std::string about=(mon.customMoves?"Its own moves: ":"Moves by level: ")+moves+".";
                        row("LEVEL",std::to_string(mon.level),about);
                        if(mon.item)row("HOLDING",companionMetadata.ItemName(mon.item),about);
                        if(mon.form)row("FORM",std::to_string(mon.form),about);
                        for(int move:mon.moves)if(move)row(companionMetadata.Move(move),"",about);
                    }
                }
                else
                {
                    const std::string place=Companion::Metadata::Name(companionMetadata.places,companionReferenceId,"PLACE");
                    section("PLACE",Glass::I_GLOBE);
                    row(place,"","Open LOCATION for where you are now.");
                    std::set<int> shownSets;
                    for(size_t map=0;map<companionMetadata.mapRecords.size();map++)
                    {
                        const auto& record=companionMetadata.mapRecords[map];
                        if(record.place!=companionReferenceId||record.encounter<0||!shownSets.insert(record.encounter).second)continue;
                        section(("WILD POKEMON  (MAP "+std::to_string(map)+")").c_str(),Glass::I_POKEBALL);
                        for(const auto& entry:companionMetadata.EncounterLines(map))row(entry,"");
                    }
                }
            }
            else if (menuPage == PAGE_CPARTY)
            {
                // A settings page of tall rows, one per Pokemon (its icon from the ROM, level, HP, held
                // item), the chosen one's summary in the preview (P_CMON: types, nature, ability,
                // stats with IVs and EVs, moves with PP, what it learns next). Open one for more.
                settingsPage(Glass::I_PEOPLE);
                menu.tallRows = true;
                fillCompanionView(menu.companion);
                const auto& party = menu.companion.party;
                for (size_t i = 0; i < party.size(); i++)
                {
                    const auto& m = party[i];
                    add(M_CPARTY0 + (int)i, m.name.c_str(), m.egg ? "" : m.item, true);
                    MenuItem& it = menu.items.back();
                    it.kind = Menu::K_LINK;
                    it.icon = Glass::I_POKEBALL;
                    it.preview = Menu::P_CMON;
                    it.choice = (int)i;
                    it.sub = m.egg ? std::string("Egg")
                           : std::string("Lv ") + std::to_string(m.level) + "  \xC2\xB7  " +
                             (m.hp ? std::to_string(m.hp) + " / " + std::to_string(m.maxHp) + " HP" : std::string("Fainted"));
                }
                if (party.empty()) info("NO POKEMON IN THE PARTY YET");
            }
            else if (menuPage == PAGE_CMON && companionMon>=0 && companionMon<(int)companionSnapshot.party.size())
            {
                // One Pokemon of the party, a settings page: its stats (with IVs and EVs), moves, what it
                // learns next and how types hit it, as rows; its summary card (P_CMON, as PARTY's
                // preview) beside every row but a move's, which says what the move is.
                settingsPage(Glass::I_PEOPLE);
                fillCompanionView(menu.companion);
                const auto& mon=companionSnapshot.party[companionMon];
                auto row=[&](const std::string& label,const std::string& value,const std::string& desc="",bool card=true){
                    add(M_NOTHING,label.c_str(),value,true);
                    MenuItem& it=menu.items.back();
                    it.kind=Menu::K_PLAIN;
                    it.desc=desc;
                    if(card){it.preview=Menu::P_CMON;it.choice=companionMon;}
                };
                const std::string name=mon.nickname.empty()?species(mon.species):mon.nickname;
                section("SUMMARY",Glass::I_PEOPLE);
                row(mon.egg?std::string("EGG"):species(mon.species),"LV "+std::to_string(mon.level));
                if(!mon.egg)
                {
                    row("HP",std::to_string(mon.hp)+" / "+std::to_string(mon.maxHp)+(mon.status?"  "+std::string(Companion::Status(mon.status)):std::string()));
                    row("HOLDING",mon.item?companionMetadata.ItemName(mon.item):std::string("NOTHING"));
                    section("STATS",Glass::I_GAUGE);
                    static const char* statNames[]={"HP","ATTACK","DEFENCE","SPEED","SP. ATK","SP. DEF"};
                    for(int i=0;i<6;i++)
                        row(statNames[i],std::to_string(mon.stats[i])+"   IV "+std::to_string(mon.iv[i])+"   EV "+std::to_string(mon.ev[i]));
                    section("MOVES",Glass::I_PLAY);
                    for(int i=0;i<4;i++)
                    {
                        if(!mon.moves[i])continue;
                        std::string desc;
                        auto move=companionMetadata.MoveData(mon.moves[i]);
                        if(move.ready)
                        {
                            desc=std::string(CompanionTypes::Name(move.type))+" move, "+(move.category==0?"physical":move.category==1?"special":"status")+".";
                            if(move.power>0)desc+=" Power "+std::to_string(move.power)+".";
                            desc+=move.accuracy?" Accuracy "+std::to_string(move.accuracy)+"%.":std::string(" Never misses.");
                            desc+=" "+std::to_string(move.pp)+" PP at most before PP Ups.";
                        }
                        row(companionMetadata.Move(mon.moves[i]),"PP "+std::to_string(mon.pp[i]),desc,false);
                    }
                    const auto upcoming=companionMetadata.Upcoming(mon);
                    if(!upcoming.empty())
                    {
                        section("LEARNS NEXT",Glass::I_SPARKLE);
                        for(const auto& entry:upcoming)row(companionMetadata.Move(entry.move),"LV "+std::to_string(entry.level));
                    }
                    const int t1=companionMetadata.Type(mon.species,0),t2=companionMetadata.Type(mon.species,1);
                    if(CompanionTypes::Valid(t1))
                    {
                        section("TAKES FROM TYPES",Glass::I_INFO);
                        bool matchupUnavailable=false;
                        for(int atk=0;atk<18;atk++)if(CompanionTypes::Valid(atk))
                        {
                            const int pct=CompanionTypes::Multiplier(atk,t1,t2);
                            if(pct<0){matchupUnavailable=true;break;}
                            if(pct!=100)row(CompanionTypes::Name(atk),CompanionTypes::Label(pct));
                        }
                        if(matchupUnavailable)row("TYPE MATCHUPS","DATA UNAVAILABLE");
                    }
                }
                menu.headerNote=name;
            }
            else if(menuPage == PAGE_CBAG)
            {
                // A settings page: POCKET a picker whose preview is the pockets as cards (P_CBAG, the
                // one shown lit, each tapped to show it), then the pocket's items as tall-ish rows,
                // each with its icon from the ROM and how many; the chosen one's summary in the
                // preview (P_CITEM: what the game says of it, how many, who holds one).
                settingsPage(Glass::I_LOAD);
                menu.rowTall = 1.5f;
                fillCompanionView(menu.companion);
                Menu::CompanionView& cv = menu.companion;
                if (cv.money >= 0) menu.headerNote = MoneyText(cv.money); // (the money, as the games' bag shows it)
                const int pockets = (int)cv.pockets.size();
                if (pockets > 0 && (companionPocket < 0 || companionPocket >= pockets)) companionPocket = 0;
                std::vector<std::string> pocketNames;
                for (const auto& pk : cv.pockets) pocketNames.push_back(pk.name);
                picker(M_CPOCKET, "POCKET", Glass::I_LOAD, Menu::P_CBAG, pocketNames, companionPocket,
                       "The pocket of your bag shown below. Tap a pocket to show it.", "View only: use items through the game.");
                const std::string pocketName = companionPocket >= 0 && companionPocket < pockets ? cv.pockets[companionPocket].name : std::string();
                if (!pocketName.empty()) section(pocketName.c_str(), Glass::I_LOAD);
                for (const auto& item : companionSnapshot.items)
                {
                    if (item.pocket != companionPocket) continue;
                    Menu::CompanionView::BagItem b;
                    b.name = CleanFont::Title(companionMetadata.ItemName(item.id));
                    b.desc = companionMetadata.ItemDescription(item.id);
                    for (char& ch : b.desc) if (ch == '\n' || ch == '\r') ch = ' ';
                    b.pocket = pocketName;
                    b.quantity = item.quantity;
                    for (size_t i = 0; i < companionSnapshot.party.size(); i++)
                        if (companionSnapshot.party[i].item == item.id) b.heldBy.push_back((int)i);
                    companionMetadata.ItemIcon(item.id, b.icon);
                    cv.bag.push_back(b);
                    add(M_CITEM0 + item.id, b.name.c_str(), std::to_string(item.quantity), true);
                    MenuItem& it = menu.items.back();
                    it.kind = Menu::K_LINK;
                    it.preview = Menu::P_CITEM;
                    it.choice = (int)cv.bag.size() - 1;
                }
                if (cv.bag.empty()) info("THIS POCKET IS EMPTY");
            }
            else if(menuPage == PAGE_CITEM)
            {
                // One item, a settings page: how many and who holds one, beside BAG's card for it (P_CITEM).
                settingsPage(Glass::I_LOAD);
                fillCompanionView(menu.companion);
                Menu::CompanionView& cv=menu.companion;
                Menu::CompanionView::BagItem b;
                b.name=CleanFont::Title(companionMetadata.ItemName(companionItem));
                b.desc=companionMetadata.ItemDescription(companionItem);
                for(char& ch:b.desc)if(ch=='\n'||ch=='\r')ch=' ';
                for(const auto& item:companionSnapshot.items)if(item.id==companionItem)
                {
                    b.quantity+=item.quantity;
                    if(item.pocket>=0&&item.pocket<(int)cv.pockets.size())b.pocket=cv.pockets[item.pocket].name;
                }
                for(size_t i=0;i<companionSnapshot.party.size();i++)if(companionSnapshot.party[i].item==companionItem)b.heldBy.push_back((int)i);
                companionMetadata.ItemIcon(companionItem,b.icon);
                cv.bag.push_back(b);
                auto row=[&](const std::string& label,const std::string& value){
                    add(M_NOTHING,label.c_str(),value,true);
                    MenuItem& it=menu.items.back();
                    it.kind=Menu::K_PLAIN;
                    it.preview=Menu::P_CITEM;
                    it.choice=0;
                    it.noArt=menu.items.size()>3; // (its icon on the first row only)
                };
                section("ITEM",Glass::I_LOAD);
                row(b.name,"");
                row("IN YOUR BAG",std::to_string(b.quantity));
                for(int h:b.heldBy)
                {
                    const auto& mon=companionSnapshot.party[h];
                    row("HELD BY",mon.nickname.empty()?companionMetadata.Species(mon.species):mon.nickname);
                }
            }
            else if(menuPage == PAGE_CDEX)
            {
                // A settings page: SHOW a picker whose preview is All, Seen and Caught as cards over
                // the seen and caught bars (P_CDEX), then the entries, each with its icon from the
                // ROM; the chosen one's summary in the preview (P_CDEXMON). An entry not yet seen
                // is hidden (a silhouette, "???") until chosen with Enter or a tap.
                settingsPage(Glass::I_INFO);
                menu.rowTall = 1.5f;
                fillCompanionView(menu.companion);
                Menu::CompanionView& cv = menu.companion;
                cv.dexMoves = companionDexMoves;
                const auto& snap = companionSnapshot;
                picker(M_CDEX_FILTER, "SHOW", Glass::I_INFO, Menu::P_CDEX, { "All", "Seen", "Caught" }, companionDexFilter,
                       "Which entries the list shows. Tap a card to choose.", "Entries you have not seen are hidden until you choose one.");
                section("NATIONAL POKEDEX", Glass::I_INFO);
                auto title = [](const std::string& t) { return CleanFont::Title(t); };
                for (int id = 1; id <= companionProfile.maxSpecies; id++)
                {
                    const bool seen = snap.dexReady && id < (int)snap.seen.size() && snap.seen[id];
                    const bool caught = snap.dexReady && id < (int)snap.caught.size() && snap.caught[id];
                    if (companionDexFilter == 1 && !seen) continue;
                    if (companionDexFilter == 2 && !caught) continue;
                    Menu::CompanionView::DexEntry e = dexEntry(id);
                    cv.dex.push_back(e);
                    char label[64];
                    snprintf(label, sizeof label, "%03d  %s", id, e.hidden ? "???" : e.name.c_str());
                    add(M_CDEX0 + id, label, caught ? "Caught" : seen ? "Seen" : "", true);
                    MenuItem& it = menu.items.back();
                    it.kind = Menu::K_LINK;
                    it.preview = Menu::P_CDEXMON;
                    it.choice = (int)cv.dex.size() - 1;
                }
                if (cv.dex.empty()) info(companionDexFilter == 2 ? "NOTHING CAUGHT YET" : "NOTHING SEEN YET");
            }
            else if(menuPage == PAGE_CDEXDETAIL)
            {
                // One Pokemon's entry (opened from the reference, so shown even if not seen yet), a
                // settings page: its stats, abilities, evolutions and the moves it learns as rows,
                // the entry card (P_CDEXMON, as POKEDEX's preview) beside them.
                settingsPage(Glass::I_INFO);
                fillCompanionView(menu.companion);
                Menu::CompanionView& cv = menu.companion;
                cv.dexMoves = companionDexMoves;
                const int id=companionSpecies;
                const bool wasShown=companionRevealed.count(id)>0;
                companionRevealed.insert(id);
                cv.dex.push_back(dexEntry(id));
                if(!wasShown)companionRevealed.erase(id);
                const auto& e=cv.dex.back();
                auto row=[&](const std::string& label,const std::string& value){
                    add(M_NOTHING,label.c_str(),value,true);
                    MenuItem& it=menu.items.back();
                    it.kind=Menu::K_PLAIN;
                    it.preview=Menu::P_CDEXMON;
                    it.choice=(int)cv.dex.size()-1;
                    it.noArt=menu.items.size()>3; // (its icon on the first row only)
                };
                char number[16];snprintf(number,sizeof number,"#%03d",id);
                menu.headerNote=number;
                section("ENTRY",Glass::I_INFO);
                row(e.name,e.caught?"CAUGHT":e.seen?"SEEN":"NOT SEEN");
                menuIds.back()=M_CDEX0+id; // (A on it: the card between the entry and its moves, as POKEDEX's)
                if(CompanionTypes::Valid(e.type1))row("TYPE",std::string(CompanionTypes::Name(e.type1))+(e.type2!=e.type1&&CompanionTypes::Valid(e.type2)?std::string(" / ")+CompanionTypes::Name(e.type2):""));
                section("BASE STATS",Glass::I_GAUGE);
                static const char* statNames[]={"HP","ATTACK","DEFENCE","SPEED","SP. ATK","SP. DEF"};
                for(int i=0;i<6;i++)row(statNames[i],std::to_string(e.base[i]));
                if(!e.abilities.empty()){section("ABILITIES",Glass::I_SPARKLE);for(const auto& a:e.abilities)row(a,"");}
                if(!e.evolutions.empty()){section("EVOLUTION",Glass::I_PEOPLE);for(const auto& ev:e.evolutions)row(ev,"");}
                if(!e.learns.empty()){section("LEARNS BY LEVEL",Glass::I_PLAY);for(const auto& l:e.learns)row(l.move,"LV "+std::to_string(l.level));}
            }
            else if(menuPage == PAGE_CBATTLE)
            {
                // A settings page: the FOE (its preview P_CBFOE: HP, types, ability, item and the types
                // that hit it hard), your Pokemon's MOVES against it (P_CBMOVE) and YOUR PARTY, each
                // with its best move against the foe and the foe's worst known move against it
                // (P_CBCOVER). Static matchups (CompanionBattle), as PokeDaisy's.
                settingsPage(Glass::I_GAUGE);
                menu.rowTall = 1.5f;
                menu.headerNote = "BASED ON POKEDAISY";
                fillCompanionView(menu.companion);
                Menu::CompanionView& cv = menu.companion;
                const auto& snap = companionSnapshot;
                auto title = [](const std::string& t) { return CleanFont::Title(t); };
                const char* staticTip = "Matchups from types and abilities alone: weather, stat changes and damage are not worked out.";
                if (snap.battlers.size() < 2 || !snap.battlers[1].species)
                {
                    section("NO BATTLE", Glass::I_GAUGE);
                    info("A BATTLE SHOWS HERE AS IT HAPPENS: THE FOE, YOUR MOVES AGAINST IT AND YOUR PARTY.", "SHOWS WHEN A BATTLE STARTS");
                }
                else
                {
                    const auto& own = snap.battlers[0];
                    const auto& foe = snap.battlers[1];
                    auto& f = cv.foe;
                    f.name = title(species(foe.species));
                    f.level = foe.level; f.hp = foe.hp; f.maxHp = foe.maxHp;
                    f.type1 = foe.type1; f.type2 = foe.type2 == foe.type1 ? -1 : foe.type2;
                    if (foe.ability) f.ability = title(Companion::Metadata::Name(companionMetadata.abilities, foe.ability, "ABILITY"));
                    if (foe.item) f.item = title(companionMetadata.ItemName(foe.item));
                    if (companionMetadata.MonIcon(foe.species, false, f.icon)) f.iconW = f.iconH = 32;
                    section("FOE", Glass::I_GAUGE);
                    add(M_NOTHING, f.name.c_str(), "Lv " + std::to_string(f.level), true);
                    {
                        MenuItem& it = menu.items.back();
                        it.kind = Menu::K_LINK;
                        it.preview = Menu::P_CBFOE;
                        it.desc = snap.trainerBattle ? "The trainer's Pokemon you are fighting." : "The wild Pokemon you are fighting.";
                        it.tip = staticTip;
                    }
                    // (Your Pokemon in battle, and its moves.)
                    if (own.species)
                    {
                        cv.mine = title(species(own.species));
                        section((CompanionBattle::Upper(species(own.species)) + "'S MOVES").c_str(), Glass::I_GAUGE);
                        for (int slot = 0; slot < 4; slot++)
                        {
                            if (!own.moves[slot]) continue;
                            Menu::CompanionView::BattleMove mv;
                            mv.name = title(companionMetadata.Move(own.moves[slot]));
                            const auto data = companionMetadata.MoveData(own.moves[slot]);
                            if (data.ready) { mv.type = data.type; mv.category = data.category; mv.power = data.power; mv.accuracy = data.accuracy; mv.maxPp = std::max(data.pp, own.pp[slot]); }
                            mv.pp = own.pp[slot];
                            const auto m = CompanionBattle::Evaluate(own.moves[slot], companionMetadata, own, foe);
                            mv.percent = m.known ? m.percent : -1;
                            if (!m.note.empty()) mv.note = CleanFont::Title(m.note) + ".";
                            cv.moves.push_back(mv);
                            const std::string value = mv.category == 2 ? std::string("Status") : mv.pp == 0 ? std::string("No PP") : MatchText(mv.percent);
                            add(M_NOTHING, mv.name.c_str(), value, true);
                            MenuItem& it = menu.items.back();
                            it.kind = Menu::K_LINK;
                            it.preview = Menu::P_CBMOVE;
                            it.choice = (int)cv.moves.size() - 1;
                            it.tip = staticTip;
                        }
                    }
                    // (Your party: the best of each one's moves against the foe, the worst of the foe's
                    // known moves against it, as CompanionBattle::PartyCoverage.)
                    section("YOUR PARTY", Glass::I_PEOPLE);
                    for (size_t i = 0; i < snap.party.size() && i < cv.party.size(); i++)
                    {
                        const auto& mon = snap.party[i];
                        if (mon.egg) continue;
                        Companion::Battler candidate;
                        candidate.species = mon.species; candidate.type1 = companionMetadata.Type(mon.species, 0); candidate.type2 = companionMetadata.Type(mon.species, 1);
                        candidate.ability = mon.ability; candidate.item = mon.item; candidate.status = mon.status; candidate.statusKnown = true;
                        Menu::CompanionView::Coverage cov;
                        cov.party = (int)i;
                        for (int slot = 0; slot < 4; slot++)
                            if (mon.moves[slot] && mon.pp[slot] > 0)
                            {
                                const auto m = CompanionBattle::Evaluate(mon.moves[slot], companionMetadata, candidate, foe);
                                if (m.known) cov.out = std::max(cov.out, m.percent);
                            }
                        for (int move : foe.moves)
                            if (move)
                            {
                                const auto m = CompanionBattle::Evaluate(move, companionMetadata, foe, candidate);
                                if (m.known) cov.in = std::max(cov.in, m.percent);
                            }
                        cv.coverage.push_back(cov);
                        const std::string value = mon.hp <= 0 ? std::string("Fainted") : "Hits " + MatchText(cov.out) + "  \xC2\xB7  Takes " + MatchText(cov.in);
                        add(M_NOTHING, cv.party[i].name.c_str(), value, true);
                        MenuItem& it = menu.items.back();
                        it.kind = Menu::K_LINK;
                        it.preview = Menu::P_CBCOVER;
                        it.choice = (int)cv.coverage.size() - 1;
                        it.tip = staticTip;
                    }
                }
            }
            else if(menuPage == PAGE_CGUIDE)
            {
                // A settings page: each question a row, its hint in the preview and its answer under
                // it once chosen with Enter or a tap (and hidden again the same way). PokeDaisy's
                // pages, credited in the header.
                settingsPage(Glass::I_CHEATS);
                menu.rowTall = 1.5f;
                menu.headerNote = "BASED ON POKEDAISY";
                // (The pages' capitals as the rest of the menus: "ILEX FOREST" as "Ilex Forest".)
                auto guideText = [](std::string t) {
                    auto swap = [&](const std::string& a, const std::string& b) { for (size_t at = t.find(a); at != std::string::npos; at = t.find(a, at + b.size())) t.replace(at, a.size(), b); };
                    swap("POKeMON", "POKEMON"); swap("POKeDEX", "POKEDEX"); swap("POKe", "POKE");
                    t = CleanFont::Title(t);
                    swap("Poke Ball", "Pok\xC3\xA9 Ball"); swap("Poke Mart", "Pok\xC3\xA9 Mart"); swap("S.s.", "S.S.");
                    return t;
                };
                section("QUESTIONS", Glass::I_CHEATS);
                for (size_t i = 0; i < companionGuide.size(); i++)
                {
                    Menu::CompanionView::GuideAnswer answer;
                    answer.text = guideText(companionGuide[i].answer);
                    answer.shown = companionGuideShown.count((int)i) > 0;
                    menu.companion.guide.push_back(answer);
                    add(M_GUIDE0 + (int)i, guideText(companionGuide[i].title).c_str(), answer.shown ? "Shown" : "", true);
                    MenuItem& it = menu.items.back();
                    it.kind = Menu::K_LINK;
                    it.preview = Menu::P_CGUIDE;
                    it.icon = answer.shown ? Glass::I_SPARKLE : Glass::I_INFO; // (shown: a sparkle)
                    it.choice = (int)i;
                    it.desc = "Hint: " + guideText(companionGuide[i].hint);
                }
            }
            else if(menuPage == PAGE_CGUIDEENTRY && companionGuideChoice<(int)companionGuide.size())
            {
                const auto& entry=companionGuide[companionGuideChoice];
                info(entry.title);
                info(companionGuideReveal?entry.answer:entry.hint);
                add(M_CGUIDE_REVEAL,companionGuideReveal?"HIDE ANSWER":"REVEAL ANSWER","");
            }
            else if(menuPage==PAGE_CENCOUNTERS)
            {
                settingsPage(Glass::I_POKEBALL);
                menu.headerNote=companionMetadata.PlaceName(companionSnapshot.map);
                section("WILD POKEMON",Glass::I_POKEBALL);
                auto entries=companionMetadata.EncounterLines(companionSnapshot.map);
                const char* about="From your game's encounter tables, for every time of day and season. Special and scripted encounters are not included.";
                if(entries.empty())info("YOUR GAME LISTS NO WILD POKEMON FOR THIS MAP.","NONE LISTED HERE");
                for(const auto& entry:entries){add(M_NOTHING,entry.c_str(),"",true);menu.items.back().kind=Menu::K_PLAIN;menu.items.back().desc=about;}
            }
            else if(menuPage == PAGE_CLOCATION)
            {
                // A settings page: WHERE YOU ARE (the region's map with you on it, P_CPLACE; Enter for
                // the full map), then what can be found here, a section for each way (grass, surf,
                // each rod), each Pokemon with its icon and levels, its POKEDEX entry in the preview
                // (hidden until chosen if not seen yet, as POKEDEX).
                settingsPage(Glass::I_GLOBE);
                menu.rowTall = 1.5f;
                fillCompanionView(menu.companion);
                Menu::CompanionView& cv = menu.companion;
                cv.dexMoves = companionDexMoves;
                const auto& snap = companionSnapshot;
                std::string where = snap.locationLive ? "Where you are now." : "Where you last went through a door: the game is not telling where you are exactly.";
                where += snap.repel > 0 ? " Repel: " + std::to_string(snap.repel) + " steps left." : " No Repel on.";
                add(M_CMAP, "WHERE YOU ARE", cv.place, true);
                {
                    MenuItem& it = menu.items.back();
                    it.kind = Menu::K_LINK;
                    it.icon = Glass::I_GLOBE;
                    it.preview = Menu::P_CPLACE;
                    it.desc = where;
                    it.tip = companionMetadata.regionMap.Ready() ? "A or tap: the full map." : "";
                }
                std::string method;
                const auto found = companionMetadata.Encounters(snap.map);
                for (const auto& enc : found)
                {
                    if (enc.method != method)
                    {
                        method = enc.method;
                        std::string head = method;
                        if (head == "GRASS / CAVE") head = "GRASS AND CAVES";
                        section(head.c_str(), Glass::I_POKEBALL);
                    }
                    Menu::CompanionView::DexEntry e = dexEntry(enc.species);
                    cv.dex.push_back(e);
                    const std::string lv = enc.low == 0 ? std::string("Lv varies") : "Lv " + std::to_string(enc.low) + (enc.high != enc.low ? "-" + std::to_string(enc.high) : "");
                    add(M_CDEX0 + enc.species, e.hidden ? "???" : e.name.c_str(), lv, true);
                    MenuItem& it = menu.items.back();
                    it.kind = Menu::K_LINK;
                    it.preview = Menu::P_CDEXMON;
                    it.choice = (int)cv.dex.size() - 1;
                }
                if (found.empty())
                {
                    section("FOUND HERE", Glass::I_POKEBALL);
                    info("NO WILD POKEMON LISTED HERE");
                }
            }
            if (menu.style == 0) add(M_BACK,"BACK",""); // (a settings page has its own, in the header)
        }
        else if (menuPage == PAGE_MATCHUPS)
        {
            add(M_NOTHING, "MANUAL TYPE CHART - GEN 3-5", "", true);
            add(M_NOTHING, "NO ABILITIES / ITEMS / MOVE EXCEPTIONS", "", true);
            add(M_TYPE1, "DEFENDER TYPE 1", CompanionTypes::Name(companionType1));
            add(M_TYPE2, "DEFENDER TYPE 2", CompanionTypes::Name(companionType2));
            for (int attack = 0; attack < 18; ++attack)
            {
                if (!CompanionTypes::Valid(attack)) continue;
                add(M_NOTHING, CompanionTypes::Name(attack),
                    CompanionTypes::Label(CompanionTypes::Multiplier(attack, companionType1, companionType2)), true);
            }
            add(M_NOTHING, "BASED ON POKEDAISY", "", true);
            add(M_NOTHING, "BY LIDOR ITZHARI", "", true);
            add(M_BACK, "BACK", "");
        }
        else if (menuPage == PAGE_CHEATS)
        {
            // A settings page (ui_settings.h): SEARCH, ON NOW and DATABASE INFO, then the codes: those
            // in no folder, and each folder, opening in place with its codes under it; each code
            // with OFF / ON, the preview saying what the database says about it. (Folders, counts
            // and hold-to-scroll follow WeeabooGod's suggestions, GitHub #16.)
            settingsPage(Glass::I_CHEATS);
            menu.listShare = 0.62f;
            if (cheatWhere == -3 && cheats.On() == 0) cheatWhere = -2;
            if (cheatWhere >= 0) cheatWhere = -2; // (folders open in place now)
            if (cheatOpen.size() != cheats.folders.size()) cheatOpen.assign(cheats.folders.size(), 0);
            menu.headerNote = std::to_string(cheats.On()) + " ON  \xC2\xB7  " + std::to_string(cheats.items.size()) + " CODES";
            const std::string careful = "Cheats can change the game and its save: back up your save before trying them.";
            auto cheatRow = [&](size_t i, int indent, bool showFolder) {
                const Cheats::Cheat& c = cheats.items[i];
                toggle(M_CHEAT0 + (int)i, c.name.c_str(), -1, Menu::P_NONE, c.on, "", "");
                MenuItem& it = menu.items.back();
                it.indent = indent;
                std::string d = c.note.empty() ? std::string("The database says nothing more about this one.") : c.note;
                if (showFolder && !c.category.empty()) d = "In " + c.category + ". " + d;
                it.desc = d;
                it.tip = c.group >= 0 ? "Only one in its folder can be on at a time. " + careful : careful;
            };
#ifndef __vita__
            section("FIND", Glass::I_CHEATS);
            add(M_CSEARCH, "SEARCH", cheatQuery.empty() ? "" : Cheats::Fit(cheatQuery, 18));
            menu.items.back().kind = Menu::K_LINK;
            menu.items.back().icon = Glass::I_GLOBE;
            menu.items.back().desc = "Find a code by name, in every folder.";
            menu.items.back().tip = "Type it on the keyboard on screen.";
            if (cheats.On() > 0)
            {
                add(M_CHEAT_ON, "ON NOW", std::to_string(cheats.On()));
                menu.items.back().kind = Menu::K_LINK;
                menu.items.back().icon = Glass::I_SPARKLE;
                menu.items.back().desc = "Every code that is on, from any folder, to turn off in one place.";
            }
            add(M_CINFO, "DATABASE INFO", std::to_string(cheats.items.size()) + " CODES");
            menu.items.back().kind = Menu::K_LINK;
            menu.items.back().icon = Glass::I_INFO;
            menu.items.back().desc = "Where the codes come from, and why a game might have none.";
            menu.items.back().tip = "The folders, counts and hold-to-scroll here follow suggestions by WeeabooGod (GitHub #16).";
            if (exclusives.Supported())
            {
                // (From the old CHEATS hub: not a code, but changes the game the same way.)
                toggle(M_BOTHVER, "OTHER VERSION POKEMON", Glass::I_POKEBALL, Menu::P_NONE, exclusives.on,
                       "Wild Pokémon of both versions appear, so ones only found in the other version can be caught here.",
                       "Turn it off to play this version as it came.");
            }
#endif
            if (cheatWhere == -4)
            {
                section(("RESULTS: " + Cheats::Fit(cheatQuery, 24)).c_str(), Glass::I_GLOBE);
                int matches = 0;
                for (size_t i = 0; i < cheats.items.size(); i++)
                    if (Cheats::Matches(cheats.items[i], cheatQuery)) { matches++; cheatRow(i, 0, true); }
                if (!matches) add(M_NOTHING, "NO MATCHING CODES", "", true);
            }
            else if (cheatWhere == -3)
            {
                section("ON NOW", Glass::I_SPARKLE);
                for (size_t i = 0; i < cheats.items.size(); i++)
                    if (cheats.items[i].on) cheatRow(i, 0, true);
            }
            else if (cheats.items.empty())
            {
                section("CODES", Glass::I_CHEATS);
                add(M_NOTHING, "NONE FOUND FOR THIS GAME", "", true);
                menu.items.back().desc = "Put usrcheat.dat, " + cheats.code + ".txt or " + cheats.code + ".mch in " + cheats.folder + ".";
            }
            else
            {
                section("CODES", Glass::I_CHEATS);
                for (size_t i = 0; i < cheats.items.size(); i++)
                    if (cheats.items[i].category.empty()) cheatRow(i, 0, false);
                for (size_t f = 0; f < cheats.folders.size(); f++)
                {
                    const std::string& name = cheats.folders[f].name;
                    int total = 0, on = 0;
                    for (const Cheats::Cheat& c : cheats.items)
                        if (c.category == name) { total++; on += c.on; }
                    add(M_CFOLDER0 + (int)f, name.c_str(), on ? std::to_string(on) + " ON" : "");
                    MenuItem& it = menu.items.back();
                    it.kind = Menu::K_FOLDER;
                    it.choice = cheatOpen[f] ? 1 : 0;
                    it.desc = cheats.folders[f].note.empty() ? std::to_string(total) + " codes in this folder." : cheats.folders[f].note;
                    it.tip = cheatOpen[f] ? "A: close the folder." : "A: open the folder.";
                    if (cheatOpen[f])
                        for (size_t i = 0; i < cheats.items.size(); i++)
                            if (cheats.items[i].category == name) cheatRow(i, 1, false);
                }
            }
            if (menu.selected >= (int)menu.items.size())
                menu.selected = (int)menu.items.size() - 1;
        }
        else if (menuPage == PAGE_CSEARCH || menuPage == PAGE_RSEARCH)
        {
            // SEARCH: a keyboard (the Switch's own keyboard is not opened: it brought the console
            // down on some, with other homebrew running); a real keyboard types into it too.
            settingsPage(Glass::I_GLOBE);
            keyboard(menuPage == PAGE_RSEARCH ? companionQuery : cheatQuery, false,
                     menuPage == PAGE_RSEARCH ? "A Pokemon, move, item or place" : "Part of a code's name", false, "Search");
        }
        else if (menuPage == PAGE_CDETAIL && cheatDetail >= 0 && cheatDetail < (int)cheats.items.size())
        {
            const auto& c=cheats.items[cheatDetail];
            add(M_CDETAIL_TOGGLE, "ENABLED", onOff(c.on));
            auto lines=[&](const std::string& text) {for(const auto& l:Cheats::Lines(text))add(M_NOTHING,l.c_str(),"",true);};
            lines(c.name);
            if (!c.category.empty()) lines("FOLDER: "+c.category);
            if (c.group >= 0) lines("ONLY ONE CODE IN THIS GROUP CAN BE ON.");
            std::string description=c.note;
            if(description==c.name)description.clear();
            else if(description.rfind(c.name+": ",0)==0)description=description.substr(c.name.size()+2);
            if (!description.empty()) lines(description);
            add(M_BACK, "BACK", "");
        }
        else if (menuPage == PAGE_CINFO)
        {
            add(M_NOTHING, "GAME", cheats.code, true);
            add(M_NOTHING, "CODES FOUND", std::to_string(cheats.items.size()), true);
            if (!cheats.folder.empty())
                for(const auto& l:Cheats::Lines("FOLDER: "+Cheats::Shown(cheats.folder,4096)))add(M_NOTHING,l.c_str(),"",true);
            for (const auto& source:cheats.sources)
                for(const auto& l:Cheats::Lines("LOADED: "+Cheats::Shown(source,4096)))add(M_NOTHING,l.c_str(),"",true);
            for(const auto& issue:cheats.messages)
                for(const auto& l:Cheats::Lines(issue))add(M_NOTHING,l.c_str(),"",true);
            if (cheats.sources.empty())
                for(const auto& l:Cheats::Lines("NO CHEAT FILE LOADED. PUT USRCHEAT.DAT, "+cheats.code+".TXT OR "+cheats.code+".MCH IN THE CHEATS FOLDER."))add(M_NOTHING,l.c_str(),"",true);
            add(M_BACK, "BACK", "");
        }
        else if (menuPage == PAGE_BACKUPS)
        {
            // SAVE BACKUPS, a settings page: the backups of this game's save, newest first, each
            // asking before it is restored.
            settingsPage(Glass::I_LOAD);
            section(("BACKUPS  ("+std::to_string(saveBackups.size())+")").c_str(),Glass::I_LOAD);
            for(size_t i=0;i<saveBackups.size();i++)
            {
                add(M_BACKUP0+(int)i,saveBackups[i].label.c_str(),i==0?"NEWEST":"",true);
                MenuItem& it=menu.items.back();
                it.kind=Menu::K_LINK;
                it.icon=Glass::I_SAVE;
                it.desc="Your game's save as it was then. Choose it to restore it: you are asked first.";
                it.tip="Your save now is kept as before-restore.sav.";
            }
            if(saveBackups.empty())
            {
                add(M_NOTHING,"NO BACKUPS YET","",true);
                menu.items.back().kind=Menu::K_PLAIN;
                menu.items.back().desc="A backup of the game's save is made as you play.";
            }
        }
        else if (menuPage == PAGE_RESTORE_CONFIRM)
        {
            // (A card with two buttons, as QUIT GAME?: Menu::DrawDialog.)
            add(M_RESTORE_CONFIRM,"RESTORE","");
            add(M_BACK,"CANCEL","");
            menu.style = 2;
            menu.dialogIcon = Glass::I_LOAD;
        }
        else if (menuPage == PAGE_LOAD_CONFIRM)
        {
            // (A card with two buttons, as QUIT GAME?: Menu::DrawDialog.)
            add(M_LOAD_CONFIRM,"LOAD","");
            add(M_BACK,"CANCEL","");
            menu.style = 2;
            menu.dialogIcon = Glass::I_LOAD;
        }
        else if (menuPage == PAGE_RA_LIST)
        {
            // ACHIEVEMENTS, a settings page: those still to earn, then those earned, each with its
            // points; what it asks for in the preview, its details a press away.
            settingsPage(Glass::I_TROPHY);
            int earned = 0;
            for (const auto& a : achList) if (a.unlocked) earned++;
            menu.headerNote = std::to_string(earned) + " OF " + std::to_string(achList.size()) + " EARNED";
            if (achList.empty())
            {
                add(M_NOTHING, "NONE LOADED", "", true);
                menu.items.back().kind = Menu::K_PLAIN;
                menu.items.back().desc = "This game's achievements have not loaded: check RetroAchievements is on and you are logged in.";
            }
            for (int pass = 0; pass < 2; pass++)
            {
                const int count = pass == 0 ? (int)achList.size() - earned : earned;
                if (count > 0) section((std::string(pass == 0 ? "TO EARN" : "EARNED") + "  (" + std::to_string(count) + ")").c_str(), Glass::I_TROPHY);
                for (size_t i = 0; i < achList.size(); i++)
                {
                    if (achList[i].unlocked != (pass == 1)) continue;
                    add(M_ACH0 + (int)i, raTitle(achList[i].title).c_str(), std::to_string(achList[i].points) + " PTS", true);
                    MenuItem& it = menu.items.back();
                    it.kind = Menu::K_LINK;
                    it.icon = Glass::I_TROPHY;
                    it.desc = achList[i].description + (achList[i].progress.empty() ? "" : " So far: " + achList[i].progress + ".");
                    it.tip = "Choose it for its details.";
#ifdef __vita__
                    const int rowIdx = (int)menu.items.size() - 1;
                    const int focusIdx = menu.selected >= 0 ? menu.selected : 0;
                    const bool allowFetch = std::abs(rowIdx - focusIdx) <= 10;
                    if (Achievements::Badge(achList[i].badge, !achList[i].unlocked, it.thumb, it.thumbW, it.thumbH, allowFetch)) it.icon = -1;
#else
                    if (Achievements::Badge(achList[i].badge, !achList[i].unlocked, it.thumb, it.thumbW, it.thumbH)) it.icon = -1; // (its badge, grey until earned)
#endif
                }
            }
        }
        else if (menuPage == PAGE_RA_DETAIL && achDetail >= 0 && achDetail < (int)achList.size())
        {
            // One achievement's details: the title is the box's, the description under it.
            const Achievements::Row& r = achList[achDetail];
            settingsPage(Glass::I_TROPHY);
            section("DETAILS", Glass::I_TROPHY); // (its name in the header, and over the preview)
            std::vector<uint32_t> badge; int badgeW = 0, badgeH = 0;
            const bool hasBadge = Achievements::Badge(r.badge, !r.unlocked, badge, badgeW, badgeH);
            auto withBadge = [&]() { if (hasBadge) { MenuItem& it = menu.items.back(); it.thumb = badge; it.thumbW = badgeW; it.thumbH = badgeH; it.noArt = true; } }; // (the badge large in the preview, beside every row)
            add(M_ACH_POINTS, raTitle(r.title).c_str(), std::to_string(r.points) + " PTS", true);
            menu.items.back().desc = r.description; menu.items.back().kind = Menu::K_PLAIN; withBadge();
            std::string status = r.unlocked ? "UNLOCKED" : r.progress.empty() ? "NOT YET" : "SO FAR " + r.progress;
            if (r.unlocked && r.unlockTime > 0)
            {
                const time_t t = (time_t)r.unlockTime;
                if (const struct tm* lt = localtime(&t))
                {
                    static const char* months[] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };
                    status = "UNLOCKED " + std::to_string(lt->tm_mday) + " " + months[lt->tm_mon % 12] + " " + std::to_string(1900 + lt->tm_year);
                }
            }
            add(M_ACH_STATUS, "STATUS", status, true);
            menu.items.back().desc = r.description; menu.items.back().kind = Menu::K_PLAIN; withBadge();
            if (r.rarity > 0)
            {
                char rare[32];
                snprintf(rare, sizeof rare, "%.1f%% OF PLAYERS", r.rarity);
                add(M_ACH_RARITY, "HAVE IT", rare, true);
                menu.items.back().kind = Menu::K_PLAIN;
                menu.items.back().desc = r.description;
                withBadge();
            }
        }
        else if (menuPage == PAGE_RA)
        {
            if (raTyping)
            {
                // LOG IN: a keyboard, the user name and then the password (shown as stars).
                settingsPage(Glass::I_TROPHY);
                keyboard(raTyped, raTyping == 2, raTyping == 1 ? "RetroAchievements user name" : "RetroAchievements password", true,
                         raTyping == 1 ? "Next" : "Log In");
            }
            else
            {
                // RETROACHIEVEMENTS, a settings page: on or off, the account (log in or out), this
                // game's achievements.
                settingsPage(Glass::I_TROPHY);
                section("STATUS", Glass::I_TROPHY);
                toggle(M_RA_ON, "RETROACHIEVEMENTS", Glass::I_TROPHY, Menu::P_NONE, cfg.ra.on,
                       "Earn achievements from retroachievements.org as you play.", "Needs an internet connection and a free account there.");
                section("ACCOUNT", Glass::I_PEOPLE);
                add(M_RA_ACCOUNT, "USER", Achievements::AccountLine(), true);
                menu.items.back().kind = Menu::K_PLAIN;
                menu.items.back().icon = Glass::I_PEOPLE;
                {
                    // (Why a login failed, as a sentence, in the preview: "Could not check the server: ...")
                    std::string why = Achievements::LoggedIn() ? std::string() : Achievements::Detail();
                    for (size_t i = 1; i < why.size(); i++) why[i] = (char)std::tolower((unsigned char)why[i]);
                    menu.items.back().desc = !why.empty() ? why : "The RetroAchievements account achievements are earned for.";
                }
                add(M_RA_LOGIN, Achievements::LoggedIn() ? "LOG OUT" : "LOG IN", "");
                menu.items.back().kind = Menu::K_LINK;
                menu.items.back().icon = Glass::I_POWER;
                menu.items.back().desc = Achievements::LoggedIn() ? "Log this console out of your account." : "Type your user name and password on the keyboard on screen.";
                menu.items.back().tip = "Your password is used to log in once and is not kept.";
                section("THIS GAME", Glass::I_TROPHY);
                const std::string raTitle = Achievements::GameTitle();
                const std::string raStatus = Achievements::GameLine();
                add(M_RA_GAME, "GAME", cfg.ra.on ? (!raTitle.empty() ? Cheats::Fit(raTitle, 24) : raStatus) : "-", true);
                menu.items.back().kind = Menu::K_PLAIN;
                menu.items.back().icon = Glass::I_PLAY;
                menu.items.back().desc = !cfg.ra.on ? "Turn RetroAchievements on to see this game's achievements."
                                       : !raTitle.empty() ? (raTitle + " - " + raStatus + ".")
                                       : "Whether RetroAchievements knows this game, and its achievements.";
                if (cfg.ra.on && Achievements::Loaded())
                {
                    add(M_RA_LIST, "ACHIEVEMENTS", raStatus);
                    menu.items.back().kind = Menu::K_LINK;
                    menu.items.back().icon = Glass::I_TROPHY;
                    menu.items.back().desc = Achievements::Active()
                        ? "Every achievement for this game: those to earn and those earned."
                        : "Achievements are paused while cheats are on. Turn cheats off to earn unlocks.";
                }
            }
        }
        else if (menuPage == PAGE_CONTROLS)
        {
            settingsPage(Glass::I_PAD);
            section("CONTROLS", Glass::I_PAD);
            add(M_CONTROLS, "KEYS AND BUTTONS", "");
            menu.items.back().kind = Menu::K_LINK;
            menu.items.back().icon = Glass::I_PAD;
            menu.items.back().desc = "Change which key or button does what: the DS's buttons, and Fulldex's own (pause menu, fast forward, swap screens, save and load state).";
            menu.items.back().tip = "The keyboard and controllers each keep their own.";
            // Fulldex's own four shortcuts at a glance, each with its key and its controller button.
            add(M_SHORTCUTS, "SHORTCUTS", "");
            menu.items.back().kind = Menu::K_LINK;
            menu.items.back().icon = Glass::I_FAST;
            menu.items.back().preview = Menu::P_SHORTCUTS;
            menu.items.back().desc = "Fulldex's own: fast forward, swap screens, save state and load state.";
            menu.items.back().tip = "Choose it to change them. Each can also be left without a key or button.";
            {
                const int acts[] = { Controls::FAST, Controls::SWAP, Controls::SAVE, Controls::LOAD };
                menu.shortcutKeys.clear();
                menu.shortcutPads.clear();
                for (int a : acts)
                {
                    menu.shortcutKeys.push_back(ctlHasKeyboard ? CleanFont::Title(Controls::KeyName(cfg.controls.Key(a))) : std::string());
                    const int in = cfg.controls.Pad(a, cfg.byLabel);
                    menu.shortcutPads.push_back(in < 0 ? std::string("-") : CleanFont::Title(Controls::InputName(in, Controls::StyleOf(pads.Current()))));
                }
            }
#ifdef SSR_PHONE
            add(M_TOUCHLAYOUT, "TOUCH CONTROLS", "");
            menu.items.back().kind = Menu::K_LINK;
            menu.items.back().icon = Glass::I_LAYOUT;
            menu.items.back().preview = Menu::P_TOUCH;
            menu.items.back().desc = "Move and resize the on-screen buttons.";
            menu.items.back().tip = "Drag them where your thumbs fall, then save.";
            // (The preview: the on-screen buttons where they are now, in parts of the screen.)
            // (touchPadForMenu: the on-screen controls, made after this function; null until then.)
            menu.touchShapes.clear();
            if (touchPadForMenu && touchPadForMenu->w > 0 && touchPadForMenu->h > 0)
            {
                const TouchPad& touchPad = *touchPadForMenu;
                const float tw = (float)touchPad.w, th = (float)touchPad.h;
                if (!touchPad.dpadHidden) menu.touchShapes.push_back({ touchPad.dpadX / tw, touchPad.dpadY / th, touchPad.dpadR / th, 0, 0, "" });
                for (const TouchPad::Button& b : touchPad.buttons)
                    if (!b.hidden) menu.touchShapes.push_back({ b.x / tw, b.y / th, b.r / th, b.w / tw, b.h / th, b.label ? b.label : "" });
            }
#endif
            toggle(M_STARTBTN, "START BUTTON", Glass::I_PLAY, Menu::P_NONE, cfg.startMenu,
                   "What the controller's Start button does: the DS's Start, or open this menu.", "The pause menu key or button opens it either way.");
            menu.items.back().choices = { "DS START", "PAUSE MENU" };
            menu.items.back().value = cfg.startMenu ? "PAUSE MENU" : "DS START";
#ifndef __SWITCH__
#ifdef __vita__
            toggle(M_BUTTONS, "BUTTONS", Glass::I_PAD, Menu::P_NONE, cfg.byLabel,
                   "PS Vita: Cross confirms and Circle cancels. DS positions: Circle confirms and Cross cancels. Triangle is Menu and Square is Item.",
                   "Choose whether Cross or Circle acts as confirm.");
            menu.items.back().choices = { "DS POSITIONS", "PS VITA" };
            menu.items.back().value = cfg.byLabel ? "PS VITA" : "DS POSITIONS";
#else
            // (Nothing to choose on the Switch: its labels are the DS's positions.)
            toggle(M_BUTTONS, "BUTTONS", Glass::I_PAD, Menu::P_NONE, cfg.byLabel,
                   "By position: the DS's A is the button on the right, where the DS has it. By label: the button marked A.",
                   "Matters on Xbox-style pads, where A is at the bottom, not on the right.");
            menu.items.back().choices = { "BY POSITION", "BY LABEL" };
            menu.items.back().value = cfg.byLabel ? "BY LABEL" : "BY POSITION";
#endif
            // (The preview: where the DS's A goes, the controller's right button or the one marked A.)
            menu.items.back().preview = Menu::P_PAD;
            menu.items.back().art = { Controls::DefaultPad(Controls::A, false), Controls::DefaultPad(Controls::A, true) };
#endif
#if !defined(__SWITCH__) && !defined(SSR_PHONE)
            toggle(M_PADTOUCH, "STICK TOUCH CURSOR", Glass::I_GAUGE, Menu::P_NONE, cfg.padTouch,
                   "Use a controller's stick as a cursor on the touch screen.", "Handy when playing with a controller away from the mouse."); // (the Switch and phones have touch screens)
#endif
        }
        // Every page in the glass settings style (Menu::style 1): one still built as the old list
        // (rows of words) is made into one here: BACK in the header, a row for each thing to choose
        // or read a value from, and its lines of text in the preview of each row.
        if (menu.style == 0 && menu.columns == 0 && menuPage != PAGE_CMAP && !menu.items.empty())
        {
            int icon = Glass::I_INFO;
            switch (menuPage)
            {
            case PAGE_BACKUPS: icon = Glass::I_LOAD; break;
            case PAGE_RA_LIST: case PAGE_RA_DETAIL: icon = Glass::I_TROPHY; break;
            case PAGE_CSEARCH: case PAGE_RSEARCH: case PAGE_REFERENCE: icon = Glass::I_GLOBE; break;
            case PAGE_CDETAIL: icon = Glass::I_CHEATS; break;
            case PAGE_CMON: icon = Glass::I_PEOPLE; break;
            case PAGE_STATES: case PAGE_SLOT: icon = Glass::I_SAVE; break;
            default: break;
            }
            const std::vector<MenuItem> oldItems = menu.items;
            const std::vector<int> oldIds = menuIds;
            const int oldSelectedId = menu.selected >= 0 && menu.selected < (int)oldIds.size() ? oldIds[menu.selected] : -1;
            // (Its lines of text, together: what the preview says of every row with nothing of its own.)
            std::string about;
            for (size_t i = 0; i < oldItems.size(); i++)
                if (oldIds[i] == M_NOTHING && oldItems[i].value.empty())
                    about += (about.empty() ? "" : " ") + oldItems[i].label;
            menu.items.clear();
            menuIds.clear();
            menu.style = 1;
            menu.pageIcon = icon;
            add(M_BACK, "BACK", "");
            menu.items.back().kind = Menu::K_BACK;
            for (size_t i = 0; i < oldItems.size(); i++)
            {
                const MenuItem& o = oldItems[i];
                if (oldIds[i] == M_BACK) continue;
                if (oldIds[i] == M_NOTHING && o.value.empty()) continue; // (its words: in the preview)
                MenuItem it = o;
                it.kind = o.info || oldIds[i] == M_NOTHING ? Menu::K_PLAIN : o.value.empty() ? Menu::K_LINK : Menu::K_PICKER;
                if (it.kind == Menu::K_PICKER) { it.choices = { o.value }; it.choice = 0; }
                if (it.desc.empty()) it.desc = about;
                menu.items.push_back(it);
                menuIds.push_back(oldIds[i]);
            }
            // (Only words: one row to show them.)
            if (menu.items.size() == 1 && !about.empty())
            {
                add(M_NOTHING, "DETAILS", "", true);
                menu.items.back().desc = about;
            }
            for (size_t i = 0; i < menuIds.size(); i++) if (menuIds[i] == oldSelectedId) menu.selected = (int)i;
            // (SEARCH: what is being looked for, in the header.)
            if (menuPage == PAGE_CSEARCH || menuPage == PAGE_RSEARCH)
            {
                const std::string& q = menuPage == PAGE_RSEARCH ? companionQuery : cheatQuery;
                menu.headerNote = "Find: " + (q.empty() ? std::string("everything") : q);
            }
        }
    };
    // To another page of the pause menu, on the row of item `select` (its first row: -1).
    int hubPage = -1; // the hub page last opened from a tile (SAVE and LOAD share their items)
    auto hubFor = [&](int id) -> int {
        switch (id)
        {
        case M_SAVESTATE: return PAGE_HUB_SAVE;
        case M_LOADSTATE: return PAGE_HUB_LOAD;
        case M_STATES: case M_BACKUPS: return hubPage == PAGE_HUB_LOAD ? PAGE_HUB_LOAD : PAGE_HUB_SAVE;
        case M_DISPLAY: case M_GRAPHICS: case M_PLAYBACK: case M_FAST: case M_SOUND: case M_CONTROLMENU: case M_EXTRAS:
        case M_QUICK_ACTIONS: return PAGE_HUB_SETTINGS;
        }
        return -1;
    };
    auto goPage = [&](int page, int select) {
        if (page == PAGE_MAIN)
        {
            if (select == M_FAST) select = M_PLAYBACK; // (PLAYBACK's first row: back to PLAYBACK in SETTINGS)
            if (hubFor(select) >= 0) page = hubFor(select);
        }
        if (page >= PAGE_HUB_SAVE && page <= PAGE_HUB_QUIT) hubPage = page;
        if (page != menuPage) { menu.scrollPx = 0; menu.freeScroll = false; } // (a new page opens at its top, its chosen row then kept in view)
        menu.npFocus = menu.npAction = -1;
        menu.pickWanted = -1;
        menuPage = page;
        buildMenu();
        menu.selected = 0;
        bool found = false;
        for (size_t i = 0; i < menuIds.size(); i++)
            if (menuIds[i] == select) { menu.selected = (int)i; found = true; }
        // (A settings page opens on its first row, not its back button or a heading; so too when the
        // row asked for is not on it. M_BACK: an old list's last row, now in the header.)
        if (menu.style == 1 && (!found || select == M_BACK || menu.items[menu.selected].kind == Menu::K_SECTION)) menu.selected = menu.FirstRow();
    };
    buildMenu();
    // RETROACHIEVEMENTS' LOG IN: on from the user name to the password, and the login; or not.
    auto raCancel = [&]() {
        raTyping = 0;
        raTyped.clear();
        SDL_StopTextInput();
        goPage(PAGE_RA, M_RA_LOGIN);
    };
    auto raNext = [&]() {
        if (raTyped.empty())
        {
            StartTyping(raTyping == 2 ? "RetroAchievements password" : "RetroAchievements user name", raTyping == 2); // (a phone's keyboard closed before anything was typed: again)
            return;
        }
        if (raTyping == 1)
        {
            raUser = raTyped;
            raTyped.clear();
            raTyping = 2;
        }
        else
        {
            Achievements::Login(raUser, raTyped);
            std::fill(raTyped.begin(), raTyped.end(), '\0');
            raTyped.clear();
            raTyping = 0;
            SDL_StopTextInput();
            goPage(PAGE_RA, M_RA_ACCOUNT); // (where the login's progress shows)
            return;
        }
        buildMenu();
    };
    // The keyboard's keys (Menu::keyGrid): a letter or sign typed, SPACE, DELETE, the letters
    // changed, or done (SEARCH's results; the log in's next step). False: not a key.
    auto keyPress = [&](int hit) -> bool {
        if (hit < 0 || hit >= (int)menuIds.size() || hit >= (int)menu.items.size()) return false;
        const int id = menuIds[hit];
        if (id < M_KEY0 || id > M_KEY_SYMBOLS) return false;
        const bool ra = menuPage == PAGE_RA && raTyping;
        std::string& t = ra ? raTyped : menuPage == PAGE_RSEARCH ? companionQuery : cheatQuery;
        const size_t cap = ra ? 128 : 48;
        if (id == M_KEY_DONE)
        {
            if (ra) raNext();
            else
            {
                SDL_StopTextInput();
                if (menuPage == PAGE_RSEARCH) goPage(PAGE_REFERENCE, M_REFERENCE_QUERY);
                else { cheatWhere = -4; goPage(PAGE_CHEATS, M_CSEARCH); }
            }
            return true;
        }
        if (id == M_KEY_LAYER) keyLayer = keyLayer == 0 ? 1 : 0; // (SHIFT: capitals or small letters)
        else if (id == M_KEY_SYMBOLS) keyLayer = keyLayer == 2 ? 1 : 2; // (signs, or back to the letters)
        else if (id == M_KEY_DEL)
        {
            // (One letter back, a whole one in UTF-8: a real keyboard may have typed it.)
            if (!t.empty()) t.pop_back();
            while (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0x80) t.pop_back();
            if (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0xC0) t.pop_back();
        }
        else if (t.size() < cap) t += id == M_KEY_SPACE ? std::string(" ") : menu.items[hit].label;
        buildMenu();
        return true;
    };

    std::string toast;
    uint32_t toastUntil = 0;
    std::string savedSettings; // (the settings file's text as last written: autosave)
    int shownFps = 0;
    uint32_t presented = 0, fpsSince = 0;
    auto say = [&](const std::string& msg) {
        toast = msg;
        toastUntil = frame + 120;
    };
    // CONTROLS choosing a key or button: done (or left as it was), or the action's cleared
    // (CLEAR BINDING: only Fulldex's own shortcuts, Controls::Clearable).
    auto captureEnd = [&]() {
        capturing = -1;
        capturePending = -1;
        navHoldOff = true;
        buildMenu();
    };
    auto captureClear = [&]() {
        if (capturing < 0 || !Controls::Bindings::Clearable(capturing)) return;
        if (ctlKeyboard) cfg.controls.ClearKey(capturing);
        else cfg.controls.ClearPad(capturing);
        cfg.Save(opt.config);
        say(std::string(Controls::ActionName(capturing)) + (ctlKeyboard ? " HAS NO KEY NOW" : " HAS NO BUTTON NOW"));
        captureEnd();
    };
    // The quick slot (SAVE STATE / LOAD STATE in the pause menu, and their keys and buttons).
    auto saveAt = [&](const std::string& path) {
        const bool saved=StateSlots::Save(path,[&](const std::string& temporary){return WriteSnapshot(*nds,temporary,frame);});
        if(saved && cfg.statePreviews)
        {
            statePreview.Clear();
            std::vector<uint32_t> pixels(256 * 384);
            for(int i=0;i<2;i++)memcpy(pixels.data()+i*256*192,nds->GPU.Framebuffer[nds->GPU.FrontBuffer][i].get(),256*192*4);
            SDL_Surface* image=SDL_CreateRGBSurfaceWithFormatFrom(pixels.data(),256,384,32,256*4,SDL_PIXELFORMAT_ARGB8888);
            if(image){SDL_SaveBMP(image,(path+".bmp").c_str());SDL_FreeSurface(image);}
        }
        say(saved?"STATE SAVED":"SAVE STATE FAILED - PREVIOUS STATE KEPT");
    };
    auto saveQuick = [&]() {saveAt(quickState);};
    auto resetGame = [&]() {
        rewindHistory.Clear();
        pk_nds_call_reset();
        Achievements::Reset();
#ifdef __vita__
        if (audio) clearAudio();
        nds->HLE7Enabled = !opt.lockstep && !(std::getenv("SSR_ARM7_LLE") && std::getenv("SSR_ARM7_LLE")[0] == '1');
#endif
        nds->Reset(); nds->SetupDirectBoot("game.nds"); nds->Start();
        rc_reset(); Achievements::Reset(); SetClock(*nds, false);
    };
    auto loadQuickNow = [&]() {
        // LOAD STATE: back where the state was made, the in-game save kept as it is. A state
        // carries the save as it was then, which would otherwise replace the newer one on the
        // next write (#33).
        std::vector<u8> keep;
        if (const u8* cur = nds->GetNDSSave(); cur && nds->GetNDSSaveLength())
            keep.assign(cur, cur + nds->GetNDSSaveLength());
        if(!StateSlots::Exists(pendingState)) {say("NO STATE TO LOAD");return;}
        if(pendingState!=undoLoadState && !StateSlots::Save(undoLoadState,[&](const std::string& temporary){return WriteSnapshot(*nds,temporary,frame);}))
        {say("LOAD CANCELLED - COULD NOT KEEP UNDO STATE");return;}
        Savestate beforeLoad;
        if(!nds->DoSavestate(&beforeLoad)||beforeLoad.Error){say("LOAD CANCELLED - COULD NOT KEEP RECOVERY STATE");return;}
        beforeLoad.Finish();
        if (!ReadSnapshot(*nds, pendingState, nullptr))
        {
            Savestate recover(beforeLoad.Buffer(),beforeLoad.Length(),false);
            const bool recovered=!recover.Error && nds->DoSavestate(&recover) && !recover.Error;
            if(!keep.empty())nds->SetNDSSave(keep.data(),(u32)keep.size());
            rc_reset();pk_nds_call_reset();
            say(recovered?"INVALID STATE - PREVIOUS GAME RESTORED":"STATE LOAD FAILED - RECOVERY REQUIRED");
            return;
        }
        if (!keep.empty()) nds->SetNDSSave(keep.data(), (u32)keep.size());
        rewindHistory.Clear();
        pendingState=quickState;
        say("STATE LOADED");
        Achievements::Reset();
        SetClock(*nds, false);
    };
    auto loadQuick = [&]() {
        pendingState=quickState;loadFromSlot=-1;
        menu.open = true;
        goPage(PAGE_LOAD_CONFIRM, M_BACK);
    };
#if defined(__ANDROID__) && !defined(SSR_PC_LAUNCHER)
    bool updateSaid = false;
    UpdateCheck::Start();
#endif

    std::vector<uint32_t> shot;
    std::vector<int16_t> audioBuf(48000 * 2);
    // Sound stretching for when the emulation runs slow (audiostretch.h).
    AudioStretch audioStretch;
    std::vector<int16_t> audioOut;
    uint64_t audioTick = 0;
    double audioSlow = 1.0;
    // Sound made while fast forwarding, played at its own speed (FastForwardAudio).
    FastForwardAudio ffAudio;
    bool ffInBattle = false;
    bool audioWasFastForward = false;
    bool running = true;
    bool mouseDown = false;
    int mouseTapHold = 0;      // frames a click lasts at least (see SDL_MOUSEBUTTONDOWN)
    int mouseX = 0, mouseY = 0;
#if !defined(__SWITCH__) && !defined(SSR_PHONE)
    uint32_t lastPointerUse = 0;
    bool pointerUsed = false, pointerHeld = false;
#endif
    // On-screen controls (touch screens): shown while no controller is connected.
    TouchPad touchPad;
    touchPadForMenu = &touchPad;
    const std::string touchLayoutPath = TouchLayout::Profile::Path(opt.config, "ds");
    touchPad.profile.Load(touchLayoutPath);
    bool touchPadUsed = false, touchMenuHeld = false, prevTouchMenu = false;
#ifdef SSR_PHONE
    touchPadUsed = true;
#endif
    // On a touch screen, the Pokedex's cover is pushed across as on the DS: a swipe to the left
    // from the right half of the closed cover opens it (A), and a swipe to the right from the left
    // half of the list closes it (B). (A quarter of the screen across, more across than down.)
    struct
    {
        SDL_FingerID id = 0;
        bool down = false;
        float x0 = 0, y0 = 0;
    } dexSwipe;
    int dexSwipeKey = 0, dexSwipeFrames = 0;
    MenuDrag menuDrag;
    SDL_FingerID menuDragFinger = 0;
    int menuDragPage = -1;

#if defined(__SWITCH__) || defined(__vita__)
    // The Switch/Vita touch screen: SDL sends finger events and no mouse events made from them,
    // so a finger is followed here (the first one down) and taken as the mouse below.
    bool switchFinger = false;
    bool switchFingerDelivered = false;
    SDL_FingerID switchFingerId = 0;
    float switchFingerX = 0, switchFingerY = 0;
    int switchFingerTapHold = 0;
    float switchFingerTapX = 0, switchFingerTapY = 0;
#endif
    // Touch cursor for devices without a touchscreen: moved with the right stick or IJKL,
    // pressed with the left trigger or Space.
    float cursorX = 128, cursorY = 96;
    uint32_t cursorShownUntil = 0;
    PadState prevPad;
    MenuInput heldNav;          // navigation directions held last tick, for edge detection
    bool prevComboMenu = false;
    bool ctrlStart = false, touchStart = false, prevCtrlStart = false; // see cfg.startMenu
    bool swallowMenuButtons = false; // keeps the buttons that closed the menu from reaching the game
    uint32_t kbKeysHeld = 0; // the keyboard's DS buttons held this frame
    const double frameTime = 1.0 / 59.8261;
    const double paceTime = screenPace > 0 ? screenPace : frameTime; // (between pictures: see screenPace)
    uint64_t perfFreq = opt.headless ? 1 : SDL_GetPerformanceFrequency();
    uint64_t nextTick = opt.headless ? 0 : SDL_GetPerformanceCounter();
    uint64_t lastRefresh = 0; // the last vsync'd present's return, a refresh of the screen
    int refreshSamples = 0;

    Sampler::Start();
    double perfAcc[6] = {};
    double perfWorst = 0;
    int perfN = 0;
    auto perfNow = []() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    double perfT = perfNow(), perfFrameStart = perfT;
    // Of "scene" in the timing lines (SSR_EMU_PROF): the screens' sections and focus, choosing
    // the layout, audio and scene updates, the overlay, and the world's
    // picture taken for the view.
    double sceneProf[5] = {};
    double sceneProfT = 0;
    auto sceneMark = [&](int part) {
        if (!perfOn && !SsrProf::On) return;
        const double t = perfNow();
        if (part >= 0) sceneProf[part] += t - sceneProfT;
        sceneProfT = t;
    };
    // --timing: the same, a line per frame.
    double perfFrame[6] = {};
    FILE* timingFile = nullptr;
    if (!opt.timing.empty())
    {
        timingFile = fopen(opt.timing.c_str(), "w");
        if (!timingFile) fprintf(stderr, "cannot write %s\n", opt.timing.c_str());
        else fprintf(timingFile, "frame,total,input,emulate,scene,compose,present,wait,wait_3d,wait_wide,wide_lines,shot\n");
    }
    uint64_t timingWait3D = 0, timingWaitWide = 0;
    bool timingShot = false, timingStarted = false;
    auto perfMark = [&](int phase) {
        if (!perfOn && !timingFile) return;
        double t = perfNow();
        perfAcc[phase] += t - perfT;
        perfFrame[phase] += t - perfT;
        perfT = t;
    };

    // Showing a frame: put together (by the graphics card unless SSR_CPU_COMPOSE), the
    // overlay on top, presented, then the wait that keeps frames 1/60 s apart.
    struct DrawJob
    {
        bool valid = false;
        bool merged = false, overlayUsed = false, wantShot = false, liveUsed = false, shoesBadgeActive = false;
        uint32_t frameNo = 0; // (for the name of a screenshot)
        int outW = 0, outH = 0;
        SDL_Rect rects[2] {};
        const u32* top = nullptr;
        const u32* bot = nullptr;
        ScreenImage screens[6] {}; // (2 to 5: g_dexCover and g_dexPages)
        Scene scene;
        WideImage wide;
        bool battleRender = false; // the widened battle picture is still to be made (BattleRender)
        std::vector<uint8_t> flags[2], edgeFlat[2], objPrioCopy, hpMaskCopy;
        std::vector<uint32_t> edge[2], widePixels;
        std::vector<uint16_t> edgeBlend[2];
#ifdef __vita__
        uint64_t copiedBattleSerial = 0;
        uint64_t inputPollTick = 0;
#endif

        // For drawing while the next frame is emulated: copies of what that changes. The
        // screens themselves stay: the emulation draws into the other framebuffer and swaps
        // them at its very end. The layer flags and edges are redrawn line by line, and the
        // widescreen picture is swapped when the 3D is drawn. (The widescreen picture itself
        // stays as it is for the next frame, GPU3D_Wide.h, but not over several: copied when
        // fast forwarding.)
        void Keep(bool severalFrames)
        {
            for (int i = 0; i < 2; i++)
            {
#ifdef __vita__
                if (i == 1 && rc_skip_sub2d && (scene.items.empty() || scene.items[0].screen != 1)) continue;
#endif
                ScreenImage& sc = screens[i];
                if (sc.flags) { flags[i].assign(sc.flags, sc.flags + 256 * (192 + scene.extraRows[i])); sc.flags = flags[i].data(); }
                if (sc.edge) { edge[i].assign(sc.edge, sc.edge + 2 * 192); sc.edge = edge[i].data(); }
                if (sc.edgeBlend) { edgeBlend[i].assign(sc.edgeBlend, sc.edgeBlend + 2 * 192); sc.edgeBlend = edgeBlend[i].data(); }
                if (sc.edgeFlat) { edgeFlat[i].assign(sc.edgeFlat, sc.edgeFlat + 2 * 192); sc.edgeFlat = edgeFlat[i].data(); }
            }
            if (severalFrames && wide.pixels && wide.w > 0 && wide.h > 0 && wide.pixels == melonDS::Wide.Front)
            {
                widePixels.assign(wide.pixels, wide.pixels + (size_t)wide.w * wide.h);
                wide.pixels = widePixels.data();
#ifdef __vita__
                copiedBattleSerial = 0;
#endif
            }
#ifdef __vita__
            if (wide.vitaGL && wide.vitaGLLayered && !wide.placed && wide.vitaGLObjPrio)
            {
                objPrioCopy.assign(wide.vitaGLObjPrio, wide.vitaGLObjPrio + 256 * 192);
                wide.vitaGLObjPrio = objPrioCopy.data();
            }
#endif
        }
        // For a picture shown a frame later still (`ahead`): by then the emulation has drawn
        // over both framebuffers and the widescreen picture's memory, so copies of all of it.
        // Made once the next frame runs (KeepLater): the frame just run's framebuffer and
        // widescreen picture stay as they are through the next frame, and the copies (4 MB at
        // 720 lines) took 1.5 ms of the time between two frames' emulation.
        std::vector<uint32_t> screenPixels[2], plainPixels[2];
        bool keepLater = false;
        void KeepLater(bool allowSkipSub = false)
        {
            if (!keepLater) return;
            keepLater = false;
            bool needScreen[2] = { true, true };
            int copyRowY0[2] = { 0, 0 };
            int copyRowY1[2] = { 192 + scene.extraRows[0], 192 + scene.extraRows[1] };
#ifdef __vita__
            if (merged && allowSkipSub && !wantShot && !liveUsed)
            {
                needScreen[1] = false;
                for (const Element& el : scene.items)
                    if (el.screen == 1) { needScreen[1] = true; break; }
                // Pass 29: In VitaGL wide overworld (no dialog/banner/backdrop), if every pixel of
                // screens[0].flags is LAYER_3D ((f & 0xC0) == 0x40), GpuCompositor never reads
                // screens[0].pixels -> skip the 196 KB memcpy entirely!
                if (scene.wide && !scene.narrow && wide.vitaGL && !wide.placed && !battleRender && wide.vitaGLScreen < 0 &&
                    scene.bgScreen != 0 && scene.items.size() == 1 && scene.items[0].screen == 0 &&
                    screens[0].flags && scene.extraRows[0] == 0)
                {
                    const uint8_t* fl = screens[0].flags;
                    bool all3D = true;
#if defined(__ARM_NEON)
                    const uint8x16_t maskC0 = vdupq_n_u8(0xC0);
                    const uint8x16_t val40 = vdupq_n_u8(0x40);
                    uint8x16_t bad = vdupq_n_u8(0);
                    for (int k = 0; k < 256 * 192; k += 16)
                    {
                        const uint8x16_t v = vandq_u8(vld1q_u8(fl + k), maskC0);
                        bad = vorrq_u8(bad, veorq_u8(v, val40));
                    }
                    const uint64x2_t b64 = vreinterpretq_u64_u8(bad);
                    all3D = (vgetq_lane_u64(b64, 0) | vgetq_lane_u64(b64, 1)) == 0;
#else
                    for (int k = 0; k < 256 * 192; k++)
                        if ((fl[k] & 0xC0) != 0x40) { all3D = false; break; }
#endif
                    if (all3D)
                    {
                        needScreen[0] = false;
                        if (screenPixels[0].size() < 256 * 192) screenPixels[0].resize(256 * 192, 0);
                        const u32* old0 = screens[0].pixels;
                        screens[0].pixels = screenPixels[0].data();
                        if (top == old0) top = screens[0].pixels;
                        if (bot == old0) bot = screens[0].pixels;
                    }
                }
                // Pass 29: In Battles (wide.placed), item[0] is skipped by Draw() and DrawWide
                // reads center pixels from wide.pixels -> copy ONLY rows actually referenced by
                // remaining scene.items (e.g. rows 144..191 message box = 48 KB vs 196 KB)!
                else if (scene.wide && !scene.narrow && (wide.placed || battleRender) && scene.bgScreen != 0 &&
                         scene.extraRows[0] == 0)
                {
                    int mn0 = 192, mx0 = 0;
                    for (size_t idx = 1; idx < scene.items.size(); idx++)
                    {
                        const Element& el = scene.items[idx];
                        if (el.screen == 0)
                        {
                            if (el.sy < mn0) mn0 = el.sy;
                            if (el.sy + el.sh > mx0) mx0 = el.sy + el.sh;
                        }
                    }
                    if (mn0 >= mx0)
                    {
                        needScreen[0] = false;
                        if (screenPixels[0].size() < 256 * 192) screenPixels[0].resize(256 * 192, 0);
                        const u32* old0 = screens[0].pixels;
                        screens[0].pixels = screenPixels[0].data();
                        if (top == old0) top = screens[0].pixels;
                        if (bot == old0) bot = screens[0].pixels;
                    }
                    else
                    {
                        copyRowY0[0] = std::max(0, mn0);
                        copyRowY1[0] = std::min(192, mx0);
                    }
                }
                if (needScreen[1] && scene.bgScreen != 1 && scene.extraRows[1] == 0)
                {
                    int mn1 = 192, mx1 = 0;
                    for (const Element& el : scene.items)
                    {
                        if (el.screen == 1)
                        {
                            if (el.sy < mn1) mn1 = el.sy;
                            if (el.sy + el.sh > mx1) mx1 = el.sy + el.sh;
                        }
                    }
                    if (mn1 < mx1)
                    {
                        copyRowY0[1] = std::max(0, mn1);
                        copyRowY1[1] = std::min(192, mx1);
                    }
                }
            }
#endif
            for (int i = 0; i < 2; i++)
            {
                if (!needScreen[i]) continue;
                ScreenImage& sc = screens[i];
                if (!sc.pixels) continue;
                const u32* old = sc.pixels;
                const size_t totalPx = (size_t)256 * (192 + scene.extraRows[i]);
                if (screenPixels[i].size() != totalPx) screenPixels[i].resize(totalPx);
                const int ry0 = copyRowY0[i], ry1 = copyRowY1[i];
                if (ry1 > ry0 && old != screenPixels[i].data())
                    memcpy(screenPixels[i].data() + (size_t)ry0 * 256, old + (size_t)ry0 * 256, (size_t)(ry1 - ry0) * 256 * sizeof(uint32_t));
                sc.pixels = screenPixels[i].data();
                if (top == old) top = sc.pixels;
                if (bot == old) bot = sc.pixels;
            }
            if (!merged)
            {
                for (int i = 0; i < 2; i++)
                {
                    // (top and bot, where not one of the screens above: the plain layouts.)
                    const u32*& p = i ? bot : top;
                    if (!p || p == screens[0].pixels || p == screens[1].pixels) continue;
                    plainPixels[i].assign(p, p + 256 * 192);
                    p = plainPixels[i].data();
                }
            }
            if (!battleRender) KeepWide(); // (a widened battle picture: once it is made)
        }
        void KeepWide()
        {
            if (wide.pixels && wide.w > 0 && wide.h > 0 && wide.pixels != widePixels.data())
            {
                const size_t count = (size_t)wide.w * wide.h;
#ifdef __vita__
                const uint64_t serial = wide.placed ? wide.serial : 0;
                if (!serial || serial != copiedBattleSerial || widePixels.size() != count)
#endif
                    widePixels.assign(wide.pixels, wide.pixels + count);
#ifdef __vita__
                copiedBattleSerial = serial;
#endif
                wide.pixels = widePixels.data();
            }
#ifdef __vita__
            if (wide.vitaGL && wide.vitaGLLayered)
            {
                if (wide.vitaGLObjPrio && wide.vitaGLObjPrio != objPrioCopy.data())
                {
                    objPrioCopy.assign(wide.vitaGLObjPrio, wide.vitaGLObjPrio + 256 * 192);
                    wide.vitaGLObjPrio = objPrioCopy.data();
                }
                if (wide.vitaGLShiftedHp && wide.vitaGLShiftedHp != hpMaskCopy.data())
                {
                    hpMaskCopy.assign(wide.vitaGLShiftedHp, wide.vitaGLShiftedHp + 256 * 192);
                    wide.vitaGLShiftedHp = hpMaskCopy.data();
                }
            }
#endif
        }
    };
    DrawJob nowJob, pendingJob;

    // The pipeline: each frame is shown while the next one is emulated on a thread of its
    // own (emuthread.h), so that the time for showing it no longer adds to the emulation's.
    // On the Switch by default ("pipeline" in the settings), elsewhere with SSR_PIPELINE=1.
    // A frame then reaches the screen one frame later. Not with the headless tests or
    // lockstep, nor with screenshots unless SSR_PIPELINE is set.
#if defined(__SWITCH__) || defined(__vita__)
    bool pipelined = cfg.pipeline;
#else
    bool pipelined = getenv("SSR_PIPELINE") != nullptr;
#endif
    if (opt.headless || ref || (!opt.shotDir.empty() && !getenv("SSR_PIPELINE"))) pipelined = false;
    EmuThread emuThread;
#if defined(__SWITCH__) || defined(__vita__)
    // (Live frosted glass for the HUD's cards and the STATUS BAR; the COMPANION WINDOW's large
    // panel dark glass. FULLDEX_GLASS_MAX to try others, 0 for any size.)
    {
        const char* e = getenv("FULLDEX_GLASS_MAX");
#ifdef __vita__
        Glass::Live().maxArea = e ? atoi(e) : 1; // avoid mid-frame GXM RenderReadPixels stalls
#else
        Glass::Live().maxArea = e ? atoi(e) : 60000;
#endif
    }
    // The closing down's watch (see the end of main), its thread made now: at the end, with
    // the program's memory all but used, it was never seen to start (test runs stopped for good
    // at "[exit] achievements", and its message never came).
    std::atomic<double> exitDeadline { 0 };
    std::atomic<bool> exitFinished { false };
    std::thread exitWatch([&] {
        bool said = false;
        while (!exitFinished)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const double d = exitDeadline;
            if (d > 0 && !said) { fprintf(stderr, "[exit] (watched)\n"); fflush(stderr); said = true; }
            if (d <= 0 || perfNow() < d || exitFinished) continue;
            fprintf(stderr, "[exit] closing down did not finish within 5 seconds: ending the program without the rest\n");
            fflush(stderr);
#ifdef __SWITCH__
            SwitchPlatform::Finish();
            SwitchPlatform::ForceExit();
#elif defined(__vita__)
            VitaPlatform::Finish();
            VitaPlatform::ForceExit();
#endif
        }
    });
#endif
    int emuSpeed = 1, emuGot = 0;
#ifdef __vita__
    std::atomic<bool> vitaWaitingFirstVisual{ !opt.headless };
#endif
    // Fast forward's music at its own speed (ff_music.h): a copy of the console that only plays
    // the song, a frame of it for each frame shown. Its sound instead of the game's while there
    // is any (emuMusicGot); else the stretches of FastForwardAudio, as before.
    FfMusic ffMusic;
    std::vector<int16_t> musicBuf(4096 * 2);
    int emuMusicGot = 0, ffMusicWait = 0, ffMusicFind = 0;
    unsigned ffMusicEvent = 0;
    bool ffMusicWanted = false; // (set before each run: fast forward's sound is on)
    double emuMs = 0, perfEmu = 0;
    uint64_t perfDsFrames = 0; // DS frames emulated since the last timing line (several a frame when fast forwarding)

    // The emulation of one frame (several when fast-forwarding). Every frame's sound is kept
    // and played back at normal speed; see the fast-forward sound below.
    // Fast forward runs several frames at once and shows the last: the others' 2D and widescreen
    // world are not drawn (rc_frame_hidden, rc_wide_render_skip), so it goes faster and shows
    // more frames. SSR_FF_FULL=1 draws them all, for comparing.
    static const bool ffFull = getenv("SSR_FF_FULL") != nullptr;
    auto runFrames = [&]() {
        const double t0 = perfNow();
        int filled = 0;
        if (ffMusicWanted && emuSpeed > 1 && gameMusic.musicOn && !gameMusic.streamChannels)
        {
            // (Another song, or the song stopped: the copy ends, and a new one starts a few frames
            // on, once the sound processor has taken the command.)
            if (ffMusicEvent != gameMusic.musicEvent)
            {
                ffMusicEvent = gameMusic.musicEvent;
                if (ffMusic.playing) ffMusicWait = 4;
                ffMusic.End();
                ffMusic.gaveUp = false;
            }
            if (!ffMusic.playing && !ffMusic.gaveUp)
            {
                if (ffMusicWait > 0) ffMusicWait--;
                else if (!ffMusic.Begin(*nds)) ffMusic.gaveUp = true;
            }
        }
        else if (ffMusic.playing || ffMusic.gaveUp || ffMusicWait)
        {
            ffMusic.End();
            ffMusic.gaveUp = false;
            ffMusicWait = 0;
            ffMusicEvent = gameMusic.musicEvent;
        }
        const bool bootSkip =
#ifdef __vita__
            vitaWaitingFirstVisual.load(std::memory_order_acquire);
#else
            false;
#endif
        const int runN = bootSkip ? std::max(emuSpeed, 6) : emuSpeed;
        for (int i = 0; i < runN; i++)
        {
            // (The widescreen world drawn during a frame is shown after the next one.)
            rc_frame_hidden = (bootSkip && i < runN - 1) || (!ffFull && runN > 1 && i < runN - 1);
            rc_wide_render_skip = bootSkip || (!ffFull && runN > 1 && i < runN - 2);
            // (The DS-resolution 3D picture on the graphics chip, drawn at the end of this frame
            // for the next: only the one the shown frame takes, see WideGpuDSLazy.)
            melonDS::WideGpuDSLazy = rc_3d_render_skip = (bootSkip && i < runN - 1) || (!ffFull && runN > 1 && i != runN - 2);
            rc_frame++;
            if (funcWatchOn) funcWatch.NextFrame();
            const bool measureFastForward = runN > 1 && !bootSkip;
            const double f0 = measureFastForward ? perfNow() : 0;
            nds->RunFrame();
            if (funcWatchOn && funcWatch.IsRecompBacked()) funcWatch.SyncFromRecomp(rc_current_frame());
            if (measureFastForward)
            {
                double& part = i == runN - 1 ? ffShownMs : ffHiddenMs;
                const double ms = perfNow() - f0;
                part = part > 0 ? part * 0.9 + 0.1 * ms : ms;
            }
            if (testMusicOffAt && rc_frame == testMusicOffAt) gameMusic.Music = 0;
            gameMusic.Apply(); // (MUSIC / SOUND EFFECTS: a change heard at once)
            pokeActions.Frame();
            Achievements::DoFrame(); // (on this thread: it reads the game's memory)
            exclusives.DoFrame();
            const int avail = nds->SPU.GetOutputSize();
            if (avail > 0)
            {
                if (bootSkip)
                {
                    if ((int)audioBuf.size() < avail * 2) audioBuf.resize((size_t)avail * 2);
                    nds->SPU.ReadOutput(audioBuf.data(), avail);
                }
                else
                {
                    if (filled + avail > (int)audioBuf.size() / 2)
                        audioBuf.resize((size_t)(filled + avail) * 2);
                    filled += nds->SPU.ReadOutput(audioBuf.data() + filled * 2, avail);
                }
            }
        }
        emuGot = filled;
        rc_frame_hidden = rc_wide_render_skip = false;
        melonDS::WideGpuDSLazy = rc_3d_render_skip = false;
        if (ffMusic.playing)
        {
            // (The song's volume as the game has it now: its fades in and out.)
            if (!gameMusic.players && ffMusicFind-- <= 0)
            {
                gameMusic.players = gameMusic.FindPlayers();
                ffMusicFind = 120;
            }
            ffMusic.MirrorVolumes(*nds, gameMusic.players && GameMusic::PlayersAt(gameMusic.players) ? gameMusic.players : nullptr, gameMusic.musicOn);
        }
        emuMusicGot = ffMusic.playing ? ffMusic.Frame(musicBuf.data(), (int)(musicBuf.size() / 2)) : 0;
        emuMs = perfNow() - t0;
    };
    if (pipelined)
    {
        if (!emuThread.Start(runFrames)) pipelined = false;
#ifdef __SWITCH__
        // The emulation has core 0 (emuthread.h); the main thread goes to core 2, beside a
        // widescreen thread (the DS-resolution 3D thread is on core 1).
        if (pipelined) SwitchPlatform::MoveMainThread();
#elif defined(__vita__)
        if (pipelined) VitaPlatform::MoveMainThread();
#endif
        fprintf(stderr, "[pipeline] %s\n", pipelined ? "on: each frame is shown while the next one is emulated" : "could not start");
    }

    uint64_t lastShownAt = 0, shownGaps = 0, shownGapsLong = 0;
    uint64_t lastPresentRet = 0; // when the last SDL_RenderPresent returned (what a frame-time graph sees)
    std::vector<double> presentIntervals; // ms between returns, for the perf line
#ifdef __vita__
    const char* presentScene = nullptr;
    unsigned presentSceneChanges = 0;
    double inputToSwapMs = 0;
    unsigned timedInputs = 0;
    int fieldReserveFrames = 0;
#endif
    // Showing a frame in two steps: drawn (renderFrame), then handed to the screen
    // (presentFrame), which with `ahead` happens at the frame's own time, a while after.
    auto renderFrame = [&](DrawJob& j) {
        if(DsDisplayState::Mode(secondDisplay.State())==4)
        {
            const int sw = 960, sh = 720;
            if (secondCanvas.w != sw || secondCanvas.h != sh) { secondCanvas.Resize(sw, sh); secondDrawnTab = -1; }
            if (companionSnapshot.ready && liveViewVersion != companionVersion) { fillCompanionView(liveView); liveViewVersion = companionVersion; }
            const bool inBattle = !liveView.battle.empty();
            CompanionTabs::Battle(inBattle, liveWasInBattle, liveTab, liveTabBeforeBattle);
            if (++secondSince >= 30 || secondDrawnVersion != liveViewVersion || secondDrawnTab != liveTab)
            {
                // (The game's top screen, stretched to the canvas and blurred, under the glass.)
                const uint32_t* game = j.top;
                if (game)
                {
                    std::vector<uint32_t> big((size_t)sw * sh);
                    for (int y = 0; y < sh; y++)
                        for (int x = 0; x < sw; x++) big[(size_t)y * sw + x] = game[(y * 192 / sh) * 256 + x * 256 / sw] | 0xFF000000u;
                    Glass::MakeBackdrop(secondCanvas.backdrop, big.data(), sw, sh);
                }
                Glass::Backdrop(secondCanvas);
                CompanionWindow(secondCanvas, liveView, liveTab, secondTabRects, nullptr, true);
                secondDisplay.Submit(secondCanvas.px.data(), sw, sh);
                secondSince = 0; secondDrawnVersion = liveViewVersion; secondDrawnTab = liveTab;
            }
        }
        else secondDisplay.Submit(DsDisplayState::Swapped(secondDisplay.State()) ? j.top : j.bot);
        // (The widened battle picture, from what was grabbed after the frame: made here, beside
        // the next frame's emulation.)
        if (j.battleRender)
        {
            BattleRender(battleWide, j.wide, 0);
            j.battleRender = false;
        }
        if (j.merged)
        {
            // The graphics card puts the pieces together (gpucompose.h). SSR_CPU_COMPOSE=1
            // uses the compositor of the headless tests instead, for comparing the two.
            if (!cpuCompose)
            {
                if (!gpuCompose) gpuCompose = new GpuCompositor(renderer);
                gpuCompose->Draw(j.scene, j.screens, j.outW, j.outH, cfg.smooth, &j.wide);
                // (ASPECT RATIO: black beside the view.)
                int ax0, ax1;
                MergedViewColumns(j.outW, j.outH, ax0, ax1);
                if (ax0 > 0 || ax1 < j.outW)
                {
                    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
                    const SDL_Rect bars[2] = { { 0, 0, ax0, j.outH }, { ax1, 0, j.outW - ax1, j.outH } };
                    SDL_RenderFillRects(renderer, bars, 2);
                }
                perfMark(3);
            }
            else
            {
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
                SDL_RenderClear(renderer);
                int cw = j.outW, ch = j.outH;
                if (cfg.smooth && j.outH > 768)
                {
                    cw = j.outW * 768 / j.outH;
                    ch = 768;
                }
                MergedCompose(j.scene, j.screens, cw, ch, mergedImage, cfg.smooth, &j.wide);
                MergedBlackBars(mergedImage, cw, ch);
                perfMark(3);
                if (!mergedTex || mergedTexW != cw || mergedTexH != ch)
                {
                    if (mergedTex) SDL_DestroyTexture(mergedTex);
                    mergedTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, cw, ch);
                    mergedTexW = cw;
                    mergedTexH = ch;
                }
                SDL_SetTextureScaleMode(mergedTex, cfg.smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
                SDL_UpdateTexture(mergedTex, nullptr, mergedImage.data(), cw * 4);
                SDL_RenderCopy(renderer, mergedTex, nullptr, nullptr);
            }
        }
        else
        {
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
            SDL_RenderClear(renderer);
            SDL_UpdateTexture(tex[0], nullptr, j.top, 256 * 4);
            SDL_UpdateTexture(tex[1], nullptr, j.bot, 256 * 4);
            int first = LayoutDrawFirst(layout);
            for (int n = 0; n < 2; n++)
            {
                int i = n == 0 ? first : 1 - first;
                if (j.rects[i].w > 0) SDL_RenderCopy(renderer, tex[i], nullptr, &j.rects[i]);
            }
        }
        screenEffect.Draw(renderer,j.outW,j.outH,cfg.screenFilter);
        // (The COMPANION WINDOW is drawn with the other overlays, in the canvas: CompanionWindow.)
        // Frosted glass: the game as it is when the menu opens, read once (it is paused) and blurred.
        // (Again if the window changed size while the menu was open: BORDERLESS FULLSCREEN.)
        // The live companion's frosted glass (Glass::FrostLive): the parts of the game under its glass,
        // read back and blurred every third frame (a blur hides the lag), only those parts.
        {
            Glass::LiveGlass& g = Glass::Live();
            std::lock_guard<std::mutex> hold(g.lock);
#ifdef __vita__
            // PS Vita: SDL_RenderReadPixels stalls the SGX543MP4+ GPU pipeline (15-25 ms)
            // and forces full overlay redraws every 3rd frame. Keep dark translucent glass
            // during live gameplay so HUD/companion cards incur zero GPU readback cost.
            if (!g.px.empty() || !g.wanted.empty())
            {
                g.px.clear();
                g.w = g.h = 0;
                g.wanted.clear();
            }
#else
            static unsigned liveFrame = 0;
            // (How often, in frames: each read makes the graphics chip finish first, 4 to 6 ms on
            // the Switch, and the layer is drawn again over it. FULLDEX_GLASS_EVERY to try others.)
            static const unsigned every = [] {
                const char* e = getenv("FULLDEX_GLASS_EVERY");
#ifdef __SWITCH__
                const unsigned dflt = 6;
#else
                const unsigned dflt = 3;
#endif
                return e && atoi(e) > 0 ? (unsigned)atoi(e) : dflt;
            }();
            if (!menu.open && !g.wanted.empty() && j.outW > 0 && j.outH > 0 && (liveFrame++ % every == 0 || !g.Ready(canvas)))
            {
                const bool firstRead = g.w != j.outW || g.h != j.outH; // (every piece read the first time)
                if (firstRead) { g.px.assign((size_t)j.outW * j.outH, 0xFF000000u); g.w = j.outW; g.h = j.outH; }
                // (The pieces near one another read as one: the HUD's cards together.)
                std::vector<Glass::LiveGlass::Rect> groups;
                for (auto r : g.wanted)
                {
                    bool merged = false;
                    for (auto& m : groups)
                        if (r.x < m.x + m.w + 48 && m.x < r.x + r.w + 48 && r.y < m.y + m.h + 48 && m.y < r.y + r.h + 48)
                        {
                            const int x0 = std::min(m.x, r.x), y0 = std::min(m.y, r.y), x1 = std::max(m.x + m.w, r.x + r.w), y1 = std::max(m.y + m.h, r.y + r.h);
                            m = { x0, y0, x1 - x0, y1 - y0 }; merged = true; break;
                        }
                    if (!merged) groups.push_back(r);
                }
                std::vector<uint32_t> shot, blurred;
                bool readOk = true;
                // (FULLDEX_PERF_LOG: how long reading the game back and blurring it take, every 100 reads.)
                static const bool perfLog = getenv("FULLDEX_PERF_LOG") != nullptr;
                static double readMs = 0, blurMs = 0, pixels = 0; static int reads = 0;
                // (One piece read each time, in turn: each read makes the graphics card finish its
                // work first, so two in one frame cost twice that wait.)
                static size_t nextGroup = 0;
                if (groups.size() > 1 && !firstRead) { const auto one = groups[nextGroup++ % groups.size()]; groups.assign(1, one); }
                for (auto r : groups)
                {
                    const int x0 = std::max(0, r.x), y0 = std::max(0, r.y), x1 = std::min(j.outW, r.x + r.w), y1 = std::min(j.outH, r.y + r.h);
                    if (x1 - x0 < 8 || y1 - y0 < 8) continue;
                    const SDL_Rect rect = { x0, y0, x1 - x0, y1 - y0 };
                    shot.resize((size_t)rect.w * rect.h);
                    const double t0 = perfLog ? perfNow() : 0;
                    if (SDL_RenderReadPixels(renderer, &rect, SDL_PIXELFORMAT_ARGB8888, shot.data(), rect.w * 4) != 0) { readOk = false; break; }
                    const double t1 = perfLog ? perfNow() : 0;
                    Glass::MakeBackdrop(blurred, shot.data(), rect.w, rect.h);
                    g.lastRead = firstRead ? Glass::LiveGlass::Rect { 0, 0, j.outW, j.outH } : Glass::LiveGlass::Rect { rect.x, rect.y, rect.w, rect.h };
                    if (perfLog) { readMs += t1 - t0; blurMs += perfNow() - t1; pixels += (double)rect.w * rect.h; }
                    for (int y = 0; y < rect.h; y++) std::copy(&blurred[(size_t)y * rect.w], &blurred[(size_t)y * rect.w] + rect.w, &g.px[(size_t)(rect.y + y) * g.w + rect.x]);
                }
                if (perfLog && ++reads == 100)
                {
                    fprintf(stderr, "[glass] per read: %lu pieces, %.0f pixels, read back %.2f ms, blurred %.2f ms\n", (unsigned long)groups.size(), pixels / 100, readMs / 100, blurMs / 100);
                    readMs = blurMs = pixels = 0; reads = 0;
                }
                if (!readOk) { g.px.clear(); g.w = g.h = 0; g.wanted.clear(); } // (a renderer that cannot be read: dark glass)
                g.generation++; // (what is drawn on the glass is drawn again over the new picture)
            }
#endif
        }
        const bool backdropStale = canvas.backdrop.size() > 1 && canvas.backdrop.size() != (size_t)j.outW * j.outH;
        // (The frame the game is read on, the menu's picture was drawn before there was any frost
        // to draw it on: that one frame shows the game alone, not a plain menu that then changes.)
        bool backdropJustRead = false;
        if (menu.open && (canvas.backdrop.empty() || backdropStale) && j.outW > 0 && j.outH > 0)
        {
#ifdef __vita__
            // PS Vita: SDL_RenderReadPixels stalls SGX543MP4+ and blurs 960x544 in software
            // (~450-585 ms freeze on menu open + 4.2 MB RAM). Use translucent dark glass
            // directly over the paused game frame for instant, zero-stall menu entry.
            canvas.backdrop.assign(1, 0);
#else
            backdropJustRead = true;
            std::vector<uint32_t> shot((size_t)j.outW * j.outH);
            if (SDL_RenderReadPixels(renderer, nullptr, SDL_PIXELFORMAT_ARGB8888, shot.data(), j.outW * 4) == 0)
            {
                Glass::MakeBackdrop(canvas.backdrop, shot.data(), j.outW, j.outH);
                canvas.sharp = std::move(shot); // (unblurred: the settings pages' preview pictures)
            }
            else
                canvas.backdrop.assign(1, 0); // (not readable: the menu keeps the plain darkened game)
#endif
        }
        else if (!menu.open && !canvas.backdrop.empty())
        {
            canvas.backdrop.clear();
            canvas.sharp.clear();
        }
#ifndef __vita__
        // The live companion's frost (frostCanvas), then what is on it (liveCanvas), each from its
        // texture, filled again where it was drawn again.
        if (j.liveUsed && !backdropJustRead && frostCanvas.w == j.outW && frostCanvas.h == j.outH && frostCanvas.Dirty())
        {
            if (!frostTex || frostTexW != j.outW || frostTexH != j.outH)
            {
                if (frostTex) SDL_DestroyTexture(frostTex);
                frostTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, j.outW, j.outH);
                if (frostTex) SDL_SetTextureBlendMode(frostTex, SDL_BLENDMODE_BLEND);
                frostTexW = j.outW;
                frostTexH = j.outH;
                frostAllStale = true;
            }
            const SDL_Rect dr = { frostCanvas.x0d, frostCanvas.y0d, frostCanvas.x1d - frostCanvas.x0d, frostCanvas.y1d - frostCanvas.y0d };
            if (frostTex && frostAllStale)
                SDL_UpdateTexture(frostTex, &dr, frostCanvas.px.data() + (size_t)dr.y * j.outW + dr.x, j.outW * 4);
            else if (frostTex)
                for (SDL_Rect r : frostStale)
                {
                    SDL_Rect c;
                    if (!SDL_IntersectRect(&r, &dr, &c)) continue;
                    SDL_UpdateTexture(frostTex, &c, frostCanvas.px.data() + (size_t)c.y * j.outW + c.x, j.outW * 4);
                }
            frostAllStale = false;
            frostStale.clear();
            if (frostTex) SDL_RenderCopy(renderer, frostTex, &dr, &dr);
        }
#endif
        if (j.liveUsed && !backdropJustRead && liveCanvas.w == j.outW && liveCanvas.h == j.outH && liveCanvas.Dirty())
        {
            if (!liveTex || liveTexW != j.outW || liveTexH != j.outH)
            {
                if (liveTex) SDL_DestroyTexture(liveTex);
                liveTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, j.outW, j.outH);
                if (liveTex) SDL_SetTextureBlendMode(liveTex, SDL_BLENDMODE_BLEND);
                liveTexW = j.outW;
                liveTexH = j.outH;
                liveTexStale = true;
            }
            const SDL_Rect dr = { liveCanvas.x0d, liveCanvas.y0d, liveCanvas.x1d - liveCanvas.x0d, liveCanvas.y1d - liveCanvas.y0d };
#ifdef __vita__
            if (liveTex && liveTexStale)
            {
                for (const LivePart& part : liveParts)
                {
                    if (part.x1 <= part.x0 || part.y1 <= part.y0) continue;
                    const SDL_Rect pr = { part.x0, part.y0, part.x1 - part.x0, part.y1 - part.y0 };
                    SDL_UpdateTexture(liveTex, &pr, liveCanvas.px.data() + (size_t)pr.y * j.outW + pr.x, j.outW * 4);
                }
            }
            else if (liveTex)
                for (SDL_Rect r : liveStale)
                {
                    SDL_Rect c;
                    if (!SDL_IntersectRect(&r, &dr, &c)) continue;
                    SDL_UpdateTexture(liveTex, &c, liveCanvas.px.data() + (size_t)c.y * j.outW + c.x, j.outW * 4);
                }
            liveTexStale = false;
            liveStale.clear();
            if (liveTex)
            {
                // Draw only each tight non-empty HUD/companion card rect instead of the full
                // combined bounding box, cutting SGX543MP4+ alpha-blend overdraw by ~70-85%.
                for (const LivePart& part : liveParts)
                {
                    if (part.x1 <= part.x0 || part.y1 <= part.y0) continue;
                    const SDL_Rect pr = { part.x0, part.y0, part.x1 - part.x0, part.y1 - part.y0 };
                    SDL_RenderCopy(renderer, liveTex, &pr, &pr);
                }
            }
#else
            if (liveTex && liveTexStale)
                SDL_UpdateTexture(liveTex, &dr, liveCanvas.px.data() + (size_t)dr.y * j.outW + dr.x, j.outW * 4);
            else if (liveTex)
                for (SDL_Rect r : liveStale)
                {
                    SDL_Rect c;
                    if (!SDL_IntersectRect(&r, &dr, &c)) continue;
                    SDL_UpdateTexture(liveTex, &c, liveCanvas.px.data() + (size_t)c.y * j.outW + c.x, j.outW * 4);
                }
            liveTexStale = false;
            liveStale.clear();
            if (liveTex) SDL_RenderCopy(renderer, liveTex, &dr, &dr);
#endif
        }
        if (j.overlayUsed && !backdropJustRead)
        {
            if (!overlayTex || overlayTexW != j.outW || overlayTexH != j.outH)
            {
                if (overlayTex) SDL_DestroyTexture(overlayTex);
                overlayTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, j.outW, j.outH);
                canvasStale = true;
                overlayTexFresh = true;
                SDL_SetTextureBlendMode(overlayTex, SDL_BLENDMODE_BLEND);
                overlayTexW = j.outW;
                overlayTexH = j.outH;
            }
            if (canvas.Dirty())
            {
                const SDL_Rect dr = { canvas.x0d, canvas.y0d, canvas.x1d - canvas.x0d, canvas.y1d - canvas.y0d };
                if (canvasStale)
                {
                    const bool hasSub = !overlayTexFresh && canvas.ux1 > canvas.ux0 && canvas.uy1 > canvas.uy0;
                    const SDL_Rect ur = hasSub ? SDL_Rect { canvas.ux0, canvas.uy0, canvas.ux1 - canvas.ux0, canvas.uy1 - canvas.uy0 } : dr;
                    SDL_UpdateTexture(overlayTex, &ur, canvas.px.data() + (size_t)ur.y * j.outW + ur.x, j.outW * 4);
                    overlayTexFresh = false;
                }
                canvasStale = false;
                SDL_RenderCopy(renderer, overlayTex, &dr, &dr);
            }
        }
        if (j.shoesBadgeActive && shoesTex && !backdropJustRead)
            SDL_RenderCopy(renderer, shoesTex, nullptr, &shoesDst);
        if (fpsBadgeActive && fpsTex && !backdropJustRead)
            SDL_RenderCopy(renderer, fpsTex, nullptr, &fpsDst);
        // In a window, screenshots are read back from the renderer: exactly what is shown.
        if(cfg.statePreviews && menu.open && menuPage==PAGE_SLOT && StateSlots::PreviewCurrent(StateSlots::Path(quickState,stateSlot)))
            statePreview.Draw(renderer,StateSlots::Path(quickState,stateSlot)+".bmp",j.outW,j.outH,menu.drawnX,menu.drawnY);
        if (j.wantShot)
        {
            std::vector<uint32_t> back((size_t)j.outW * j.outH);
            if (SDL_RenderReadPixels(renderer, nullptr, SDL_PIXELFORMAT_ARGB8888, back.data(), j.outW * 4) == 0)
            {
                char name[64];
                snprintf(name, sizeof(name), "/window_%06u.png", j.frameNo);
                WritePNG(opt.shotDir + name, back.data(), j.outW, j.outH);
            }
        }
        if (touchPadUsed && touchPad.visible && !menu.open)
        {
            // Native menu rows must remain visible and receive taps above the game controls.
            // Lit by what the fingers hold (by label, as drawn).
            bool held[PAD_COUNT] = {};
            bool menuHeld = false;
            touchPad.Apply(held, menuHeld);
            touchPad.Draw(renderer, held, menuHeld);
        }
    };
    auto presentFrame = [&](DrawJob& j, bool pace) {
        // The screen is the clock (syncToDisplay). The work of this frame has already been
        // done; wait here, just before the next refresh, and hand the picture over then.
        // Waiting after Present on the DS's 59.8 a second instead is what walked past a
        // 59.94 Hz screen. Present itself then blocks only for the last couple of milliseconds
        // and returns on the refresh, which is when the next frame's work starts.
        if (pace && syncToDisplay)
        {
            const uint64_t now = SDL_GetPerformanceCounter();
            if (now < nextTick)
            {
                const double left = (double)(nextTick - now) / perfFreq;
                if (left > 0.0008) SleepPrecise(left - 0.0006);
                while (SDL_GetPerformanceCounter() < nextTick) {}
            }
        }
        // At their own times (no vsync): the wait that keeps frames 1/60 s apart comes before
        // handing the picture over, so the pictures leave at even times. (After it, they left
        // when the next frame's drawing was done, and that takes a different time from one
        // frame to the next, the in-between frames' scenes costing more than the others: the
        // frame-time graph of a 144 Hz screen alternated 16.1 and 17.2 ms.)
        if (pace && !syncToDisplay)
        {
            uint64_t now = SDL_GetPerformanceCounter();
            if (now < nextTick)
            {
                // Sleep for most of the wait and spin for the last part of a millisecond.
                // (With the pipeline only the sleep, leaving the core to the widescreen thread.)
                const double left = (double)(nextTick - now) / perfFreq;
                if (pipelined) SleepPrecise(left);
                else
                {
                    if (left > 0.0008) SleepPrecise(left - 0.0006);
                    while (SDL_GetPerformanceCounter() < nextTick) {}
                }
            }
            else
            {
                // Never faster than the DS (59.8 frames a second). A frame that ran late may take
                // up to a quarter of a frame back from the next one, so that frames a little late
                // and a little early in turn still average out to full speed, but a longer stall
                // is not won back.
                const uint64_t carry = (uint64_t)(paceTime * perfFreq / 4);
                if (now - nextTick > carry) nextTick = now - carry;
            }
            nextTick += (uint64_t)(paceTime * ffRefreshes * perfFreq);
            perfMark(5);
        }
        // How evenly the frames are handed to the screen, for the timing lines: gaps between
        // them of more than 17.5 ms (a frame takes 16.7). (Taken before presenting: how long
        // that takes depends on the screen's own refresh.)
        {
            const uint64_t t = SDL_GetPerformanceCounter();
            if (lastShownAt && !j.wantShot)
            {
                shownGaps++;
                if ((double)(t - lastShownAt) / perfFreq > 0.0175) shownGapsLong++;
            }
            lastShownAt = t;
        }
        SDL_RenderPresent(renderer);
        if (perfOn)
        {
#ifdef __vita__
            if (presentScene && std::strcmp(presentScene, j.scene.name) != 0) presentSceneChanges++;
            presentScene = j.scene.name;
#endif
            const uint64_t r = SDL_GetPerformanceCounter();
#ifdef __vita__
            if (j.inputPollTick && !j.wantShot)
            {
                inputToSwapMs += double(r - j.inputPollTick) * 1000.0 / perfFreq;
                ++timedInputs;
            }
#endif
            if (lastPresentRet && !j.wantShot) presentIntervals.push_back((double)(r - lastPresentRet) * 1000.0 / perfFreq);
            lastPresentRet = r;
        }
        perfMark(4);
        // Frames shown in the last whole second, for the FPS counter.
        presented++;
        const uint32_t ms = SDL_GetTicks();
        if (ms - fpsSince >= 1000)
        {
            shownFps = (int)(presented * 1000 / (ms - fpsSince));
            presented = 0;
            fpsSince = ms;
        }

        // (Frames shown a frame later keep their own times: see `ahead`.)
        if (!pace)
        {
            perfMark(5);
            return;
        }
        if (syncToDisplay)
        {
            const uint64_t returned = SDL_GetPerformanceCounter();
            // Present waited for the refresh when this is more than a moment. A present that
            // returns at once must not be treated as a refresh, or the next picture is asked
            // for 2 ms early every frame and the game runs away faster than the screen.
            const double blocked = lastShownAt ? (double)(returned - lastShownAt) / perfFreq : 0;
            if (lastRefresh && blocked > 0.0005)
            {
                const double observed = (double)(returned - lastRefresh) / perfFreq;
                const double expected = refreshPeriod * refreshesPerFrame;
                // A missed refresh comes back as about two periods: leave the measure as it is
                // and take the next deadline from the refresh we actually met.
                if (expected > 0 && observed > expected - 0.0015 && observed < expected + 0.0015)
                {
                    refreshPeriod += (observed / refreshesPerFrame - refreshPeriod) * 0.05;
                    if (++refreshSamples == 90)
                        fprintf(stderr, "[display] following the screen at %.3f Hz, %d refresh%s a picture\n",
                            1.0 / refreshPeriod, refreshesPerFrame, refreshesPerFrame == 1 ? "" : "es");
                }
            }
            lastRefresh = returned;
            // 2 ms early when Present itself waits out that last bit, so a late wake still
            // meets this refresh. When Present does not wait, the whole refresh is left.
            double untilNext = refreshPeriod * refreshesPerFrame * ffRefreshes;
            if (blocked > 0.0005) untilNext -= 0.002;
            if (untilNext < 0.002) untilNext = 0.002;
            nextTick = returned + (uint64_t)(untilNext * (double)perfFreq);
            perfMark(5);
            return;
        }
        perfMark(5);
    };
#ifdef __vita__
    auto handleVitaFirstVisual = [&](const DrawJob& j) -> bool {
        if (!vitaWaitingFirstVisual.load(std::memory_order_acquire)) return false;
        auto isBlankPx = [](const u32* px) {
            if (!px) return true;
            const uint32_t c0 = px[0] & 0xFFFFFFu;
            for (int i = 0; i < 256 * 192; i += 257)
                if ((px[i] & 0xFFFFFFu) != c0) return false;
            return true;
        };
        if (rc_frame < 500 && isBlankPx(j.top) && isBlankPx(j.bot))
        {
            const int bootDenom = nds->HLE7Enabled ? 95 : 345;
            vitaSplash.Draw("STARTING ADVENTURE...", std::min(99, 58 + (int)(rc_frame * 41 / bootDenom)));
            return true;
        }
        vitaWaitingFirstVisual.store(false, std::memory_order_release);
        vitaSplash.ReleaseSplashTexture();
        audioStretch.Reset();
        if (audio) clearAudio();
        nextTick = SDL_GetPerformanceCounter();
        return false;
    };
#endif
    auto drawFrame = [&](DrawJob& j, bool pace = true) {
#ifdef __vita__
        if (handleVitaFirstVisual(j)) return;
#endif
        renderFrame(j);
        presentFrame(j, pace);
    };

    // One frame further ahead (`ahead`, with the pipeline; SSR_AHEAD=0 to compare): the emulation
    // may finish up to two frames before they are shown, and they are shown at even times of
    // their own (nextTick) instead of as each frame's emulation ends. A frame that takes
    // longer than 16.7 ms then no longer makes its picture late, as long as the frames around
    // it make up for it. Each frame reaches the screen a frame later. Not with the OpenGL 3D
    // of a PC (GPU3D_GLThread.h), which works on this thread between the emulation's steps.
    // Always on on the Switch (cfg.frameAhead, see where the settings are read); a test run's
    // "set frame_ahead=0" or SSR_AHEAD=0 turns it off for comparing.
    bool aheadAllowed = pipelined && !(getenv("SSR_AHEAD") && getenv("SSR_AHEAD")[0] == '0');
#ifdef SSR_GPU3D
    if (melonDS::GLThreadRenderer::Current) aheadAllowed = false;
#endif
    bool ahead = aheadAllowed && cfg.frameAhead;
    if (ahead) fprintf(stderr, "[pipeline] frames shown one frame later, at even times\n");
    DrawJob aheadJobs[3];
    int aheadHead = 0, aheadCount = 0;
    bool aheadRendered = false; // the oldest waiting picture is drawn, to be handed over at its time
    uint64_t aheadShown = 0, aheadLate = 0; // for the timing lines
    // Shows the oldest waiting picture if its time has come (or `now` regardless).
    auto presentDue = [&](bool now) -> bool {
        if (!aheadCount) return false;
        uint64_t t = SDL_GetPerformanceCounter();
        if (!now && t < nextTick) return false;
        const uint64_t ft = (uint64_t)(paceTime * perfFreq);
        DrawJob& j = aheadJobs[aheadHead];
#ifdef __vita__
        if (handleVitaFirstVisual(j))
        {
            aheadRendered = false;
            j.valid = false;
            aheadHead = (aheadHead + 1) % 3;
            aheadCount--;
            nextTick = SDL_GetPerformanceCounter();
            return true;
        }
#endif
        if (t > nextTick + perfFreq / 500) aheadLate++; // (over 2 ms after its time)
        aheadShown++;
        if (!aheadRendered)
        {
            j.KeepLater(); // (not yet made when no frame has run since, as while paused)
            if (j.battleRender)
            {
                BattleRender(battleWide, j.wide, 0);
                j.battleRender = false;
                j.KeepWide();
            }
            renderFrame(j);
        }
        presentFrame(j, false);
        aheadRendered = false;
        j.valid = false;
        aheadHead = (aheadHead + 1) % 3;
        aheadCount--;
        nextTick += ft;
        // (As drawFrame's own pacing: a little lateness is won back, a stall is not.)
        t = SDL_GetPerformanceCounter();
        if (t > nextTick && t - nextTick > ft / 4) nextTick = t - ft / 4;
        return true;
    };
#ifndef __vita__
    // Draws the oldest waiting picture ahead of its time, so that only handing it over is left
    // for then (drawing it took 4-8 ms, and frames reached the screen that much unevenly).
    auto renderAhead = [&]() {
        if (!aheadCount || aheadRendered) return;
        DrawJob& j = aheadJobs[aheadHead];
        if (j.keepLater || j.battleRender) return; // (still to be finished once the next frame runs)
        renderFrame(j);
        aheadRendered = true;
    };
    auto secondsToTick = [&]() {
        const uint64_t t = SDL_GetPerformanceCounter();
        return t < nextTick ? (double)(nextTick - t) / perfFreq : 0.0;
    };
#endif

    while (running && !Host::StopRequested)
    {
        if (timingFile)
        {
            // (Written before the summary below takes the waits' counters back to 0.)
            const double t = perfNow();
            SsrThreadStats& ts = SsrStats();
            const uint64_t w3 = ts.Wait3DNs.load(), ww = ts.WaitWideNs.load();
            if (timingStarted)
                fprintf(timingFile, "%u,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%d,%d\n", frame, t - perfFrameStart,
                    perfFrame[0], pipelined ? emuMs : perfFrame[1], perfFrame[2], perfFrame[3], perfFrame[4], perfFrame[5],
                    (w3 - timingWait3D) / 1e6, (ww - timingWaitWide) / 1e6, WideLinesNow, timingShot ? 1 : 0);
            timingWait3D = w3;
            timingWaitWide = ww;
            for (double& a : perfFrame) a = 0;
            timingShot = false;
            timingStarted = true;
            if (!perfOn) perfFrameStart = perfT = t;
        }
        if (perfOn)
        {
            double t = perfNow();
            if (t - perfFrameStart > perfWorst) perfWorst = t - perfFrameStart;
#ifdef __vita__
            if (t - perfFrameStart > 1500.0)
            {
                fprintf(stderr, "[vita-diag] slow frame %u: %.1f ms (emu %.1f ms, Oak=%d)\n",
                    frame, t - perfFrameStart, emuMs, appActive("OakSpeech") ? 1 : 0);
                fflush(stderr);
            }
#endif
            perfFrameStart = perfT = t;
#ifdef __vita__
            constexpr int kPerfEvery = 120;
#else
            constexpr int kPerfEvery = 300;
#endif
            if (++perfN == kPerfEvery)
            {
                // Of the emulation's time, how much went on waiting for the DS-resolution 3D
                // thread and for the widescreen drawing; on the Switch also where those
                // threads ran (frames started on cores 1 and 2), the clocks and temperatures.
                SsrThreadStats& ts = SsrStats();
                const double w3d = ts.Wait3DNs.exchange(0) / 1e6 / perfN, wwide = ts.WaitWideNs.exchange(0) / 1e6 / perfN;
                char extra[320];
                snprintf(extra, sizeof(extra), "; waited for 3D %.2f wide %.2f ms (wide lines %d)", w3d, wwide, WideLinesNow);
                std::string tail = extra;
                if (gpuCompose && gpuCompose->WideUploads)
                {
                    snprintf(extra, sizeof(extra), "; of compose, the world picture's upload %.2f ms",
                        gpuCompose->WideUploadMs / perfN);
                    tail += extra;
                    gpuCompose->WideUploadMs = 0;
                    gpuCompose->WideUploads = 0;
#ifdef __vita__
                    if (gpuCompose->BattleUploadBytes)
                    {
                        snprintf(extra, sizeof(extra), "; battle texture %.1f KiB/frame",
                            double(gpuCompose->BattleUploadBytes) / (1024.0 * perfN));
                        tail += extra;
                        gpuCompose->BattleUploadBytes = 0;
                    }
#endif
                }
                if (gpuCompose && (perfOn || SsrProf::On))
                {
                    snprintf(extra, sizeof(extra), "; of compose, signatures %.2f, the piece under the world %.2f, other pieces %.2f ms (%.1f a frame)",
                        gpuCompose->SignatureMs / perfN, gpuCompose->UnderWorldMs / perfN, gpuCompose->UploadMs / perfN,
                        (double)gpuCompose->Uploads / perfN);
                    tail += extra;
                    gpuCompose->SignatureMs = gpuCompose->UnderWorldMs = gpuCompose->UploadMs = 0;
                    gpuCompose->Uploads = 0;
                }
                if (perfOn || SsrProf::On)
                {
                    snprintf(extra, sizeof(extra), "; of scene: screens and focus %.2f, layout %.2f, audio and updates %.2f, overlay %.2f, world picture %.2f ms",
                        sceneProf[0] / perfN, sceneProf[1] / perfN, sceneProf[2] / perfN, sceneProf[3] / perfN, sceneProf[4] / perfN);
                    tail += extra;
                    for (double& a : sceneProf) a = 0;
                }
                if (SsrProf::On)
                {
                    static const char* const names[SsrProf::Count] = { "geometry", "2D top", "sound", "DMA", "wide lists",
                        "in-between lists", "3D start", "2D bottom", "3D lines wait", "lists wait", "wide 3D start", "GPU send wait" };
                    tail += "; of emulate:";
                    for (int i = 0; i < SsrProf::Count; i++)
                    {
                        snprintf(extra, sizeof(extra), " %s %.2f", names[i], SsrProf::Ns[i] / 1e6 / perfN);
                        tail += extra;
                        SsrProf::Ns[i] = 0;
                    }
                }
#ifdef __SWITCH__
                // (wide: on cores 0/1/2; core 0 only with wide_core0, see melonDS/src/SsrThreads.h)
                snprintf(extra, sizeof(extra), "; 3D thread on cores 1/2 %u/%u, wide %u/%u/%u", ts.RenderCore[1].exchange(0),
                    ts.RenderCore[2].exchange(0), ts.WideCore[0].exchange(0), ts.WideCore[1].exchange(0), ts.WideCore[2].exchange(0));
                tail += extra;
                const std::string status = SwitchPlatform::Status();
                if (!status.empty()) tail += "; " + status;
#elif defined(__vita__)
                const std::string status = VitaPlatform::Status();
                if (!status.empty()) tail += "; " + status;
                {
                    auto& es = melonDS::g_ssrEmuSplit;
                    if (es.samples > 0)
                    {
                        snprintf(extra, sizeof(extra), "; split(est. ms, %u frames): arm9=%.2f dma9=%.2f gpu3d=%.2f(ws=%u,bld=%04x/%u) sys=%.2f(lcd=%.2f[hbl=%.2f,vb=%.2f,v215=%.2f,o=%.2f],spu=%.2f,oth=%.2f) spuEnd=%.2f",
                            (unsigned)es.samples, es.arm9Ns / 1e6 / es.samples, es.dma9Ns / 1e6 / es.samples,
                            es.gpu3dNs / 1e6 / es.samples,
                            (unsigned)nds->GPU.GPU3D.WideSkipDSGeom,
                            (unsigned)nds->GPU.GPU2D_A.BlendCnt, (unsigned)nds->GPU.GPU2D_A.EVB,
                            es.sysNs / 1e6 / es.samples,
                            es.sysLcdNs / 1e6 / es.samples,
                            es.lcdHblNs / 1e6 / es.samples, es.lcdVbNs / 1e6 / es.samples,
                            es.lcdV215Ns / 1e6 / es.samples, es.lcdOtherNs / 1e6 / es.samples,
                            es.sysSpuNs / 1e6 / es.samples,
                            es.sysOtherNs / 1e6 / es.samples, es.spuEndNs / 1e6 / es.samples);
                        tail += extra;
                        es = {};
                    }
                    static uint64_t lastDisp = 0, lastInterp = 0, lastGuard = 0, lastSlow = 0, lastIndMiss = 0;
                    static uint64_t lastSlowR = 0, lastSlowW = 0, lastSlowGx = 0, lastSlowLdm = 0, lastSlowStm = 0, lastSyncLp = 0;
                    const uint64_t dDisp = rc_stats.dispatches >= lastDisp ? rc_stats.dispatches - lastDisp : rc_stats.dispatches;
                    const uint64_t dInt = rc_stats.interpreted >= lastInterp ? rc_stats.interpreted - lastInterp : rc_stats.interpreted;
                    const uint64_t dGuard = rc_stats.guardFails >= lastGuard ? rc_stats.guardFails - lastGuard : rc_stats.guardFails;
                    const uint64_t dSlow = rc_asm_slow_op_count - lastSlow;
                    const uint64_t dIndMiss = rc_asm_ind_miss_count - lastIndMiss;
                    const uint64_t dSlowR = rc_diag_slow_r - lastSlowR;
                    const uint64_t dSlowW = rc_diag_slow_w - lastSlowW;
                    const uint64_t dSlowGx = rc_diag_slow_gxfifo - lastSlowGx;
                    const uint64_t dSlowLdm = rc_diag_slow_ldm - lastSlowLdm;
                    const uint64_t dSlowStm = rc_diag_slow_stm - lastSlowStm;
                    const uint64_t dSyncLp = rc_diag_sync_loop - lastSyncLp;
                    lastDisp = rc_stats.dispatches; lastInterp = rc_stats.interpreted; lastGuard = rc_stats.guardFails;
                    lastSlow = rc_asm_slow_op_count; lastIndMiss = rc_asm_ind_miss_count;
                    lastSlowR = rc_diag_slow_r; lastSlowW = rc_diag_slow_w; lastSlowGx = rc_diag_slow_gxfifo;
                    lastSlowLdm = rc_diag_slow_ldm; lastSlowStm = rc_diag_slow_stm; lastSyncLp = rc_diag_sync_loop;
                    char lpPcBuf[24] = {};
                    if (dSyncLp >= (uint64_t)(20 * perfN) && rc_diag_sync_loop_last_pc)
                        snprintf(lpPcBuf, sizeof(lpPcBuf), "(%08x)", (unsigned)rc_diag_sync_loop_last_pc);
                    snprintf(extra, sizeof(extra), "; rc: disp=%.0f/f interp=%.0f/f guard=%.1f/f flatOk=%u slow=%.0f/f indMiss=%.0f/f mem(R=%.0f,W=%.0f,gx=%.0f,ldm=%.0f,stm=%.0f,lp=%.0f%s)",
                        (double)dDisp / perfN, (double)dInt / perfN, (double)dGuard / perfN,
                        (unsigned)rc_asm_flat_ok, (double)dSlow / perfN, (double)dIndMiss / perfN,
                        (double)dSlowR / perfN, (double)dSlowW / perfN, (double)dSlowGx / perfN,
                        (double)dSlowLdm / perfN, (double)dSlowStm / perfN, (double)dSyncLp / perfN, lpPcBuf);
                    tail += extra;
                }
#endif
                // With the pipeline, emulate is the emulation thread's time, and compose,
                // present and wait happen alongside it, the main thread then waiting for the
                // emulation the time given at the end.
                if (pipelined)
                {
                    snprintf(extra, sizeof(extra), "; pipeline: waited for the emulation %.2f ms", perfAcc[1] / perfN);
                    tail += extra;
                }
                if (presentIntervals.size() > 10)
                {
                    std::sort(presentIntervals.begin(), presentIntervals.end());
                    double sum = 0, sq = 0;
                    for (double v : presentIntervals) sum += v;
                    const double mean = sum / presentIntervals.size();
                    for (double v : presentIntervals) sq += (v - mean) * (v - mean);
                    snprintf(extra, sizeof(extra), "; present interval mean %.3f sd %.3f p99 %.2f max %.2f ms",
                        mean, std::sqrt(sq / presentIntervals.size()),
                        presentIntervals[presentIntervals.size() * 99 / 100], presentIntervals.back());
                    tail += extra;
                }
                presentIntervals.clear();
                if (shownGaps)
                {
                    snprintf(extra, sizeof(extra), "; shown over 17.5 ms after the last: %llu of %llu",
                        (unsigned long long)shownGapsLong, (unsigned long long)shownGaps);
                    tail += extra;
                    shownGaps = shownGapsLong = 0;
                }
                if (ahead && aheadShown)
                {
                    snprintf(extra, sizeof(extra), "; shown a frame later: %llu of %llu over 2 ms late",
                        (unsigned long long)aheadLate, (unsigned long long)aheadShown);
                    tail += extra;
                    aheadLate = aheadShown = 0;
                }
                if (perfDsFrames > (uint64_t)perfN)
                {
                    snprintf(extra, sizeof(extra), "; fast forward: %.2f DS frames a frame", (double)perfDsFrames / perfN);
                    tail += extra;
                }
#ifdef __vita__
                snprintf(extra, sizeof(extra), "; scene=%s changes=%u queued=%d",
                    presentScene ? presentScene : "none", presentSceneChanges, aheadCount);
                tail += extra;
                if (timedInputs)
                {
                    snprintf(extra, sizeof(extra), "; input poll to swap %.2f ms", inputToSwapMs / timedInputs);
                    tail += extra;
                    timedInputs = 0;
                    inputToSwapMs = 0;
                }
                presentScene = nullptr;
                presentSceneChanges = 0;
                if (audio)
                {
                    SDL_LockAudioDevice(audio);
                    const int queued = vitaAudio.Queued();
                    const unsigned underruns = vitaAudio.Underruns();
                    SDL_UnlockAudioDevice(audio);
                    snprintf(extra, sizeof(extra), "; audio queue=%dms underruns=%u", queued / 48, underruns);
                    tail += extra;
                }
#endif
                perfDsFrames = 0;
                fprintf(stderr, "[perf] input %.2f  emulate %.2f  scene %.2f  compose %.2f  present %.2f  wait %.2f ms; worst frame %.1f ms%s\n",
                    perfAcc[0] / perfN, (pipelined ? perfEmu : perfAcc[1]) / perfN, perfAcc[2] / perfN, perfAcc[3] / perfN, perfAcc[4] / perfN,
                    perfAcc[5] / perfN, perfWorst, tail.c_str());
                for (double& a : perfAcc) a = 0;
                timingWait3D = timingWaitWide = 0;
                perfEmu = 0;
                perfN = 0;
                perfWorst = 0;
            }
        }
        uint32_t keys = 0;
        bool touching = false;
        int touchX = 0, touchY = 0;
        MenuInput nav;              // edge-triggered menu input for this tick
        static unsigned menuEvents = 0; // (input events seen: the pause menu is drawn again after any)
        bool toggleMenu = false;
        bool kbFast = false;
        float curDX = 0, curDY = 0;
        bool curPress = false;
        PadState ps;
        // (Buttons pressed since the last tick, from SDL's events, in PAD_* order: a tap shorter
        // than a tick, which reading the buttons alone misses while a slow menu page is drawn,
        // still counts as pressed for this one.)
        uint32_t padTaps = 0;
#ifdef __vita__
        const uint64_t inputPollTick = perfOn ? SDL_GetPerformanceCounter() : 0;
#endif

        int outW = opt.composeW > 0 ? opt.composeW : 1280, outH = opt.composeH > 0 ? opt.composeH : 720;

        if (!opt.headless)
        {
            SDL_Event ev;
            touchPad.NextFrame();
            // The pause menu takes taps on itself: a row is chosen and used at once (a setting
            // changes: the left part of the box back, the rest forward); a tap beside the box
            // closes the menu.
            auto menuTap = [&](float fx, float fy) {
                if(menuPage==PAGE_CMAP){nav.back=true;return;}
                // (CONTROLS choosing a key or button: only the prompt's CANCEL and CLEAR BINDING.)
                if(menuPage==PAGE_KEYS&&capturing>=0){const int b=SettingsArt::PromptHit((int)fx,(int)fy);if(b==0)captureEnd();else if(b==1)captureClear();return;}
                menu.Tap((int)fx,(int)fy,nav,sliderTap);
            };
            while (SDL_PollEvent(&ev))
            {
#ifdef __vita__
                // Ignore analog stick jitter and rear touchpad noise so menuKeep is not defeated
                // every frame (avoids continuous 55ms redraw + 40ms vitaGL texture-upload stalls).
                const bool isAxisEvent = (ev.type == SDL_JOYAXISMOTION || ev.type == SDL_CONTROLLERAXISMOTION);
                const bool axisNoise = isAxisEvent || ev.type == SDL_JOYBALLMOTION || ev.type == SDL_JOYHATMOTION;
                const bool rearTouch = (ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERMOTION || ev.type == SDL_FINGERUP) &&
                                       ev.tfinger.touchId > 1;
                const int axisVal = (ev.type == SDL_CONTROLLERAXISMOTION) ? (int)ev.caxis.value
                                  : (ev.type == SDL_JOYAXISMOTION) ? (int)ev.jaxis.value : 0;
                if (!rearTouch && (!axisNoise || (menuPage == PAGE_KEYS && isAxisEvent && std::abs(axisVal) > 4096)))
                    menuEvents++;
#else
                menuEvents++; // (the pause menu is drawn again after any input: see menuKeep)
#endif
#if !defined(__SWITCH__) && !defined(SSR_PHONE)
                if ((ev.type == SDL_MOUSEMOTION && ev.motion.which != SDL_TOUCH_MOUSEID) ||
                    (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.which != SDL_TOUCH_MOUSEID))
                {
                    lastPointerUse = SDL_GetTicks();
                    pointerUsed = true;
                    if (ev.type == SDL_MOUSEBUTTONDOWN) pointerHeld = true;
                }
                if ((ev.type == SDL_MOUSEBUTTONUP && ev.button.which != SDL_TOUCH_MOUSEID) ||
                    (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST)) pointerHeld = false;
#endif
                if (ev.type == SDL_CONTROLLERBUTTONDOWN && ev.cbutton.button < PAD_COUNT)
                {
                    int b = ev.cbutton.button;
#ifdef __SWITCH__
                    // (As ReadPad: SDL's Xbox positions back to the Switch's labels.)
                    static const int labelled[] = { PAD_B, PAD_A, PAD_Y, PAD_X };
                    if (b <= PAD_Y) b = labelled[b];
#endif
                    padTaps |= 1u << b;
                }
                if ((ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERUP) && !menu.open)
                {
#ifdef __vita__
                    // On PS Vita SDL2, front screen is touchId == 1 and rear touchpad is touchId == 2.
                    if (ev.tfinger.touchId > 1) continue;
#endif
                    const float x = ev.tfinger.x, y = ev.tfinger.y;
                    if (ev.type == SDL_FINGERDOWN && !dexSwipe.down)
                    {
                        dexSwipe.id = ev.tfinger.fingerId;
                        dexSwipe.down = true;
                        dexSwipe.x0 = x;
                        dexSwipe.y0 = y;
                    }
                    else if (ev.type == SDL_FINGERUP && dexSwipe.down && ev.tfinger.fingerId == dexSwipe.id)
                    {
                        dexSwipe.down = false;
                        const float dx = x - dexSwipe.x0, dy = y - dexSwipe.y0;
                        if (std::fabs(dx) >= 0.25f && std::fabs(dx) > 2 * std::fabs(dy))
                        {
                            if (g_dexShown == 1 && dx < 0 && dexSwipe.x0 > 0.5f) dexSwipeKey = KEY_A;
                            else if (g_dexShown == 2 && dx > 0 && dexSwipe.x0 < 0.5f) dexSwipeKey = KEY_B;
                            else dexSwipeKey = -1;
                            if (dexSwipeKey >= 0)
                            {
                                dexSwipeFrames = 6;
                                fprintf(stderr, "[dex] swipe: %s\n", dexSwipeKey == KEY_A ? "open" : "close");
                            }
                        }
                    }
                }
                else if (ev.type == SDL_FINGERUP && ev.tfinger.fingerId == dexSwipe.id) dexSwipe.down = false;
                if (ev.type == SDL_QUIT) running = false;
                else if (ev.type == SDL_TEXTINPUT && menu.open && (menuPage == PAGE_CSEARCH || menuPage == PAGE_RSEARCH))
                {
                    auto& query=menuPage==PAGE_RSEARCH?companionQuery:cheatQuery;
                    for (const unsigned char c:std::string(ev.text.text))
                        if (query.size()<48 && (std::isalnum(c) || c==' ')) query+=(char)std::toupper(c);
                    buildMenu();
                }
                else if (ev.type == SDL_TEXTINPUT && menu.open && raTyping)
                {
                    raTyped += ev.text.text;
                    if (raTyped.size() > 128) raTyped.resize(128);
                    buildMenu();
                }
                else if ((menu.open || menuDrag.active) &&
                         (ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERMOTION || ev.type == SDL_FINGERUP))
                {
#ifdef __vita__
                    if (ev.tfinger.touchId > 1) continue;
#endif
                    int ow = 0, oh = 0;
                    SDL_GetRendererOutputSize(renderer, &ow, &oh);
                    const int x = (int)(ev.tfinger.x * ow), y = (int)(ev.tfinger.y * oh);
                    if (menuDrag.active)
                    {
                        if (ev.tfinger.fingerId != menuDragFinger) continue;
                        if (!menu.open || menuPage != menuDragPage) { menuDrag.active = false; continue; }
                        if (menu.style == 1)
                        {
                            if (menuDrag.Move(y, std::max(12, oh / 60), menu.scrollPx)) menu.freeScroll = true;
                        }
                        else
                        {
                            // (A plain list scrolls by whole rows.)
                            int px = 0;
                            if (menuDrag.Move(y, std::max(12, oh / 60), px) && menu.drawnLineH > 0)
                            {
                                menu.scroll = std::max(0, px / menu.drawnLineH);
                                menu.freeScroll = true;
                            }
                        }
                        if (ev.type == SDL_FINGERUP && menuDrag.End()) menuTap(x, y);
                    }
                    else if (ev.type == SDL_FINGERDOWN)
                    {
                        const int item = menu.ItemAt(x, y);
                        // A finger put down on a page that scrolls may be the start of a drag: a
                        // settings page anywhere across its rows (on a heading or between rows
                        // too, not only on a row), and a plain list (cheats, the companion's
                        // lists) anywhere in its box. Let go without moving, it is a tap.
                        const bool settingsRows = menu.style == 1 && !menu.keyGrid && !menu.slotGrid &&
                            !(item >= 0 && menu.items[item].kind == Menu::K_BACK) && x >= menu.rowX && x < menu.rowX + menu.rowW;
                        const bool plainList = menu.style == 0 && menu.columns == 0 && menu.drawnLineH > 0 && item != -2;
                        if (settingsRows || plainList)
                        {
                            menuDrag.Begin(y, menu.style == 1 ? menu.scrollPx : menu.scroll * menu.drawnLineH);
                            menuDragFinger = ev.tfinger.fingerId;
                            menuDragPage = menuPage;
                        }
                        else menuTap(x, y);
                    }
                }
#if defined(__SWITCH__) || defined(__vita__)
                else if (ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERMOTION || ev.type == SDL_FINGERUP)
                {
#ifdef __vita__
                    // PS Vita SDL2 registers front capacitive touch (SCE_TOUCH_PORT_FRONT) as
                    // touchId == 1 and rear touchpad (SCE_TOUCH_PORT_BACK) as touchId == 2.
                    // Ignore only rear touchpad (touchId > 1) so front touch works reliably!
                    if (ev.tfinger.touchId > 1) continue;
#endif
                    int ow = 0, oh = 0;
                    SDL_GetRendererOutputSize(renderer, &ow, &oh);
                    const float fx = ev.tfinger.x * ow, fy = ev.tfinger.y * oh;
                    if (ev.type == SDL_FINGERDOWN && !switchFinger)
                    {
                        if (menu.open)
                        {
                            menuTap(fx, fy);
                            continue;
                        }
                        switchFinger = true;
                        switchFingerDelivered = false;
                        switchFingerId = ev.tfinger.fingerId;
                        switchFingerX = fx;
                        switchFingerY = fy;
                        switchFingerTapHold = 2;
                        switchFingerTapX = fx;
                        switchFingerTapY = fy;
                    }
                    if (switchFinger && ev.tfinger.fingerId == switchFingerId)
                    {
                        switchFingerX = fx;
                        switchFingerY = fy;
                        if (ev.type == SDL_FINGERUP)
                        {
                            switchFinger = false;
                            mouseDown = false;
                            // If a held touch was already sampled for at least 1 frame, release immediately on finger lift
                            if (switchFingerDelivered) switchFingerTapHold = 0;
                        }
                    }
                }
#endif
                else if (ev.type == SDL_APP_WILLENTERBACKGROUND || ev.type == SDL_APP_TERMINATING)
                {
                    // A phone may close the app at any time once it is in the background.
                    if (!opt.noSave) FlushSave(opt.save);
                    cfg.Save(opt.config);
                }
                else if (ev.type == SDL_APP_DIDENTERFOREGROUND)
                {
                    // The DS clock only ticks while frames run. Sleep or the app sitting in the
                    // background leaves it behind; putting the host time back is what a real DS
                    // does when it wakes, and what a launch already does (#36).
                    SetClock(*nds, false);
                }
                else if (touchPadUsed && (ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERMOTION || ev.type == SDL_FINGERUP))
                {
                    int ow = 0, oh = 0;
                    SDL_GetRendererOutputSize(renderer, &ow, &oh);
                    touchPad.Layout(ow, oh);
                    float fx = ev.tfinger.x * ow, fy = ev.tfinger.y * oh;
                    if(overlayFinger && ev.tfinger.fingerId==overlayFingerId)
                    {
                        if(ev.type==SDL_FINGERUP)overlayFinger=false;
                        continue;
                    }
                    if(cfg.companionOverlay&&!menu.open&&ev.type==SDL_FINGERDOWN&&liveTouch(fx,fy))
                    {overlayFinger=true;overlayFingerId=ev.tfinger.fingerId;continue;}
                    // The pause menu takes taps on itself: a row is chosen and used at once (a
                    // setting changes: the left part of the box back, the rest forward); a tap
                    // beside the box, away from the buttons, closes the menu.
                    if (menu.open && ev.type == SDL_FINGERDOWN)
                    {
                        menuTap(fx, fy);
                        continue;
                    }
                    if (ev.type == SDL_FINGERDOWN)
                    {
                        // A finger on the screen brings the controls back (that finger only
                        // touches the picture, see Down).
                        touchPad.Down(ev.tfinger.fingerId, fx, fy);
                        touchPad.visible = true;
                    }
                    else if (ev.type == SDL_FINGERMOTION) touchPad.Move(ev.tfinger.fingerId, fx, fy);
                    else touchPad.Up(ev.tfinger.fingerId);
                }
                else if (ev.type == SDL_KEYDOWN && !ev.key.repeat)
                {
                    SDL_Keycode k = ev.key.keysym.sym;
                    const int sc = ev.key.keysym.scancode;
                    // (The action CONTROLS gives this key, if any: those keys do that and nothing else.)
                    const int act = cfg.controls.ActionOfKey(sc);
                    if (menu.open && (menuPage == PAGE_CSEARCH || menuPage == PAGE_RSEARCH) && (k == SDLK_BACKSPACE || k == SDLK_RETURN || k == SDLK_KP_ENTER))
                    {
                        auto& query=menuPage==PAGE_RSEARCH?companionQuery:cheatQuery;
                        if (k == SDLK_BACKSPACE) {if(!query.empty())query.pop_back();buildMenu();}
                        else {SDL_StopTextInput();if(menuPage==PAGE_RSEARCH)goPage(PAGE_REFERENCE,M_REFERENCE_QUERY);else{cheatWhere=-4;goPage(PAGE_CHEATS,M_CSEARCH);}}
                    }
                    else if (menu.open && (menuPage == PAGE_CSEARCH || menuPage == PAGE_RSEARCH) && k >= 32 && k < 127) {}
                    else if (menu.open && raTyping)
                    {
                        // LOG IN: typing (SDL_TEXTINPUT, above); ENTER goes on, ESC leaves it.
                        if (k == SDLK_ESCAPE || k == SDLK_AC_BACK) raCancel();
                        else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) raNext();
                        else if (k == SDLK_BACKSPACE && !raTyped.empty())
                        {
                            // (One letter back, a whole one in UTF-8.)
                            raTyped.pop_back();
                            while (!raTyped.empty() && ((unsigned char)raTyped.back() & 0xC0) == 0x80) raTyped.pop_back();
                            if (!raTyped.empty() && ((unsigned char)raTyped.back() & 0xC0) == 0xC0) raTyped.pop_back();
                            buildMenu();
                        }
                    }
                    else if (menu.open && capturing >= 0)
                    {
                        // CONTROLS waiting for a key: ESC leaves it as it was; BACKSPACE or DELETE
                        // clear one of Fulldex's own shortcuts (CLEAR BINDING).
                        if ((k == SDLK_BACKSPACE || k == SDLK_DELETE) && Controls::Bindings::Clearable(capturing)) captureClear();
                        else if (k != SDLK_ESCAPE && k != SDLK_AC_BACK && ctlKeyboard)
                        {
                            // (A key another action has: the prompt says so, and a second press swaps the two.)
                            const int other = cfg.controls.ActionOfKey(sc);
                            if (other >= 0 && other != capturing && capturePending != sc)
                            {
                                capturePending = sc;
                                captureUntil = SDL_GetTicks() + 5000;
                            }
                            else
                            {
                                cfg.controls.SetKey(capturing, sc);
                                if (other >= 0 && other != capturing) say(std::string(Controls::ActionName(capturing)) + " AND " + Controls::ActionName(other) + " SWAPPED KEYS");
                                cfg.Save(opt.config);
                                captureEnd();
                            }
                        }
                        else captureEnd();
                    }
                    else if (k == SDLK_ESCAPE || k == SDLK_AC_BACK || act == Controls::MENU)
                    {
                        if (menu.open) nav.back = true;
                        else toggleMenu = true;
                    }
                    else if (menu.open)
                    {
                        if (k == SDLK_UP || act == Controls::UP) nav.up = true;
                        else if (k == SDLK_DOWN || act == Controls::DOWN) nav.down = true;
                        else if (k == SDLK_LEFT || act == Controls::LEFT) nav.left = true;
                        else if (k == SDLK_RIGHT || act == Controls::RIGHT) nav.right = true;
                        else if (k == SDLK_RETURN || act == Controls::A) nav.accept = true;
                        else if (act == Controls::B) nav.back = true;
                    }
                    else if (act == Controls::SWAP) focus.manualFlip = !focus.manualFlip;
#ifndef __vita__
                    else if (act == Controls::SAVE) saveQuick();
                    else if (act == Controls::LOAD) loadQuick();
#endif
                    else if (act >= 0) {} // (a DS button, or fast forward: read as held, below)
                    else if (k == SDLK_TAB) layout = LayoutNext(layout);
                    else if (k == SDLK_F2) focus.mode = (focus.mode + 1) % 3;
                    else if (k == SDLK_F11
#ifdef __APPLE__
                        || (k == SDLK_f && (ev.key.keysym.mod & KMOD_GUI) && (ev.key.keysym.mod & KMOD_CTRL))
#endif
                    )
                    {
                        cfg.fullscreen = !cfg.fullscreen;
                        SDL_SetWindowFullscreen(window, cfg.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                        SDL_ShowCursor(cfg.fullscreen ? SDL_DISABLE : SDL_ENABLE);
                    }
                }
                else if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
                    { mouseDown = false; fastInputFocused = false; fastButton.Block(); }
                else if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED)
                    fastInputFocused = true;
#ifdef SSR_PC_LAUNCHER
                // (The size the window is given, kept for next time; not the screen's when fullscreen.)
                else if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED &&
                         !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN))
                {
                    cfg.windowW = ev.window.data1;
                    cfg.windowH = ev.window.data2;
                }
#endif
                // A mouse click in the pause menu is a tap on it (a finger's is taken above; SDL's
                // mouse events made from a finger are skipped so a tap is not used twice).
                else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT && menu.open &&
                         ev.button.which != SDL_TOUCH_MOUSEID)
                {
                    int ow = 0, oh = 0, ww = 0, wh = 0;
                    SDL_GetRendererOutputSize(renderer, &ow, &oh);
                    SDL_GetWindowSize(window, &ww, &wh);
                    if (ww > 0 && wh > 0) menuTap(float(ev.button.x) * ow / ww, float(ev.button.y) * oh / wh);
                }
                else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT &&
                         ev.button.which != SDL_TOUCH_MOUSEID)
                {
                    int x=0,y=0,ow=0,oh=0,ww=0,wh=0;SDL_GetRendererOutputSize(renderer,&ow,&oh);SDL_GetWindowSize(window,&ww,&wh);
                    if(cfg.companionOverlay&&!menu.open&&ww>0&&wh>0&&liveTouch((float)ev.button.x*ow/ww,(float)ev.button.y*oh/wh))
                    {overlayMouse=true;(void)x;(void)y;}
                    // A quick click can go down and up between two frames, and the game, which reads the
                    // touch screen once a frame, never saw it (the Pokeathlon's START did nothing): a
                    // click lasts at least 4 frames.
                    else { mouseDown = true; mouseTapHold = 4; }
                }
                else if (ev.type == SDL_MOUSEBUTTONUP && ev.button.button == SDL_BUTTON_LEFT &&
                         ev.button.which != SDL_TOUCH_MOUSEID)
                {overlayMouse=false;mouseDown=false;}
                // (Every joystick is announced by SDL_JOYDEVICEADDED, game controllers also
                // by SDL_CONTROLLERDEVICEADDED; Open takes each once.)
                else if (ev.type == SDL_JOYDEVICEADDED || ev.type == SDL_CONTROLLERDEVICEADDED)
                {
                    if (pads.Open(ev.jdevice.which)) say("CONTROLLER CONNECTED");
                }
                else if (ev.type == SDL_JOYDEVICEREMOVED && pads.Close(ev.jdevice.which))
                {
                    // Pause rather than leave the game running with nobody at the controls.
                    if (pads.Empty() && !menu.open) toggleMenu = true;
                    say("CONTROLLER DISCONNECTED");
                }
            }
            SDL_GetMouseState(&mouseX, &mouseY);
            SDL_GetRendererOutputSize(renderer, &outW, &outH);
            // SDL mouse positions are window points; layout, cursor and touch use output pixels.
            // Refresh each frame for resize and movement between Retina/external displays.
            int windowW = 0, windowH = 0;
            SDL_GetWindowSize(window, &windowW, &windowH);
            if (outW <= 0 || outH <= 0 || windowW <= 0 || windowH <= 0 ||
                (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED))
            {
                SDL_Delay(16);
                continue;
            }
            mouseX = int(double(mouseX) * outW / windowW);
            mouseY = int(double(mouseY) * outH / windowH);
#if !defined(__SWITCH__) && !defined(SSR_PHONE)
            // Fullscreen still accepts mouse/trackpad touches. Show where they will land,
            // including during a held drag, then clear the pointer after it becomes idle.
            const uint32_t pointerNow = SDL_GetTicks();
            if (pointerHeld) lastPointerUse = pointerNow;
            SDL_ShowCursor(!cfg.fullscreen || (pointerUsed && pointerNow - lastPointerUse < 2500)
                           ? SDL_ENABLE : SDL_DISABLE);
#endif
#if defined(__SWITCH__) || defined(__vita__)
            if (switchFinger)
            {
                switchFingerDelivered = true;
                switchFingerTapHold = 0;
                mouseDown = true;
                mouseX = (int)switchFingerX;
                mouseY = (int)switchFingerY;
            }
            else if (switchFingerTapHold > 0)
            {
                switchFingerTapHold--;
                mouseDown = true;
                mouseX = (int)switchFingerTapX;
                mouseY = (int)switchFingerTapY;
            }
#endif
            ps = ReadPad(pads);
            for (int i = 0; i < PAD_COUNT; i++) if (padTaps & (1u << i)) ps.btn[i] = true;
            physPad = ps;
            ps = RemapPad(ps, cfg.controls, cfg.byLabel); // (CONTROLS)
            ctrlStart = ps.btn[PAD_START]; // (a controller's, before the on-screen buttons join in)
            if (touchPadUsed)
            {
                touchPad.Layout(outW, outH);
                // Using a controller hides them: a connected one is not proof enough, as
                // Android reports some built-in keys as one.
                bool padUsed = fabsf(ps.lx) > 0.5f || fabsf(ps.ly) > 0.5f;
                for (int i = 0; i < PAD_COUNT; i++) padUsed |= ps.btn[i];
                if (padUsed) touchPad.visible = false;
                // A finger on the picture touches the game's touch screen, like the mouse.
                float fx, fy;
                mouseDown = touchPad.ScreenFinger(fx, fy);
                if (mouseDown)
                {
                    mouseX = (int)fx;
                    mouseY = (int)fy;
                }
                // The on-screen buttons go by their labels: the one marked A is the DS's A.
                bool held[PAD_COUNT] = {};
                touchPad.Apply(held, touchMenuHeld);
                touchStart = held[PAD_START];
                if (!cfg.byLabel)
                {
                    std::swap(held[PAD_A], held[PAD_B]);
                    std::swap(held[PAD_X], held[PAD_Y]);
                }
                for (int i = 0; i < PAD_COUNT; i++) ps.btn[i] |= held[i];
                if (touchMenuHeld && !prevTouchMenu) toggleMenu = true;
                prevTouchMenu = touchMenuHeld;
                if (touchPad.visible && touchPad.FastHeld()) kbFast = true; // (the >> button)
            }

            const Uint8* kb = SDL_GetKeyboardState(nullptr);
            // (Read with the menu open too: the key that closes it must not reach the game until
            // it is let go, as with a controller's buttons.)
            kbKeysHeld = KeyboardKeys(cfg.controls);
            if (!menu.open)
            {
                if (!swallowMenuButtons) keys |= kbKeysHeld;
                // (The touch cursor's keys, unless CONTROLS gave one of them to something.)
                auto keyFree = [&](int s) { return kb[s] && cfg.controls.ActionOfKey(s) < 0; };
                if (keyFree(SDL_SCANCODE_J)) curDX -= 1;
                if (keyFree(SDL_SCANCODE_L)) curDX += 1;
                if (keyFree(SDL_SCANCODE_I)) curDY -= 1;
                if (keyFree(SDL_SCANCODE_K)) curDY += 1;
                if (keyFree(SDL_SCANCODE_SPACE)) curPress = true;
                if (kb[cfg.controls.Key(Controls::FAST)]) kbFast = true;
            }
        }

        // A test run (testrun.h) goes by its script alone: buttons pressed meanwhile (or a
        // controller going away, which opens the pause menu) would pause it, and it would
        // never get to its last frame and end.
        if (opt.testRun)
        {
            ps = PadState();
            keys = 0;
            toggleMenu = false;
            mouseDown = false;
        }

        // (A game that is not recompiled: its battle from its functions.)
        const bool fwBattle = funcWatchOn && (funcWatch.Ran(bw2.battle, 2) || funcWatch.Ran(pt.battle, 2));
        const bool mashing = opt.battleMash && (appRunning("Battle") || fwBattle);
        if (mashing && (frame / 12) % 2 == 0)
        {
            // A fights; if that wandered into the in-battle party or bag screen (e.g. by answering
            // Yes to "switch Pokemon?"), B backs out and declines the question that led there.
            // If B does not leave it (the lead fainted), move to the next Pokemon and send it out.
            static uint32_t submenuSeen = 0, submenuSince = 0;
            if (sectionActive("OVY_8") || (pt.on && (funcWatch.Ran(pt.battleBag, 2) || funcWatch.Ran(pt.battleParty, 2))))
            {
                if (!submenuSince || frame - submenuSeen > 24) submenuSince = frame;
                submenuSeen = frame;
            }
            if (submenuSeen == frame && frame - submenuSince > 600)
            {
                static const int cycle[4] = { KEY_B, KEY_RIGHT, KEY_A, KEY_A };
                keys |= 1 << cycle[(frame / 24) % 4];
            }
            else if (submenuSeen && frame - submenuSeen < 240)
                keys |= 1 << KEY_B;
            else if ((frame / 24) % 2 == 0)
                keys |= 1 << KEY_A;
            else
            {
                // Every other press is a touch on one of the left-hand moves (FIGHT in the command
                // menu), so that the first move running out of PP does not stall the battle.
                touching = true;
                touchX = 60;
                touchY = (frame / 48) % 2 ? 115 : 55;
            }
        }
        bool navigating = false;
        if (navState.active && opt.navStopOnBattle && navState.started && appRunning("Battle"))
        {
            printf("nav: battle started at frame %u, stopping\n", frame);
            navState.active = false;
        }
        if (navState.active && !mashing && scriptClock >= opt.navAfter)
        {
            int map, x, z;
            if (playerPos(map, x, z))
            {
                navigating = true;
                if (!navState.started) navState.started = frame;
                if (navState.map != -1 && map != navState.map)
                {
                    // Went through a door: that waypoint is done and the grid is a new one.
                    printf("nav: map %d -> %d at frame %u\n", navState.map, map, frame);
                    if (navState.idx < navState.way.size() &&
                        std::abs(navState.way[navState.idx].first - navState.fromX) +
                        std::abs(navState.way[navState.idx].second - navState.fromZ) <= 2)
                        navState.idx++;
                    navState.blocked.clear();
                    navState.dir = -1;
                    navState.pushDir = -1;
                }
                navState.map = map;
                navState.outdoor = x >= 96 || z >= 96; // interiors have their own small grids
                while (navState.idx < navState.way.size() && navState.way[navState.idx] == std::make_pair(x, z))
                {
                    printf("nav: reached %d,%d at frame %u\n", x, z, frame);
                    navState.pushDir = navState.push[navState.idx];
                    navState.idx++;
                    navState.dir = -1;
                }
                if (navState.pushDir >= 0)
                {
                    static const int pushKeys[4] = { KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT };
                    keys |= 1 << pushKeys[navState.pushDir];
                }
                else if (navState.idx >= navState.way.size() || frame - navState.started > 150000)
                {
                    printf("nav: %s at frame %u, map %d x %d z %d\n",
                        navState.idx >= navState.way.size() ? "done" : "gave up", frame, map, x, z);
                    navState.active = false;
                    navigating = false;
                }
                else
                {
                    if (navState.dir >= 0 && (x != navState.fromX || z != navState.fromZ))
                        navState.dir = -1; // moved
                    else if (navState.dir >= 0 && frame - navState.since > 60)
                    {
                        navState.blocked.insert({ x, z, navState.dir });
                        navState.dir = -1;
                    }
                    if (navState.dir < 0)
                    {
                        auto [tx, tz] = navState.way[navState.idx];
                        navState.dir = navStep(x, z, tx, tz);
                        if (navState.dir < 0)
                        {
                            navState.blocked.clear();
                            navState.dir = navStep(x, z, tx, tz);
                        }
                        navState.fromX = x;
                        navState.fromZ = z;
                        navState.since = frame;
                    }
                    static const int navKeys[4] = { KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT };
                    if (navState.dir >= 0)
                    {
                        keys |= 1 << navKeys[navState.dir];
                        navState.lastDir = navState.dir;
                    }
                    else if (navState.lastDir >= 0)
                        keys |= 1 << navKeys[navState.lastDir]; // side doors open by walking on into them
                    // With no route (e.g. mid-warp, the target is on the next map) just wait.
                    // Dismiss anything that stops the walk (signs, people talking).
                    if (frame - navState.since > 24 && (frame / 6) % 2 == 0) keys |= 1 << KEY_B;
                }
            }
        }
        const bool holdScript = mashing || navigating;
        for (const ScriptEvent& ev : script)
        {
            if (holdScript) break;
            if (scriptClock < ev.start || scriptClock > ev.end) continue;
            keys |= ev.keys;
            if (ev.touch)
            {
                touching = true;
                touchX = ev.tx;
                touchY = ev.ty;
            }


            for (int i = 0; i < PAD_COUNT; i++)
                if (ev.padButtons & (1u << i)) ps.btn[i] = true;
            if (ev.lx != 0) ps.lx = ev.lx;
            if (ev.ly != 0) ps.ly = ev.ly;
            if (ev.rx != 0) ps.rx = ev.rx;
            if (ev.ry != 0) ps.ry = ev.ry;
            if (ev.lt != 0) ps.lt = ev.lt;
            if (ev.rt != 0) ps.rt = ev.rt;
        }

        // CONTROLS waiting for a controller's button: once every button is let go, the next one
        // pressed. Nothing else happens meanwhile (and the button stays out of the menu).
        if (menu.open && capturing >= 0)
        {
            bool anyDown = physPad.lt > 0.5f || physPad.rt > 0.5f;
            for (bool b : physPad.btn) anyDown |= b;
            if (!captureReleased) captureReleased = !anyDown;
            else if (!ctlKeyboard)
            {
                const int in = NewPadInput(physPad, prevPhysPad);
                // (A button another action has: the prompt says so first; pressed again, the two swap.)
                int other = -1;
                if (in >= 0)
                    for (int b = 0; b < Controls::COUNT; b++)
                        if (b != capturing && cfg.controls.Pad(b, cfg.byLabel) == in) other = b;
                if (in >= 0 && other >= 0 && capturePending != in)
                {
                    capturePending = in;
                    captureReleased = false;
                    captureUntil = SDL_GetTicks() + 5000;
                }
                else if (in >= 0)
                {
                    cfg.controls.SetPad(capturing, in, cfg.byLabel);
                    capturePending = -1;
                    if (other >= 0) say(std::string(Controls::ActionName(capturing)) + " AND " + Controls::ActionName(other) + " SWAPPED BUTTONS");
                    cfg.Save(opt.config);
                    capturing = -1;
                    navHoldOff = true;
                    buildMenu();
                }
            }
            if (capturing >= 0 && SDL_GetTicks() > captureUntil) captureEnd();
            toggleMenu = false;
            nav = MenuInput();
            ps = PadState();
        }
        // Save and load state: the button given in KEYS AND BUTTONS, once as it goes down.
        // Read here, before this frame's buttons are remembered.
        {
            const int saveIn = cfg.controls.Pad(Controls::SAVE, cfg.byLabel);
            const int loadIn = cfg.controls.Pad(Controls::LOAD, cfg.byLabel);
            saveEdge = !menu.open && InputHeld(physPad, saveIn) && !InputHeld(prevPhysPad, saveIn);
            loadEdge = !menu.open && InputHeld(physPad, loadIn) && !InputHeld(prevPhysPad, loadIn);
        }
        prevPhysPad = physPad;
        if (navHoldOff)
        {
            bool anyDown = false;
            for (bool b : ps.btn) anyDown |= b;
            if (anyDown) ps = PadState();
            else navHoldOff = false;
        }

        // Controller: the pause menu opens with Guide, or with Start and Select together.
        auto pressed = [&](int b) { return ps.btn[b] && !prevPad.btn[b]; };
        bool comboMenu = ps.btn[PAD_START] && ps.btn[PAD_BACK];
        // (With START BUTTON on PAUSE MENU, a controller's START alone; the on-screen START of a
        // phone stays the DS's, beside its own MENU button.)
        const bool startPress = cfg.startMenu && ctrlStart && !prevCtrlStart;
        if (pressed(PAD_GUIDE) || startPress || (!cfg.startMenu && comboMenu && !prevComboMenu)) toggleMenu = true;
        prevComboMenu = comboMenu;
        prevCtrlStart = ctrlStart;

        MenuInput heldNow;
        heldNow.up = ps.btn[PAD_UP] || ps.ly < -0.5f;
        heldNow.down = ps.btn[PAD_DOWN] || ps.ly > 0.5f;
        heldNow.left = ps.btn[PAD_LEFT] || ps.lx < -0.5f;
        heldNow.right = ps.btn[PAD_RIGHT] || ps.lx > 0.5f;
        {
            // (The keyboard's arrows too, for the repeat below: their key presses come as events.)
            const Uint8* ks = SDL_GetKeyboardState(nullptr);
            if (ks) { heldNow.up |= ks[SDL_SCANCODE_UP] != 0; heldNow.down |= ks[SDL_SCANCODE_DOWN] != 0; }
        }
        if (menu.open)
        {
            nav.up |= heldNow.up && !heldNav.up;
            nav.down |= heldNow.down && !heldNav.down;
            nav.left |= heldNow.left && !heldNav.left;
            nav.right |= heldNow.right && !heldNav.right;
            // Up or down held goes on by itself after a moment (24 frames, then every 4), so a long
            // list (a cheat database, the achievements) scrolls without pressing again and again
            // (GitHub #16). Left and right do not: they change values.
            static int navHold = 0;
            const bool holdUp = heldNow.up && !heldNow.down, holdDown = heldNow.down && !heldNow.up;
            if ((holdUp && heldNav.up) || (holdDown && heldNav.down)) navHold++;
            else navHold = 0;
            if (navHold >= 24 && (navHold - 24) % 4 == 0)
            {
                if (holdUp) nav.up = true;
                else nav.down = true;
            }
            nav.accept |= pressed(cfg.byLabel ? PAD_A : PAD_B);
            nav.back |= pressed(cfg.byLabel ? PAD_B : PAD_A);
        }
        if (menu.open && (nav.up || nav.down || nav.left || nav.right)) menu.freeScroll = false;
        heldNav = heldNow;

        // A choice card tapped in a settings page's preview (Menu::pickWanted): left or right pressed
        // on the row, a step a frame, the shorter way round, until it is that choice.
        {
            static int pickGuard = 0;
            if (menu.pickWanted >= 0 && menu.open && menu.style == 1 && menu.selected >= 0 && menu.selected < (int)menu.items.size())
            {
                const MenuItem& it = menu.items[menu.selected];
                const int nc = (int)it.choices.size();
                if (pickGuard == 0) pickGuard = 2 * nc + 2;
                if (it.choice == menu.pickWanted || nc <= 0 || --pickGuard <= 0) { menu.pickWanted = -1; pickGuard = 0; }
                else if (it.kind == Menu::K_TOGGLE) nav.accept = true;
                else if ((menu.pickWanted - it.choice + nc) % nc <= (it.choice - menu.pickWanted + nc) % nc) nav.right = true;
                else nav.left = true;
            }
            else { menu.pickWanted = -1; pickGuard = 0; }
        }

        // NOW PLAYING: looked at often while the tiles show, otherwise now and then (for QUIET GAME
        // MUSIC, and so the bar is ready when the menu opens); a button pressed on the bar goes to
        // the music app.
        {
            const bool onTiles = menu.open && menuPage == PAGE_MAIN;
            // (Now and then even with the menu closed, so the bar is right the moment it opens.)
            NowPlaying::Want(onTiles ? 2 : 1);
            const NowPlaying::Info np = NowPlaying::Now();
            gameMusic.External = cfg.musicQuiet && np.playing;
            if (menu.npAction >= 0)
            {
                NowPlaying::Command(menu.npAction);
                menu.npAction = -1;
            }
            // (Always there where the system can tell us: the tiles never change size. With nothing
            // playing it says so, its buttons dimmed.)
            menu.nowPlaying.shown = NowPlaying::Supported();
            menu.nowPlaying.idle = !np.active && !np.needAccess;
            menu.nowPlaying.blind = np.needAccess;
            menu.nowPlaying.playing = np.playing;
            // (Without notification access the buttons are media keys: always there.)
            menu.nowPlaying.canPrev = np.canPrev || np.needAccess;
            menu.nowPlaying.canNext = np.canNext || np.needAccess;
            menu.nowPlaying.title = np.title;
            menu.nowPlaying.artist = np.artist;
            menu.nowPlaying.app = np.app;
            static unsigned artShown = ~0u; // (the art copied only when it changes)
            if (np.artVersion != artShown)
            {
                artShown = np.artVersion;
                menu.nowPlaying.art = np.art;
                menu.nowPlaying.artW = np.artW;
                menu.nowPlaying.artH = np.artH;
            }
        }

        if (toggleMenu)
        {
            if(menuPage == PAGE_CSEARCH || menuPage == PAGE_RSEARCH) SDL_StopTextInput();
            menu.open = !menu.open;
            menuPage = 0;
            capturing = -1;
            if (raTyping)
            {
                raTyping = 0;
                raTyped.clear();
                SDL_StopTextInput();
            }
            if (menu.open)
            {
                menu.selected = 0;
                menu.npFocus = -1;
                // (The bar from the first frame the tiles show, so they are not drawn without it first
                // and then shrink to make room.)
                menu.nowPlaying.shown = NowPlaying::Supported();
                buildMenu();
            }
            else swallowMenuButtons = true;
        }
        else if (menu.open && menuPage == PAGE_RA && raTyping)
        {
            // LOG IN, typing: A (or a tap) on the row goes on, B or CANCEL leaves it.
            int dir = 0;
            const int hit = nav.back ? -2 : menu.Update(nav, dir);
            const int id = hit >= 0 && hit < (int)menuIds.size() ? menuIds[hit] : -1;
            if (hit == -2 || id == M_RA_CANCEL || (id == M_BACK && dir == 0)) raCancel();
            else if (id == M_RA_TYPED && dir == 0) raNext();
            else if (dir == 0) keyPress(hit);
        }
        else if (menu.open && menuPage == PAGE_KEYS)
        {
            // KEYS AND BUTTONS: B goes back to CONTROLS.
            int dir = 0;
            const int hit = nav.back ? -100 : menu.Update(nav, dir);
            const int role = hit == -100 ? KR_BACK : hit >= 0 && hit < (int)keyRole.size() ? keyRole[hit] : -999;
            const bool wasAsking = ctlResetAsk;
            if (hit >= 0 || hit == -100) ctlResetAsk = false; // (asked once: anything else chosen cancels it)
            if (role == KR_CHANGING) ctlKeyboard = !ctlKeyboard;
            else if (role >= 0 && role < Controls::COUNT)
            {
                // (Left or right on an action, as a tap on it does: the same as choosing it.)
                capturing = role;
                capturePending = -1;
                captureUntil = SDL_GetTicks() + 5000;
                captureReleased = false;
            }
            else if (role == KR_RESET && !wasAsking) ctlResetAsk = true;
            else if (role == KR_RESET)
            {
                cfg.controls.Reset();
                cfg.Save(opt.config);
                say("CONTROLS RESET");
            }
            else if (role == KR_BACK) goPage(PAGE_CONTROLS, M_CONTROLS);
            if ((hit >= 0 || hit == -100) && menuPage == PAGE_KEYS) buildMenu();
        }
        else if (menu.open)
        {
            // B: from a page back to the menu (on the page's own item), from the menu back to the game.
            int backTo = -1;
            if (nav.back && menuPage != PAGE_MAIN)
            {
                backTo = menuPage == PAGE_DISPLAY ? M_DISPLAY : menuPage == PAGE_SOUND ? M_SOUND : menuPage == PAGE_GRAPHICS ? M_GRAPHICS
                       : menuPage == PAGE_MATCHUPS ? M_MATCHUPS : menuPage == PAGE_CHEATS ? M_CHEATS : menuPage == PAGE_RA ? M_RA : M_CONTROLMENU;
                nav = MenuInput();
            }
            else if (nav.back)
            {
                menu.open = false;
                swallowMenuButtons = true;
            }
            int dir = 0;
            int hit = menu.Update(nav, dir);
            const int id = backTo >= 0 ? M_BACK : hit >= 0 && hit < (int)menuIds.size() ? menuIds[hit] : -1;
            if (backTo >= 0) hit = 0;
            if(id>=M_GUIDE0 && id<M_GUIDE0+(int)companionGuide.size() && dir==0)
            {
                // (GUIDE: the answer shown or hidden again, in the preview.)
                const int i=id-M_GUIDE0;
                if(!companionGuideShown.erase(i))companionGuideShown.insert(i);
                goPage(PAGE_CGUIDE,id);hit=-1;
            }
            if(id>=M_SLOT0&&id<M_SLOT0+10&&dir==0)
            {
                // (SAVE's grid: saved there, asked first if one is there already. LOAD's: asked.)
                stateSlot=id-M_SLOT0;
                const std::string path=StateSlots::Path(quickState,stateSlot);
                if(menuPage==PAGE_HUB_SAVE)
                {
                    if(StateSlots::Exists(path))goPage(PAGE_SLOT_REPLACE,M_BACK);
                    else{saveAt(path);goPage(PAGE_HUB_SAVE,id);}
                }
                else if(menuPage==PAGE_HUB_LOAD)
                {
                    if(StateSlots::Exists(path)){pendingState=path;loadFromSlot=stateSlot;goPage(PAGE_LOAD_CONFIRM,M_BACK);}
                    else say("SLOT "+std::to_string(stateSlot+1)+" IS EMPTY");
                }
                else goPage(PAGE_SLOT,M_SLOT_SAVE);
                hit=-1;
            }
            if(id>=M_CPARTY0 && id<M_CPARTY0+6 && dir==0)
            {companionMon=id-M_CPARTY0;goPage(PAGE_CMON,-1);hit=-1;}
            if(id>M_CDEX0 && id<=M_CDEX0+649 && dir==0)
            {
                // (POKEDEX: an entry not yet seen shown when chosen; the rest is all in the preview.
                // Opened from elsewhere, as the reference, the entry's own page.)
                companionSpecies=id-M_CDEX0;
                if(menuPage==PAGE_CDEXDETAIL){companionDexMoves=!companionDexMoves;goPage(menuPage,id);} // (its own page: the card between the entry and its moves)
                else if(menuPage==PAGE_CDEX||menuPage==PAGE_CLOCATION)
                {
                    // (Not seen and hidden: shown. Otherwise the preview between the entry and its moves.)
                    const bool seen=companionSnapshot.dexReady&&companionSpecies<(int)companionSnapshot.seen.size()&&companionSnapshot.seen[companionSpecies];
                    if(!seen&&!companionRevealed.count(companionSpecies))companionRevealed.insert(companionSpecies);
                    else companionDexMoves=!companionDexMoves;
                    goPage(menuPage,id);
                }
                else goPage(PAGE_CDEXDETAIL,-1);
                hit=-1;
            }
            if(id>M_CITEM0 && id<M_CITEM0+2048 && dir==0 && menuPage!=PAGE_CBAG) // (BAG: all of it is in the preview)
            {companionItem=id-M_CITEM0;goPage(PAGE_CITEM,-1);hit=-1;}
            if(id>=M_RRESULT0 && id<M_RRESULT0+4096 && menuPage==PAGE_REFERENCE && dir==0)
            {
                companionReferenceId=id-M_RRESULT0;companionReferenceReturn=true;
                if(companionReferenceKind==0){companionSpecies=companionReferenceId;goPage(PAGE_CDEXDETAIL,-1);}
                else if(companionReferenceKind==1){companionItem=companionReferenceId;goPage(PAGE_CITEM,-1);}
                else goPage(PAGE_RDETAIL,-1);
                hit=-1;
            }
            if(id>=M_EXTRA0&&id<M_EXTRA_END)
            {
                size_t count;const auto* options=OptionalFeatures::Options(count);const int option=id-M_EXTRA0;
                if(option<(int)count){cfg.*options[option].value=!(cfg.*options[option].value);cfg.Save(opt.config);readCompanion();buildMenu();}
                hit=-1;
            }
            // A cheat: on or off at once, for the game as it runs (cheats.h).
            // An achievement in ACHIEVEMENTS: its details.
            if (id >= M_ACH0 && id - M_ACH0 < (int)achList.size() && dir == 0)
            {
                achDetail = id - M_ACH0;
                goPage(PAGE_RA_DETAIL, M_BACK);
                hit = -1;
            }
            if (id == M_CHEAT_ON)
            {
                cheatWhere = -3;
                goPage(PAGE_CHEATS, -1);
                hit = -1;
            }
            else if (id >= M_CFOLDER0 && id < M_CFOLDER0 + (int)cheats.folders.size())
            {
                // (A folder opens or closes in place, its codes under it.)
                const size_t f = (size_t)(id - M_CFOLDER0);
                if (cheatOpen.size() != cheats.folders.size()) cheatOpen.assign(cheats.folders.size(), 0);
                cheatOpen[f] = !cheatOpen[f];
                buildMenu();
                hit = -1;
            }
            else if (id >= M_CHEAT0 && id < M_ACH0 && id-M_CHEAT0 < (int)cheats.items.size())
            {
                // (A, a tap or left / right: on or off at once; the preview already says what it does.)
                if(dir == 0 && menu.style != 1) {cheatDetail=id-M_CHEAT0;goPage(PAGE_CDETAIL,M_CDETAIL_TOGGLE);hit=-1;}
                else
                {
                    rc_ar_restore_code(&nds->ARM9);
                    cheats.Toggle((size_t)(id-M_CHEAT0));
                    cheats.Apply(nds->AREngine);
                    Achievements::SetCheats(cheats.On()>0 || exclusives.on);
                }
            }
            else if(id >= M_BACKUP0 && id-M_BACKUP0 < (int)saveBackups.size())
            {
                restoreChoice=id-M_BACKUP0;goPage(PAGE_RESTORE_CONFIRM,M_BACK);hit=-1;
            }
            if (id >= M_KEY0 && id <= M_KEY_SYMBOLS && dir == 0) { keyPress(hit); hit = -1; }
            auto& activeQuery=menuPage==PAGE_RSEARCH?companionQuery:cheatQuery;
            switch (id)
            {
            case M_CSEARCH:
                goPage(PAGE_CSEARCH,M_KEY0+16);SearchTyping("Search for a code");hit=-1;break;
            case M_REFERENCE:companionReferenceReturn=false;goPage(PAGE_REFERENCE,M_REFERENCE_QUERY);hit=-1;break;
            case M_REFERENCE_KIND:companionReferenceKind=(companionReferenceKind+(dir<0?4:1))%5;break;
            case M_REFERENCE_QUERY:goPage(PAGE_RSEARCH,M_KEY0+16);SearchTyping("Search");hit=-1;break;
            case M_SEARCH_LETTER:
                if(dir)searchLetter=(searchLetter+(dir<0 ? (int)searchLetters.size()-1 : 1))%(int)searchLetters.size();
                else if(activeQuery.size()<48)activeQuery+=searchLetters[searchLetter];
                break;
            case M_SEARCH_SPACE: if(activeQuery.size()<48)activeQuery+=' ';break;
            case M_SEARCH_DELETE: if(!activeQuery.empty())activeQuery.pop_back();break;
            case M_SEARCH_CLEAR: activeQuery.clear();break;
            case M_SEARCH_DONE:
                SDL_StopTextInput();if(menuPage==PAGE_RSEARCH)goPage(PAGE_REFERENCE,M_REFERENCE_QUERY);else{cheatWhere=-4;goPage(PAGE_CHEATS,M_CSEARCH);}hit=-1;break;
            case M_CINFO: goPage(PAGE_CINFO,-1);hit=-1;break;
            case M_CDETAIL_TOGGLE:
                if(cheatDetail>=0 && cheatDetail<(int)cheats.items.size())
                {
                    rc_ar_restore_code(&nds->ARM9);
                    cheats.Toggle((size_t)cheatDetail);cheats.Apply(nds->AREngine);Achievements::SetCheats(cheats.On()>0 || exclusives.on);
                }
                break;
            case M_BACKUPS:
                saveBackups=SaveBackups::List(opt.save);restoreChoice=-1;goPage(PAGE_BACKUPS,-1);hit=-1;break;
            case M_RESTORE_CONFIRM:
                if(!opt.noSave && restoreChoice>=0 && restoreChoice<(int)saveBackups.size())
                {
                    std::string error;std::vector<unsigned char> restored;
                    if(!FlushSave(opt.save))say("CURRENT SAVE COULD NOT BE KEPT - RESTORE CANCELLED");
                    else
                    {
                        if(SaveBackups::Restore(opt.save,saveBackups[restoreChoice].path,nds->GetNDSSaveLength(),restored,error))
                        {
                            nds->SetNDSSave(restored.data(),(u32)restored.size());
                            Host::SaveData=restored;Host::SaveIsDirty=false;
#ifdef __vita__
                            if (ahead) emuThread.Wait();
                            aheadCount = 0;
                            aheadHead = 0;
                            aheadRendered = false;
                            for (int i = 0; i < 3; i++) aheadJobs[i].valid = false;
                            audioStretch.Reset();
                            nextTick = SDL_GetPerformanceCounter();
#endif
                            resetGame();say("SAVE RESTORED - PREVIOUS SAVE KEPT");
                            menu.open=false;swallowMenuButtons=true;
                        }
                        else say(error);
                    }
                }
                hit=-1;break;
            case M_LOAD_CONFIRM:
                loadFromSlot=-1;loadQuickNow();menu.open=false;swallowMenuButtons=true;hit=-1;break;
            case M_BOTHVER:
                // (Achievements are not followed while it is on, as with a cheat: the other
                // version's Pokemon are for the other version's players.)
                exclusives.on = cfg.bothVersions = !exclusives.on;
                Achievements::SetCheats(cheats.On() > 0 || exclusives.on);
                break;
            case M_EXTRAS:goPage(PAGE_EXTRAS,M_EXTRA0);hit=-1;break;
            case M_QUICK_ACTIONS:goPage(PAGE_QUICK_ACTIONS,M_OPEN_PC);hit=-1;break;
            case M_OPEN_PC:
                pokeActionJob=pokeActions.OpenPc();
                say(pokeActionJob?"OPENING PC":"PC UNAVAILABLE - CLOSE MENUS OR LEAVE THIS SCENE");
                if(pokeActionJob){menu.open=false;swallowMenuButtons=true;hit=-1;}
                break;
            case M_NUZLOCKE:goPage(PAGE_NUZLOCKE,M_RUN_ENABLED);hit=-1;break;
            case M_RUN_ENABLED:nuzlockeWriteFailed=!nuzlocke.SetEnabled(!nuzlocke.Enabled());break;
            case M_RUN_RESET:goPage(PAGE_RUN_CONFIRM,M_BACK);hit=-1;break;
            case M_RUN_RESET_CONFIRM:nuzlockeWriteFailed=!nuzlocke.Reset();goPage(PAGE_NUZLOCKE,M_RUN_ENABLED);hit=-1;break;
            case M_COMPANION_OVERLAY:cfg.companionOverlay=!cfg.companionOverlay;cfg.Save(opt.config);readCompanion();break;
            case M_PARTY_HUD:cfg.partyHud=!cfg.partyHud;cfg.Save(opt.config);readCompanion();break;
            case M_STATUS_BAR:cfg.statusBar=!cfg.statusBar;cfg.Save(opt.config);readCompanion();break;
            case M_SCREEN_FILTER:cfg.screenFilter=(cfg.screenFilter+(dir<0?2:1))%3;cfg.Save(opt.config);break;
            case M_PLAYBACK:goPage(PAGE_PLAYBACK,M_FAST_SPEED);hit=-1;break;
            case M_FAST_BUTTON:
                cfg.fastButtonToggle = !cfg.fastButtonToggle; cfg.Save(opt.config); fastButton.Block(); break;
            case M_FAST_SPEED:
            {
#ifdef __vita__
                static const int speeds[]={2,3,4};int i=0;while(i<2&&speeds[i]<cfg.fastSpeed)i++;
                cfg.fastSpeed=speeds[(i+(dir<0?2:1))%3];cfg.Save(opt.config);break;
#else
                static const int speeds[]={2,3,4,8};int i=0;while(i<3&&speeds[i]<cfg.fastSpeed)i++;
                cfg.fastSpeed=speeds[(i+(dir<0?3:1))%4];cfg.Save(opt.config);break;
#endif
            }
            case M_SMART_FAST:cfg.smartFast=!cfg.smartFast;cfg.Save(opt.config);break;
            case M_SLOW_MOTION:cfg.slowDivisor=dir<0?(cfg.slowDivisor==1?4:cfg.slowDivisor==4?2:1):(cfg.slowDivisor==1?2:cfg.slowDivisor==2?4:1);cfg.Save(opt.config);break;
            case M_TURBO_A:cfg.turboA=!cfg.turboA;cfg.Save(opt.config);break;
            case M_REWIND_MB:
                cfg.rewindMb=dir<0?(cfg.rewindMb==0?128:cfg.rewindMb==128?64:0):(cfg.rewindMb==0?64:cfg.rewindMb==64?128:0);
                rewindHistory.Limit((size_t)cfg.rewindMb*1024*1024);cfg.Save(opt.config);break;
            case M_REWIND:
            {
                auto bytes=rewindHistory.Pop();
                if(!bytes.empty())
                {
                    std::vector<u8> keep;
                    if(const u8* cur=nds->GetNDSSave();cur&&nds->GetNDSSaveLength())keep.assign(cur,cur+nds->GetNDSSaveLength());
                    Savestate state(bytes.data(),(u32)bytes.size(),false);
                    bool restored=!state.Error&&nds->DoSavestate(&state)&&!state.Error;
                    if(!keep.empty())nds->SetNDSSave(keep.data(),(u32)keep.size());
                    if(restored){rc_reset();pk_nds_call_reset();Achievements::Reset();SetClock(*nds,false);say("REWOUND TO PREVIOUS SNAPSHOT");}
                    else say("REWIND FAILED");
                    menu.open=false;swallowMenuButtons=true;hit=-1;
                }
                break;
            }
            case M_HUB_SAVE: goPage(PAGE_HUB_SAVE, M_SLOT0); hit = -1; break; // (on slot 1)
            case M_HUB_LOAD: goPage(PAGE_HUB_LOAD, M_SLOT0); hit = -1; break;
            case M_HUB_CHEATS: goPage(PAGE_HUB_CHEATS, M_CHEATS); hit = -1; break;
            case M_HUB_FAST: goPage(PAGE_PLAYBACK, M_FAST); hit = -1; break;
            case M_HUB_SETTINGS: goPage(PAGE_HUB_SETTINGS, M_DISPLAY); hit = -1; break;
            case M_HUB_QUIT: confirmReset = false; goPage(PAGE_QUIT_CONFIRM, M_BACK); hit = -1; break; // (straight to "are you sure?")
            case M_STATES:goPage(PAGE_STATES,M_SLOT0);hit=-1;break;
            case M_SLOT_SAVE:
                saveAt(StateSlots::Path(quickState,stateSlot));
                if(menuPage==PAGE_SLOT_REPLACE){goPage(PAGE_HUB_SAVE,M_SLOT0+stateSlot);hit=-1;}
                break;
            case M_SLOT_LOAD:pendingState=StateSlots::Path(quickState,stateSlot);goPage(PAGE_LOAD_CONFIRM,M_BACK);hit=-1;break;
            case M_SLOT_PREVIOUS:pendingState=StateSlots::Path(quickState,stateSlot)+".previous";goPage(PAGE_LOAD_CONFIRM,M_BACK);hit=-1;break;
            case M_UNDO_LOAD:pendingState=undoLoadState;loadFromSlot=-1;goPage(PAGE_LOAD_CONFIRM,M_BACK);hit=-1;break;
            case M_COMPANION:
                readCompanion(true);goPage(PAGE_COMPANION,M_CPARTY);hit=-1;break;
            case M_CPARTY:goPage(PAGE_CPARTY,-1);hit=-1;break;
            case M_CBAG:companionReferenceReturn=false;goPage(PAGE_CBAG,M_CPOCKET);hit=-1;break;
            case M_CDEX:companionReferenceReturn=false;goPage(PAGE_CDEX,M_CDEX_FILTER);hit=-1;break;
            case M_CGUIDE:goPage(PAGE_CGUIDE,-1);hit=-1;break;
            case M_CGUIDE_REVEAL:companionGuideReveal=!companionGuideReveal;break;
            case M_CBATTLE:goPage(PAGE_CBATTLE,M_BACK);hit=-1;break;
            case M_CLOCATION:goPage(PAGE_CLOCATION,M_BACK);hit=-1;break;
            case M_CMAP:goPage(PAGE_CMAP,M_BACK);hit=-1;break;
            case M_CENCOUNTERS:goPage(PAGE_CENCOUNTERS,-1);hit=-1;break;
            case M_CPOCKET:
            {
                // (Pockets only, round in both directions: the cards show them all at once.)
                const int count=(int)companionProfile.pockets.size();
                if(count>0)companionPocket=((std::max(companionPocket,0)+(dir<0?-1:1))%count+count)%count;
                break;
            }
            case M_CDEX_FILTER:companionDexFilter=(companionDexFilter+(dir<0?2:1))%3;break;
            case M_SECOND_SCREEN:
                secondDisplay.SetMode((DsDisplayState::Mode(secondDisplay.State()) + (dir < 0 ? 4 : 1)) % 5);
                break;
            case M_MATCHUPS:
                goPage(PAGE_MATCHUPS, M_TYPE1);
                hit = -1;
                break;
            case M_TYPE1:
                companionType1 = CompanionTypes::Cycle(companionType1, dir);
                break;
            case M_TYPE2:
                companionType2 = CompanionTypes::Cycle(companionType2, dir, true);
                break;
            case M_CHEATS:
                cheatWhere = -2;
                goPage(PAGE_CHEATS, -1);
                hit = -1;
                break;
            case M_RA:
#ifdef __vita__
                if (cfg.ra.on && !opt.rom.empty())
                    Achievements::SetGameFileAsync(nds.get(), opt.rom);
#endif
                goPage(PAGE_RA, -1);
                hit = -1;
                break;
            case M_RA_ON:
                // (WIDE MAP LOADING follows at the next start: the console is made with it.)
                Achievements::SetOn(!cfg.ra.on);
#ifdef __vita__
                if (cfg.ra.on && !opt.rom.empty())
                    Achievements::SetGameFileAsync(nds.get(), opt.rom);
#endif
                if (bw2map.Supported() && cfg.wideMap) say(cfg.ra.on ? "WIDE MAP LOADING OFF FROM THE NEXT START" : "WIDE MAP LOADING BACK FROM THE NEXT START");
                break;
            case M_RA_LIST:
                achList = Achievements::List();
                goPage(PAGE_RA_LIST, -1);
                hit = -1;
                break;
            case M_RA_LOGIN:
                if (Achievements::LoggedIn()) Achievements::Logout();
                else
                {
                    raTyping = 1;
                    raTyped.clear();
                    keyLayer = 1; // (small letters first)
                    StartTyping("RetroAchievements user name");
                    goPage(PAGE_RA, M_KEY0 + 16);
                    hit = -1;
                }
                break;
            case M_RA_CANCEL:
                raTyping = 0;
                raTyped.clear();
                SDL_StopTextInput();
                break;
            case M_DISPLAY:
                goPage(PAGE_DISPLAY, -1);
                hit = -1;
                break;
            case M_SOUND:
                goPage(PAGE_SOUND, -1);
                hit = -1;
                break;
            case M_GRAPHICS:
                goPage(PAGE_GRAPHICS, -1);
                hit = -1;
                break;
            case M_CONTROLMENU:
                goPage(PAGE_CONTROLS, -1);
                hit = -1;
                break;
            case M_BACK:
                if(menuPage>=PAGE_HUB_SAVE&&menuPage<=PAGE_HUB_QUIT)
                {
                    const int tileId=menuPage==PAGE_HUB_SAVE?M_HUB_SAVE:menuPage==PAGE_HUB_LOAD?M_HUB_LOAD:menuPage==PAGE_HUB_CHEATS?M_HUB_CHEATS:menuPage==PAGE_HUB_SETTINGS?M_HUB_SETTINGS:M_HUB_QUIT;
                    hubPage=-1;goPage(PAGE_MAIN,tileId);hit=-1;break;
                }
                if(menuPage==PAGE_QUIT_CONFIRM){if(confirmReset)goPage(PAGE_PLAYBACK,M_RESET);else goPage(PAGE_MAIN,M_HUB_QUIT);hit=-1;break;}
                if(menuPage==PAGE_MATCHUPS){goPage(PAGE_COMPANION,M_MATCHUPS);hit=-1;break;}
                if(menuPage==PAGE_CMAP){goPage(PAGE_CLOCATION,M_CMAP);hit=-1;break;}
                if(menuPage==PAGE_CENCOUNTERS){goPage(PAGE_CLOCATION,M_CENCOUNTERS);hit=-1;break;}
                if(menuPage==PAGE_RSEARCH){SDL_StopTextInput();goPage(PAGE_REFERENCE,M_REFERENCE_QUERY);hit=-1;break;}
                if(menuPage==PAGE_REFERENCE){goPage(PAGE_COMPANION,M_REFERENCE);hit=-1;break;}
                if(menuPage==PAGE_RDETAIL || (companionReferenceReturn&&(menuPage==PAGE_CITEM||menuPage==PAGE_CDEXDETAIL))){companionReferenceReturn=false;goPage(PAGE_REFERENCE,M_RRESULT0+companionReferenceId);hit=-1;break;}
                if(menuPage==PAGE_EXTRAS){goPage(PAGE_MAIN,M_EXTRAS);hit=-1;break;}
                if(menuPage==PAGE_QUICK_ACTIONS){goPage(PAGE_MAIN,M_QUICK_ACTIONS);hit=-1;break;}
                if(menuPage==PAGE_RUN_CONFIRM){goPage(PAGE_NUZLOCKE,M_RUN_RESET);hit=-1;break;}
                if(menuPage==PAGE_NUZLOCKE){goPage(PAGE_COMPANION,M_NUZLOCKE);hit=-1;break;}
                if(menuPage==PAGE_CGUIDEENTRY){goPage(PAGE_CGUIDE,M_GUIDE0+companionGuideChoice);hit=-1;break;}
                if(menuPage==PAGE_CGUIDE){goPage(PAGE_COMPANION,M_CGUIDE);hit=-1;break;}
                if(menuPage==PAGE_CBATTLE){goPage(PAGE_COMPANION,M_CBATTLE);hit=-1;break;}
                if(menuPage==PAGE_PLAYBACK){goPage(PAGE_MAIN,M_PLAYBACK);hit=-1;break;}
                if(menuPage==PAGE_SLOT){goPage(PAGE_STATES,M_SLOT0+stateSlot);hit=-1;break;}
                if(menuPage==PAGE_STATES){goPage(PAGE_MAIN,M_STATES);hit=-1;break;}
                if(menuPage==PAGE_CITEM){goPage(PAGE_CBAG,M_CITEM0+companionItem);hit=-1;break;}
                if(menuPage==PAGE_CMON){goPage(PAGE_CPARTY,M_CPARTY0+companionMon);hit=-1;break;}
                if(menuPage==PAGE_CDEXDETAIL){goPage(PAGE_CDEX,M_CDEX0+companionSpecies);hit=-1;break;}
                if(menuPage>PAGE_COMPANION&&menuPage<=PAGE_CLOCATION)
                {int selected=menuPage==PAGE_CPARTY?M_CPARTY:menuPage==PAGE_CBAG?M_CBAG:menuPage==PAGE_CDEX?M_CDEX:M_CLOCATION;goPage(PAGE_COMPANION,selected);hit=-1;break;}
                if(menuPage==PAGE_COMPANION){goPage(PAGE_MAIN,M_COMPANION);hit=-1;break;}
                if(menuPage == PAGE_CSEARCH) {SDL_StopTextInput();goPage(PAGE_CHEATS,M_CSEARCH);hit=-1;break;}
                if(menuPage == PAGE_CDETAIL) {goPage(PAGE_CHEATS,M_CHEAT0+cheatDetail);hit=-1;break;}
                if(menuPage == PAGE_CINFO) {goPage(PAGE_CHEATS,M_CINFO);hit=-1;break;}
                if(menuPage == PAGE_RESTORE_CONFIRM) {goPage(PAGE_BACKUPS,M_BACKUP0+restoreChoice);hit=-1;break;}
                if(menuPage == PAGE_SLOT_REPLACE){goPage(PAGE_HUB_SAVE,M_SLOT0+stateSlot);hit=-1;break;}
                if(menuPage == PAGE_LOAD_CONFIRM && loadFromSlot >= 0){const int slot=loadFromSlot;loadFromSlot=-1;goPage(PAGE_HUB_LOAD,M_SLOT0+slot);hit=-1;break;}
                if(menuPage == PAGE_BACKUPS || menuPage == PAGE_LOAD_CONFIRM)
                {goPage(PAGE_MAIN,menuPage == PAGE_BACKUPS ? M_BACKUPS : M_LOADSTATE);hit=-1;break;} // (M_LOADSTATE: LOAD's page)
                if(menuPage == PAGE_CHEATS && cheatWhere == -4)
                {cheatWhere=-2;goPage(PAGE_CHEATS,M_CSEARCH);hit=-1;break;}
                // A folder's codes (or ON NOW) go back to the folders. The folder list goes back
                // to the pause menu, as the other pages do.
                if (menuPage == PAGE_CHEATS && cheatBrowse() && cheatWhere != -2)
                {
                    const int backId = cheatWhere == -3 ? M_CHEAT_ON : M_CFOLDER0 + cheatWhere;
                    cheatWhere = -2;
                    goPage(PAGE_CHEATS, backId);
                    hit = -1;
                    break;
                }
                if (menuPage == PAGE_RA_DETAIL)
                {
                    goPage(PAGE_RA_LIST, M_ACH0 + achDetail);
                    hit = -1;
                    break;
                }
                if (menuPage == PAGE_RA_LIST)
                {
                    goPage(PAGE_RA, M_RA_LIST);
                    hit = -1;
                    break;
                }
                if (backTo < 0)
                    backTo = menuPage == PAGE_DISPLAY ? M_DISPLAY : menuPage == PAGE_SOUND ? M_SOUND : menuPage == PAGE_GRAPHICS ? M_GRAPHICS
                           : menuPage == PAGE_MATCHUPS ? M_MATCHUPS : menuPage == PAGE_CHEATS ? M_CHEATS : menuPage == PAGE_RA ? M_RA : M_CONTROLMENU;
                goPage(PAGE_MAIN, backTo);
                hit = -1;
                break;
            case M_RESUME:
                menu.open = false;
                swallowMenuButtons = true;
                break;
#ifndef __SWITCH__
            case M_LAYOUT:
                setLayoutChoice(layoutChoice() + (dir < 0 ? -1 : 1));
                break;
            case M_LARGE:
                focus.mode = (focus.mode + (dir < 0 ? 2 : 1)) % 3;
                focus.manualFlip = false;
                break;
#endif
            case M_ASPECT:
                cfg.aspect = (cfg.aspect + (dir < 0 ? 4 : 1)) % 5;
                break;
            case M_BATTLEBUTTONS:
                if (pt.on) break; // (Platinum's buttons stand beside the message box, as SoulSilver's.)
                if (funcWatchOn && bw1.on) cfg.battleButtons = (cfg.battleButtons + (dir < 0 ? 2 : 1)) % 3;
                else if (funcWatchOn) cfg.battleButtons = cfg.battleButtons == 2 ? 0 : 2; // CORNER, PANEL
                bw1.battleButtons = cfg.battleButtons;
                break;
            case M_FPS60:
                cfg.fps60 = !cfg.fps60;
                nds->GPU.GPU3D.InterpolationEnabled = cfg.fps60;
                break;
#if !defined(__SWITCH__) && !defined(SSR_PHONE) && !defined(__vita__)
            case M_FULLSCREEN:
                cfg.fullscreen = !cfg.fullscreen;
                if (window)
                {
                    SDL_SetWindowFullscreen(window, cfg.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                    SDL_ShowCursor(cfg.fullscreen ? SDL_DISABLE : SDL_ENABLE);
                }
                break;
#endif
            case M_SMOOTH:
                cfg.smooth = !cfg.smooth;
                applySmooth();
                break;
            case M_WIDE:
                cfg.wide = !cfg.wide;
                break;
            case M_WIDEMAP:
                if (bw2map.Supported()) cfg.wideMap = !cfg.wideMap;
                break;
            case M_WIDELINES:
                cfg.wideLines = detailLines[(detailIndex() + (dir < 0 ? detailCount - 1 : 1)) % detailCount];
                // A manual choice takes effect directly; an older automatic reduction must
                // not silently keep the picture below the resolution the player just chose.
                cfg.autoDetail = false;
                break;
            case M_AUTODETAIL:
                cfg.autoDetail = !cfg.autoDetail;
                break;
#if SSR_MENU_GPU3D
            case M_GPU3D:
                // (between frames: the emulation thread is idle here)
                cfg.gpu3d = !cfg.gpu3d;
                ApplyRenderer3D(*nds, cfg.gpu3d);
                if (cfg.gpu3d && !UseGpu3D) say("NOT AVAILABLE: SEE GAME.LOG");
                break;
#endif
#if SSR_WORLD_ON_GPU && !defined(__SWITCH__)
            case M_WIDEGPU:
                // (between frames: the emulation thread is idle here)
                cfg.wideGpu = !cfg.wideGpu;
                melonDS::WideWait();
                if (cfg.wideGpu)
                {
                    if (!melonDS::WideGpuCurrent && !StartWideGpu()) say("NOT AVAILABLE: SEE GAME.LOG");
                    else if (cfg.ds3dGpu && DSPictureOnGpu(opt.headless)) ApplyDSGpu(*nds, true);
                }
                else
                {
                    ApplyDSGpu(*nds, false);
                    melonDS::WideGpuStop();
                    if (!WideGpuMarker.empty()) remove(WideGpuMarker.c_str());
                    fprintf(stderr, "[widegpu] off: the processor draws the widescreen world\n");
                }
                break;
#endif
            case M_SHOWFPS:
                cfg.showFps = !cfg.showFps;
                break;
#ifndef __SWITCH__
            case M_BUTTONS:
                cfg.byLabel = !cfg.byLabel;
#ifdef __vita__
                VitaPlatform::SetButtonPromptsByLabel(cfg.byLabel);
#endif
                break;
#endif
#if !defined(__SWITCH__) && !defined(SSR_PHONE)
            case M_PADTOUCH:
                cfg.padTouch = !cfg.padTouch;
                break;
#endif
#if SSR_MENU_EMULATION
            case M_EMULATION:
                // FAST JIT, JIT, INTERPRETER, and round again.
                if (cfg.jit && cfg.fastMem) cfg.fastMem = false;
                else if (cfg.jit) cfg.jit = false;
                else cfg.jit = cfg.fastMem = true;
                cfg.Save(opt.config);
                say("APPLIES THE NEXT TIME THE GAME STARTS");
                break;
#endif
            case M_TOUCHLAYOUT:
                say(touchPad.EditLayout(renderer, touchLayoutPath) ? "TOUCH LAYOUT SAVED" : "TOUCH LAYOUT UNCHANGED");
                mouseDown = false;
                touchMenuHeld = prevTouchMenu = false;
                navHoldOff = true;
                break;
            case M_LANGUAGE:
            {
                cfg.listLang = UiLang::NextChoice(dir);
                UiLang::Set(cfg.listLang);
                break;
            }
            case M_SHORTCUTS:
                capturing = -1;
                ctlKeyboard = ctlHasKeyboard && pads.Empty() && !touchPadUsed;
                goPage(PAGE_KEYS, -1);
                for (size_t r = 0; r < keyRole.size(); r++)
                    if (keyRole[r] == Controls::FAST) { menu.selected = (int)r; break; } // (on FAST FORWARD)
                hit = -1;
                break;
            case M_CONTROLS:
                capturing = -1;
                // (The keyboard's keys shown first when no controller is connected.)
                ctlKeyboard = ctlHasKeyboard && pads.Empty() && !touchPadUsed;
                goPage(PAGE_KEYS, -1);
                for (size_t r = 0; r < keyRole.size(); r++)
                    if (keyRole[r] == 0) { menu.selected = (int)r; break; } // (on A)
                hit = -1; // (the page is built: not again below)
                break;
            case M_STARTBTN:
                cfg.startMenu = !cfg.startMenu;
                break;
            case M_FAST:
                fastLock = !fastLock;
                cfg.fastLock = fastLock;
                cfg.Save(opt.config);
                break;
            case M_VOLUME:
                // (Left goes down, right and A up; past 100 it comes round to OFF, and back. A
                // tap on the bar sets it to the block tapped.)
                if (sliderTap >= 0) cfg.volume = sliderTap * 10;
                else cfg.volume = (cfg.volume + (dir < 0 ? 100 : 10)) % 110;
                sliderTap = -1;
                break;
            case M_MUSIC:
            case M_EFFECTS:
            {
                int& v = id == M_MUSIC ? cfg.music : cfg.effects;
                if (sliderTap >= 0) v = sliderTap * 10;
                else v = (v + (dir < 0 ? 100 : 10)) % 110;
                sliderTap = -1;
                gameMusic.Music = cfg.music;
                gameMusic.Effects = cfg.effects;
                break;
            }
            case M_MUSICQUIET:
                cfg.musicQuiet = !cfg.musicQuiet;
                break;
            case M_SONGNAMES:
                NowPlaying::OpenSettings();
                break;
            case M_FFMUTE:
                cfg.ffMute = !cfg.ffMute;
                break;
#if !defined(__SWITCH__) && !defined(SSR_PHONE) && !defined(__vita__)
            case M_FFLOWRES:
                cfg.ffLowRes = !cfg.ffLowRes;
                break;
#endif
            case M_SAVESTATE:
                saveQuick();
                menu.open = false;
                swallowMenuButtons = true;
                break;
            case M_LOADSTATE:
                loadQuick();hit=-1;break;
            case M_QUIT:
            case M_RESET:
                confirmReset = id == M_RESET;
                goPage(PAGE_QUIT_CONFIRM, M_BACK);
                hit = -1;
                break;
            case M_RESET_YES:
#ifdef __vita__
                if (ahead) emuThread.Wait();
                aheadCount = 0;
                aheadHead = 0;
                aheadRendered = false;
                for (int i = 0; i < 3; i++) aheadJobs[i].valid = false;
                audioStretch.Reset();
                nextTick = SDL_GetPerformanceCounter();
#endif
                resetGame();
                say("GAME RESET");
                menu.open = false;
                swallowMenuButtons = true;
                break;
            case M_QUIT_YES:
#ifdef __SWITCH__
                // A game chosen from the game list goes back to the list (the program starts
                // again once this one has saved and closed); + there goes to the Homebrew Menu.
                if (SwitchPlatform::CanChangeGame()) SwitchPlatform::ChangeGame();
#endif
#ifdef SSR_PC_LAUNCHER
                // (The PC's all-games program likewise: QUIT goes back to its game list.)
                if (PcLauncher::CanChangeGame()) PcLauncher::ChangeGame();
#endif
                running = false;
                break;
            default:
                break;
            }
            if (hit >= 0) buildMenu();
        }

        bool anyHeld = false;
        for (int i = 0; i < PAD_COUNT; i++) anyHeld |= ps.btn[i];
        anyHeld |= kbKeysHeld != 0;
        if (swallowMenuButtons && !anyHeld) swallowMenuButtons = false;

        // RETROACHIEVEMENTS: the server's answers and what it has to say (one message at a time),
        // and its page kept up to date while it is open.
        Achievements::Pump(menu.open);
        {
            std::string m;
            if (frame >= toastUntil && Achievements::PopMessage(m)) say(m);
        }
        // Settings written as soon as one changes (looked at twice a second), not only when the game
        // is closed properly: they stay as set even if the app is closed from the system (a phone's
        // app switcher, the Switch's HOME) or stops. The screen layout as shown counts, as at exit.
        if (frame % 30 == 0 && !opt.headless)
        {
            if (!singleScreenRom) cfg.layout = LayoutName(layout.mode);
            cfg.focusMode = focus.mode;
            std::ostringstream text;
            cfg.Write(text);
            if (text.str() != savedSettings) { cfg.Save(opt.config); savedSettings = text.str(); }
        }
        {
            static unsigned raStateSeen = 0;
            const unsigned raCur = Achievements::StateVersion();
            if (menu.open && (menuPage == PAGE_RA || menuPage == PAGE_RA_LIST || menuPage == PAGE_RA_DETAIL) && !raTyping &&
                (raCur != raStateSeen || (Achievements::Busy() && frame % 20 == 0)))
            {
                raStateSeen = raCur;
                buildMenu();
                menuEvents++;
            }
        }
        {
            // (ACHIEVEMENTS: a badge come from the server since the page was made: made again, with it.)
            static unsigned badgesSeen = 0;
#ifdef __vita__
            static int lastAchSel = -1;
            if (menu.open && menuPage == PAGE_RA_LIST && menu.selected != lastAchSel)
            {
                lastAchSel = menu.selected;
                const int lo = std::max(0, menu.selected - 4);
                const int hi = std::min((int)menuIds.size() - 1, menu.selected + 8);
                std::vector<uint32_t> tmp; int tw = 0, th = 0;
                for (int ri = lo; ri <= hi; ri++)
                {
                    const int mid = menuIds[ri];
                    if (mid >= M_ACH0 && mid - M_ACH0 < (int)achList.size())
                    {
                        const auto& row = achList[mid - M_ACH0];
                        Achievements::Badge(row.badge, !row.unlocked, tmp, tw, th, true);
                    }
                }
            }
            if (!menu.open || menuPage != PAGE_RA_LIST) lastAchSel = -1;
            if (menu.open && (menuPage == PAGE_RA_LIST || menuPage == PAGE_RA_DETAIL) && Achievements::BadgeVersion() != badgesSeen && frame % 20 == 0)
#else
            if (menu.open && (menuPage == PAGE_RA_LIST || menuPage == PAGE_RA_DETAIL) && Achievements::BadgeVersion() != badgesSeen && frame % 10 == 0)
#endif
            {
                badgesSeen = Achievements::BadgeVersion();
                buildMenu();
                menuEvents++;
            }
        }

        const uint64_t secondScreenState = secondDisplay.State();
        const bool panelDown=DsDisplayState::Mode(secondScreenState)==4 && (secondScreenState&DsDisplayState::Ready) && (secondScreenState&(1ULL<<24));
        if(panelDown&&!companionFingerDown)
        {
            // (A tab of the second screen's Companion Window tapped: that tab.)
            int x=secondScreenState&4095,y=(secondScreenState>>12)&4095;
            for(int i=0;i<6;i++)
                if(x>=secondTabRects[i][0]&&x<secondTabRects[i][0]+secondTabRects[i][2]&&y>=secondTabRects[i][1]&&y<secondTabRects[i][1]+secondTabRects[i][3])
                {liveTab=i;liveTabBeforeBattle=-1;}
        }
        companionFingerDown=panelDown;
#ifdef __vita__
        const bool vitaFastCombo = ps.btn[PAD_LB] && ps.btn[PAD_RB];
        const bool fastDown = kbFast || ps.rt > 0.5f || vitaFastCombo;
#else
        const bool fastDown = kbFast || ps.rt > 0.5f;
#endif
        if (fastButton.Update(cfg.fastButtonToggle, fastDown, fastInputFocused && !menu.open && !swallowMenuButtons, fastLock))
        {
            cfg.fastLock = fastLock;
            cfg.Save(opt.config);
        }
        const bool fastRequested = fastButton.Requested(cfg.fastButtonToggle, fastDown, fastLock);
        bool paused = menu.open || (!fastRequested && cfg.slowDivisor>1 && frame%cfg.slowDivisor!=0);
#ifdef __vita__
        VitaDiag::paused.store(paused ? 1u : 0u, std::memory_order_relaxed);
#endif
        static bool prevMenuOpen = false;
        if (menu.open != prevMenuOpen)
        {
            if (menu.open)
            {
                overlayTexFresh = true;
                menu.tilesLastSelected = -1;
            }
            else
            {
#ifdef __vita__
                audioStretch.Reset();
                if (audio) clearAudio();
                nextTick = SDL_GetPerformanceCounter();
#endif
            }
            prevMenuOpen = menu.open;
        }
        int speed = 1;
        ffRefreshes = 1;
        if (!paused && !swallowMenuButtons)
        {
#ifndef __vita__
            if (saveEdge) saveQuick();
            if (loadEdge) loadQuick();
#endif
            PadState toGame = ps;
#ifdef __vita__
            if (vitaFastCombo) { toGame.btn[PAD_LB] = false; toGame.btn[PAD_RB] = false; }
#endif
            if (cfg.startMenu && ctrlStart) toGame.btn[PAD_START] = touchStart; // (START is the menu's)
            keys |= PadKeys(toGame, cfg.byLabel);
            // Only presses made while the command strip is up count; anything done in the bag or
            // party screens must not move it afterwards, and its next showing starts from the ROM.
            const bool stripUp = singleScreenFlag && (singleScreenFlag[1] == 1 || singleScreenFlag[1] == 2);
            if (!stripUp) { stripNav.clear(); stripPubSel = -1; }
            // The Pokeathlon is played only by touch: there the stick touch cursor is on whatever
            // the setting says (for a controller with no mouse or touch screen). The setting itself
            // is not changed, so it is back as it was once the course ends.
            const bool padTouchNow = cfg.padTouch || athlonNow || touchOnlyNow;
            const bool companionVisible = (cfg.companionOverlay && companionSnapshot.ready) ||
                (DsDisplayState::Mode(secondScreenState) == 4 && (secondScreenState & DsDisplayState::Ready));
            if (companionVisible && pressed(PAD_LS))
                CompanionTabs::Next(liveTab, liveTabBeforeBattle);
            // (SWAP SCREENS given a button of its own in CONTROLS works without the touch cursor.)
            if (!padTouchNow && cfg.controls.pad[Controls::SWAP] >= 0 && pressed(PAD_RS)) focus.manualFlip = !focus.manualFlip;
            if (padTouchNow)
            {
                if (pressed(PAD_RS)) focus.manualFlip = !focus.manualFlip;
#ifndef __SWITCH__
                // (Not on the Switch: a left stick pressed while walking would change the view.)
                if (!companionVisible && pressed(PAD_LS)) layout = LayoutNext(layout);
#endif
                if (fabsf(ps.rx) > 0.2f) curDX += ps.rx;
                if (fabsf(ps.ry) > 0.2f) curDY += ps.ry;
                if (ps.lt > 0.3f) curPress = true;
            }
        }
        // Fast forward (4x) while the right trigger (ZR on the Switch) or Left Shift is held, or
        // locked on from the menu.
        // Fast forward runs several frames at once and shows the last, up to 4. As many as fit
        // in about 33 ms by the last time's measure (ffFrameMs): where the emulation itself is
        // the limit (the Switch, 10 ms or more a frame) running 4 at once is no faster than 3, it
        // only shows fewer of them.
        if (!paused && fastRequested && (!cfg.smartFast || ((pokeActions.Flags() & PK_NDS_FIELD_SCREEN) && !(pokeActions.Flags() & (PK_NDS_FIELD_LOCKED|PK_NDS_FIELD_TEXT))) || ((pokeActions.Flags() & PK_NDS_FIELD_BATTLE) && !(pokeActions.Flags() & PK_NDS_FIELD_BATTLE_INPUT)) || (!pokeActions.Supported() && (ffInBattle || lastFieldForSpeed))))
        {
            speed = ffFrameMs > 0 && !opt.headless ? std::clamp((int)(33.3 / ffFrameMs), 2, cfg.fastSpeed) : cfg.fastSpeed; // (tests: always 4)
            // Where two frames or more fit in one refresh of the screen with the picture's own
            // work (about 3 ms), and that is no slower than the above over two refreshes, that
            // many: a picture every refresh. (A Pixel 9 Pro at 4x ran four frames in a little
            // under or over two refreshes by turns: 33 to 48 pictures a second, unevenly.) The
            // number in use is kept until it clearly no longer fits, or one more clearly does,
            // so that it does not flicker between two.
            static int oneRefresh = 0;
            if (ffShownMs > 0 && ffHiddenMs > 0 && !opt.headless)
            {
                const double room = paceTime * 1000 - 3.0;
                auto fits = [&](int n, double slack) { return n >= 2 && n <= cfg.fastSpeed && (ffShownMs + (n - 1) * ffHiddenMs) * slack <= room; };
                if (!fits(oneRefresh, 0.95)) oneRefresh = 0;
                for (int n = cfg.fastSpeed; n > oneRefresh && n >= 2; n--)
                    if (fits(n, 1.1)) { oneRefresh = n; break; }
                if (oneRefresh * 2 >= speed) speed = oneRefresh;
                // Otherwise the pictures are shown a whole number of refreshes apart, as many as
                // their frames take. Shown as each was ready, pictures 25 ms apart reached a
                // 60 Hz screen 17 and 33 ms apart by turns, which is the judder in the
                // fast forward report. (Kept as the number in use, as above.)
                static int refreshes = 1;
                if (speed != oneRefresh)
                {
                    const double need = (ffShownMs + (speed - 1) * ffHiddenMs + 3.0) / (paceTime * 1000);
                    if (need > refreshes) refreshes = (int)std::ceil(need);
                    else if (need * 1.1 < refreshes - 1) refreshes = std::max(1, (int)std::ceil(need * 1.1));
                    ffRefreshes = refreshes = std::clamp(refreshes, 1, 4);
                }
                else refreshes = 1;
            }
        }
        // A direction just pressed runs at normal speed for its first quarter of a second. The
        // games repeat a held direction in menus after a few frames: at 4x a quick tap lasted
        // long enough to move the cursor two or three times (shops, the elevator, the Bag).
        // A tap now moves it once; held longer (walking, scrolling), fast forward carries on.
        {
            constexpr uint32_t dirMask = (1u << KEY_RIGHT) | (1u << KEY_LEFT) | (1u << KEY_UP) | (1u << KEY_DOWN);
            static uint32_t prevDirs = 0, dirSince = 0;
            const uint32_t dirs = keys & dirMask;
            // (Headless tests run as fast as they can: there, a frame counts as 1/60 s.)
            const uint32_t now = opt.headless ? (uint32_t)(frame * 50 / 3) : SDL_GetTicks();
            if (dirs & ~prevDirs) dirSince = now;
            prevDirs = dirs;
            // (Walking in the overworld with nothing open: the games do not repeat a direction there,
            // so fast forward stays on. Menus, text boxes, battles and games without field detection keep the rule.)
            const bool freeWalk = pokeActions.Supported() && (pokeActions.Flags() & PK_NDS_FIELD_SCREEN) &&
                                  !(pokeActions.Flags() & (PK_NDS_FIELD_LOCKED | PK_NDS_FIELD_TEXT | PK_NDS_FIELD_MENU));
            // (FAST FORWARD turned on in the menu stays on whatever is pressed (#111): the quarter second is for
            // fast forward held on its button, where a quick tap in a menu would otherwise move two or three places.)
            if (speed > 1 && dirs && !freeWalk && !fastLock && now - dirSince < 250) speed = 1;
            if (speed == 1) ffRefreshes = 1;
        }
        prevPad = ps;

        // A decompilation build with SINGLE_SCREEN puts everything on the engine of the touch
        // screen. It carries a tag, searched for in main memory once the game has unpacked itself,
        // and a flag next to it that the game sets while a scene needs both screens (the intro).
        if (!singleScreenRom && !opt.layoutGiven && frame % 30 == 15 && frame < 1800)
        {
            static const char tag[] = "SSRECOMP-SINGLE-SCREEN-1";
            const uint8_t* ram = nds->MainRAM;
            const uint8_t* end = ram + nds->MainRAMMask + 1;
            const uint8_t* hit = std::search(ram, end, tag, tag + sizeof(tag) - 1);
            if (hit != end)
            {
                singleScreenRom = true;
                singleScreenFlag = hit + 32; // the build info struct: 32 bytes of tag, then the flag
                preSingleLayout = layout.mode;
                fprintf(stderr, "single-screen build detected\n");
            }
        }
        // The ROM says per scene whether it wants both screens (the intro movie).
        if (singleScreenRom && !opt.layoutGiven)
            layout.mode = *singleScreenFlag ? preSingleLayout : LayoutMode::Merged;
        SDL_Rect rects[2];
        Layout effectiveLayout = layout;
        if (DsDisplayState::Physical(secondScreenState)) effectiveLayout.mode = DsDisplayState::Swapped(secondScreenState) ? LayoutMode::Bottom : LayoutMode::Top;
        LayoutRects(effectiveLayout, outW, outH, rects);
        const bool merged = effectiveLayout.mode == LayoutMode::Merged;
        {
            static const float aspectValue[] = { 0.0f, 16.0f / 9, 16.0f / 10, 3.0f / 2, 4.0f / 3 };
            g_mergedAspect = aspectValue[std::clamp(cfg.aspect, 0, 4)];
        }
        const MergedView view = MergedMakeView(outW, outH);
        // Ultrawide (wider than about 2.2:1: 21:9, 32:9): the world is drawn out to the edges, but
        // the games never showed that far, so scenery can pop in or leave gaps at the far edges.
        // Said once, the first time a game is played that wide.
        // A ROM hack: widescreen is tried on it as on its game, and may show what the hack moved
        // about wrongly. Said each time it starts, for a while.
        static bool hackSaid = false;
        if (opt.romHack && !opt.headless && !hackSaid && frame >= 240)
        {
            hackSaid = true;
            toast = "ROM HACK: GLITCHY SIDES? TRY ASPECT RATIO 4:3";
            toastUntil = frame + 600;
        }
        if (merged && !opt.headless && !cfg.ultraNoticeSeen && frame > 300 && view.width > 2.2f * 192)
        {
            cfg.ultraNoticeSeen = true;
            toast = "ULTRAWIDE: THE FAR EDGES MAY POP IN OR SHOW GAPS";
            toastUntil = frame + 600;
            cfg.Save(opt.config);
        }
        // A single-screen build's visible screen is the touch screen: touches land on it directly.
        auto touchAt = [&](float bx, float by, int& tx, int& ty) {
            if (!singleView()) return MergedTouch(scene, bx, by, tx, ty);
            if (bx < 0 || bx >= 256 || by < 0 || by >= 192) return false;
            tx = (int)bx;
            ty = (int)by;
            return true;
        };
        // Widescreen 3D: on while the overworld is running in the merged view on a wide
        // output. It is drawn at the size of the picture, up to 1440 lines.
        static int wideFrames = 0;
#ifdef __vita__
        const auto sceneGpuAllowed = [&](bool transparentBg) {
            const auto& engine = nds->GPU.GPU2D_A;
            const u32 disp = engine.DispCnt;
            const u16 blend = engine.BlendCnt;
            const bool blend3dOver2d = (((blend >> 6) & 3u) == 1u) &&
                (((blend & 0x0001u) != 0u) && ((blend & 0x3E00u) != 0u) && engine.EVB > 0 && engine.EVA < 16);
            const bool blend2dOver3d = (((blend >> 6) & 3u) == 1u) &&
                (((blend & 0x0100u) != 0u) && ((blend & 0x001Eu) != 0u) && engine.EVB > 0);
            const bool blendBlocked = transparentBg ? (blend3dOver2d || blend2dOver3d) : blend3dOver2d;
            if (((disp >> 16) & 3u) != 1u || (disp & 0x108u) != 0x108u) return false;
            if ((nds->GPU.GPU3D.RenderDispCnt & (1u << 14)) || blendBlocked || (engine.CaptureCnt & (1u << 31))) return false;
            if (transparentBg)
            {
                const u32 clearAlpha = (nds->GPU.GPU3D.RenderClearAttr1 >> 16) & 0x1Fu;
                if (clearAlpha != 0u && clearAlpha != 31u) return false;
                if (disp & 0xE000u)
                {
                    if ((disp & (1u << 13)) && !(engine.WinCnt[0] & 1u)) return false;
                    if ((disp & (1u << 14)) && !(engine.WinCnt[1] & 1u)) return false;
                    if ((disp & (1u << 15)) && !(engine.WinCnt[3] & 1u)) return false;
                    if (!(engine.WinCnt[2] & 1u)) return false;
                }
            }
            return true;
        };
        const bool vitaGlReadyBase = merged && !singleView() && cfg.wide && !opt.noWide && !opt.headless &&
            !opt.lockstep && melonDS::VitaGLWide::IsEnabled();
        // Include WideSkippedLastFrame so generic non-field 3D VitaGL scenes do not oscillate at 30 Hz
        // once WideSkipDSGeom zeros NumPolygons/RenderNumPolygons in GPU3D::VBlank().
        const bool hasActive3dPolys = (((nds->GPU.GPU2D_A.DispCnt >> 16) & 3u) == 1u) &&
            ((nds->GPU.GPU2D_A.DispCnt & 0x108u) == 0x108u) &&
            (nds->GPU.GPU3D.NumPolygons > 0 || nds->GPU.GPU3D.RenderNumPolygons > 0 ||
             nds->GPU.GPU3D.WideSkippedLastFrame);
        bool bgBehind3d = false;
        if (hasActive3dPolys && (((nds->GPU.GPU3D.RenderClearAttr1 >> 16) & 0x1Fu) == 0u))
        {
            const u32 dispA3d = nds->GPU.GPU2D_A.DispCnt;
            const u8 bg0Prio = (u8)(nds->GPU.GPU2D_A.BGCnt[0] & 3u);
            for (int b = 1; b <= 3; b++)
                if ((dispA3d & (0x100u << b)) && ((nds->GPU.GPU2D_A.BGCnt[b] & 3u) >= bg0Prio))
                    bgBehind3d = true;
        }
        // Only route non-field 3D scenes through VitaGL when Engine A appears as a single,
        // unflipped item; multi-crop/flipped layouts (e.g. HG/SS Pokemon Summary's 6-8 crops
        // + mirrored card edges) and lightweight 3D-sprite summary screens stay on DS SoftRenderer.
        const int engAScrPre = topUnitOf() == 0 ? 0 : 1;
        int engAItemCount = 0;
        bool engAFlipped = false;
        for (const Element& el : scene.items)
        {
            if (el.screen == engAScrPre)
            {
                engAItemCount++;
                if (el.flipX || el.flipY) engAFlipped = true;
            }
        }
        const bool singleCleanEngA = (engAItemCount == 1) && !engAFlipped;
        const bool isSummaryScene = (std::strcmp(scene.name, "summary") == 0) ||
            appActive("PokemonSummary") || (pt.on && funcWatchOn && funcWatch.Ran(pt.summary, 4));
        const bool nonFieldSceneBase = vitaGlReadyBase && !fieldActive() && menuReturn <= 0 && !scene.edgeFill &&
            !scene.wide && !menu.open && std::strncmp(scene.name, "battle", 6) != 0 &&
            !isSummaryScene && singleCleanEngA;
        const bool bagGpu3d = nonFieldSceneBase &&
            (appActive("Bag") || (hasActive3dPolys && bgBehind3d && sceneGpuAllowed(true)));
        const bool battleGpu3d = vitaGlReadyBase && scene.edgeFill && std::strncmp(scene.name, "battle", 6) == 0;
        const bool sceneGpuRaw = nonFieldSceneBase && !bagGpu3d &&
            (appActive("TitleScreen") || appActive("IntroMovie") || appActive("ChooseStarter") ||
             probeActive(probeEvolution) || appActive("HatchEgg") || appActive("LegendaryCinematic") ||
             appActive("Credits") || appActive("HallOfFameShowcase") || appActive("TradeSequence") ||
             appActive("GeonetGlobe") || appActive("PokeathlonCourse") ||
             (pt.on && funcWatchOn &&
              (funcWatch.Ran(pt.title, 4) ||
               funcWatch.Ran(pt.evolution, 4) || funcWatch.Ran(pt.eggHatch, 4) ||
               funcWatch.Ran(pt.hallOfFame, 4) || funcWatch.Ran(pt.credits, 4))) ||
             (hasActive3dPolys && !bgBehind3d && sceneGpuAllowed(false)));
        // 5-frame grace across IntroMovie <-> TitleScreen app switches prevents cold SoftRenderer spikes!
        static int sceneGpuGrace = 0;
        if (sceneGpuRaw) sceneGpuGrace = 5;
        else if (fieldActive() || menu.open || battleGpu3d || bagGpu3d || isSummaryScene || !singleCleanEngA) sceneGpuGrace = 0;
        else if (sceneGpuGrace > 0) sceneGpuGrace--;
        const bool sceneGpu3d = sceneGpuRaw || (sceneGpuGrace > 0 && vitaGlReadyBase && !scene.edgeFill);
        const bool layeredGpu3d = bagGpu3d || battleGpu3d;
#endif
        {
            int ww = opt.headless && opt.composeW ? opt.composeW : outW, wh = opt.headless && opt.composeH ? opt.composeH : outH;
            // Drawing it costs time in proportion to its size; cfg.wideLines caps its height
            // and the result is enlarged to the picture. Where it cannot keep up (drawn by the
            // processor: the
            // emulation waited for it more than 1.5 ms in each of the last 3 frames: a move's
            // animation full of see-through effects), fewer lines for a while, down to 192, a
            // fifth fewer each time; back up a tenth at a time after 2 seconds without waiting.
            // LOWER DETAIL WHEN BUSY in the menu (busy_detail) turns this on.
            // (Not in the tests without a window, whose pictures must not depend on timing.)
            static int adaptLines = 0, slowFrames = 0, calmFrames = 0;
            static uint64_t lastWideNs = 0;
            if (!adaptLines || adaptLines > cfg.wideLines) adaptLines = cfg.wideLines;
            if (!cfg.autoDetail) adaptLines = cfg.wideLines; // (LOWER DETAIL WHEN BUSY off)
#ifdef SSR_DEKO3D
            else if (!opt.headless && melonDS::WideGpuCurrent)
            {
                // Drawn by the graphics chip, which shares its time with SDL's drawing of each
                // frame: the measure is its own time on the widescreen pictures per frame, over
                // the last 30 frames (a game drawing its world every other frame needs half). In
                // a battle (its world drawn every frame) a 720-line picture took 15 ms of the
                // 16.7, and the frames ran at 17-18 ms; over 11 ms a frame, a tenth fewer lines,
                // down to 360; back up a tenth at a time while the picture would still take
                // under 9.5 ms a frame, after 2 seconds.
                static uint64_t lastBusy = 0, window = 0;
                static int windowFrames = 0;
                const uint64_t busy = melonDS::WideGpuBusyNs.load();
                window += busy >= lastBusy ? busy - lastBusy : 0;
                lastBusy = busy;
                // (Fast forward has a fixed lower detail, below; its frames say nothing of
                // normal play.)
                if (speed > 1) window = windowFrames = 0;
                else if (++windowFrames >= 30)
                {
                    const double perFrame = window / 1e6 / windowFrames;
                    window = 0;
                    windowFrames = 0;
                    const int floorLines = std::min(360, cfg.wideLines);
                    if (perFrame > 11.0 && adaptLines > floorLines)
                    {
                        adaptLines = std::max(floorLines, adaptLines * 9 / 10);
                        calmFrames = 0;
                    }
                    else if (adaptLines < cfg.wideLines && (calmFrames += 30) >= 120)
                    {
                        const int up = std::min(cfg.wideLines, adaptLines + std::max(8, cfg.wideLines / 10));
                        const double scale = (double)up / adaptLines;
                        if (perFrame * scale * scale < 9.5) adaptLines = up;
                        calmFrames = 0;
                    }
                }
            }
#endif
            else if (!opt.headless)
            {
#ifdef __vita__
                // On Vita, let the software widescreen rasterizer trade detail for speed
                // below the DS's 192 lines when it repeatedly holds up emulation.
                const int minWideLines = std::min(96, cfg.wideLines);
#else
                const int minWideLines = 192;
#endif
                const uint64_t ns = SsrStats().WaitWideNs.load();
                const uint64_t waited = ns >= lastWideNs ? ns - lastWideNs : ns; // (the timing lines reset it)
                lastWideNs = ns;
                if (speed > 1) {} // (fast forward: see above)
                else if (waited > 1500000)
                {
                    calmFrames = 0;
                    if (++slowFrames >= 3 && adaptLines > minWideLines)
                    {
                        adaptLines = std::max(minWideLines, adaptLines * 4 / 5);
                        slowFrames = 0;
                    }
                }
                else
                {
                    slowFrames = 0;
                    if (waited < 300000 && ++calmFrames >= 120 && adaptLines < cfg.wideLines)
                    {
                        adaptLines = std::min(cfg.wideLines, adaptLines + std::max(8, cfg.wideLines / 10));
                        calmFrames = 0;
                    }
                }
            }
            WideLinesNow = std::min(adaptLines, cfg.wideLines);
            // While fast forwarding, at most 360 lines (not in the tests without a window) with
            // FAST FORWARD LOW RES on: it shows one frame in several, and the detail comes
            // straight back when it stops.
            if (speed > 1 && !opt.headless && cfg.ffLowRes) WideLinesNow = std::min(WideLinesNow, 360);
            if (wh > WideLinesNow)
            {
                ww = ww * WideLinesNow / wh;
                wh = WideLinesNow;
            }
#ifdef __vita__
            if (melonDS::VitaGLWide::IsEnabled())
            {
                // Hardware SGX543MP4+ renders directly at native 960x544 with zero CPU pixel cost.
                ww = outW;
                wh = outH;
            }
            else
            {
                // Align widescreen texture width to 8 pixels (32 bytes) so VITA_GXM_UpdateTexture's
                // stride matches pitch and uploads WideTex in a single SDL_memcpy.
                ww = (ww + 7) & ~7;
            }
#endif
            // Black 2: the renderer keeps going for 5 seconds after a wide layout and through a
            // whole battle (its party and Bag pages are not wide), so that coming back to the
            // world or the arena shows it straight away instead of a few frames with bars.
            static uint32_t lastWideScene = 0;
            // (And through the menus opened from the X menu, the Bag and the party and the like,
            // which can be up for longer: going back from them to the X menu showed the
            // overworld at 4:3 for a few frames while the renderer started again. It draws
            // nothing meanwhile, the world being paused.)
            static const char* const keepNames[] = { "bag", "party", "pokedex", "pokedex-cover", "pokedex-list", "trainer-card", "options",
                "summary", "town-map", "start-menu" };
            const bool fromMenu = std::any_of(std::begin(keepNames), std::end(keepNames), [&](const char* n) { return !strcmp(scene.name, n); });
            if (funcWatchOn && (scene.wide || (fromMenu && lastWideScene && frame - lastWideScene < 300))) lastWideScene = frame;
            const bool bw2KeepWide = funcWatchOn && (scene.wide || (lastWideScene && frame - lastWideScene < 300) ||
                funcWatch.Ran(bw2.battle, 2) || funcWatch.Ran(pt.battle, 2));
            const bool battleNeedsWide = scene.edgeFill
#ifdef __vita__
                && !melonDS::VitaGLWide::IsEnabled()
#endif
                ;
            bool wantWide = merged && cfg.wide && !opt.noWide && !opt.lockstep && view.width > 256.5f && (funcWatchOn ? bw2KeepWide :
                (fieldActive() || menuReturn > 0 || battleNeedsWide || (singleView() && singleFieldFrame && rc_current_frame() - singleFieldFrame < 20)));
            float worldViewWidth = view.width;
#ifdef __vita__
            if (sceneGpu3d || layeredGpu3d)
            {
                wantWide = true;
                worldViewWidth = 256.0f;
                wh = std::min(outH, outW * 3 / 8);
                ww = wh * 4 / 3;
            }
#endif
            melonDS::Wide.Owner = wantWide ? &nds->GPU.GPU3D : nullptr;
            melonDS::Wide.ViewWidth = worldViewWidth;
            // (Only the Black games' views need polygons continued to the edges: see WideState.)
            melonDS::Wide.ExtendEdges = funcWatchOn && !pt.on;
            melonDS::Wide.Width = ww;
            melonDS::Wide.Height = wh;
            wideFrames = wantWide ? wideFrames + 1 : 0;
        }
        // Filled in after the frame has run: the renderer hands over its picture then.
        WideImage wideImage;
        bool battleRenderLater = false; // see BattleGrab
        auto takeWideImage = [&]() {
            wideImage = WideImage();
            battleRenderLater = false;
#ifdef __vita__
            auto attachLayeredVitaGL = [&](WideImage& dstImg, int screenIdx) {
                const auto& unit = nds->GPU.GPU2D_A;
                const u32 disp = unit.DispCnt;
                const uint8_t bg0Prio = (uint8_t)(unit.BGCnt[0] & 3u);
                uint8_t fgBgMask = 0;
                for (int b = 1; b <= 3; b++)
                    if ((disp & (0x100u << b)) && ((unit.BGCnt[b] & 3u) < bg0Prio))
                        fgBgMask |= (uint8_t)(1u << b);
                int mode = (unit.MasterBrightness >> 14) & 3, f = std::min(16, unit.MasterBrightness & 0x1F);
                if ((mode != 1 && mode != 2) || !f)
                {
                    int effect = (unit.BlendCnt >> 6) & 3;
                    if ((unit.BlendCnt & 1) && effect >= 2 && !(unit.DispCnt & 0xE000u))
                    {
                        mode = effect == 2 ? 1 : 2;
                        f = std::min<int>(16, unit.EVY);
                    }
                    else
                        mode = 0;
                }
                dstImg.vitaGL = true;
                dstImg.vitaGLLayered = true;
                dstImg.vitaGLScreen = screenIdx;
                dstImg.vitaGLSerial = melonDS::Wide.FrontSerial;
                dstImg.fadeMode = mode;
                dstImg.fade = f;
                dstImg.vitaGLBg0Prio = bg0Prio;
                dstImg.vitaGLFgBgMask = fgBgMask;
                dstImg.vitaGLObjPrio = static_cast<GPU2D::SoftRenderer&>(nds->GPU.GetRenderer2D()).ObjPrio[0];
            };
#endif
            // A battle on a wide view: the screen widened (battlewide.h) instead of the bars.
            if (scene.edgeFill && cfg.wide && !opt.noWide)
            {
                WideImage world;
                if (wideFrames > 3 && melonDS::Wide.Front)
                {
                    world.pixels = melonDS::Wide.Front;
                    world.w = melonDS::Wide.FrontW;
                    world.h = melonDS::Wide.FrontH;
                }
                const float vw = MergedMakeView(outW, outH).width;
                const int tu = topUnitOf();
                const ScreenImage topImage = { nds->GPU.Framebuffer[nds->GPU.FrontBuffer][singleView() ? 1 : 0].get(),
                    static_cast<GPU2D::SoftRenderer&>(nds->GPU.GetRenderer2D()).LayerFlags[tu] };
                const int extend = (int)std::ceil((vw - 256) / 2);
                if (vw >= 300 && pipelined && BattleSplit(battleWide, 0))
                {
#ifdef __vita__
                    // Pass 29: On Vita 1x speed, Core 0 only writes !FrontBuffer during Frame K
                    // and nj.battleRender is joined BEFORE Frame K finishes -> topImage.pixels
                    // stays 100% immutable throughout BattleWide::Render even with ahead==true!
                    const bool battleSharePx = (speed == 1) && !vitaWaitingFirstVisual.load(std::memory_order_acquire);
#else
                    const bool battleSharePx = !ahead && speed == 1;
#endif
                    if (BattleGrab(battleWide, *nds, topImage, extend, &world, vw, tu, battleSharePx, 0))
                    {
                        scene.wide = true;
                        battleRenderLater = true;
#ifdef __vita__
                        // Kick Core 1 async BattleWide worker immediately so widening overlaps
                        // Core 2 scene finish + VSync presentation (0.00 ms Core 2 battle render!).
                        battleWide.KickAsync();
                        const bool battle3dOn = (((nds->GPU.GPU2D_A.DispCnt >> 16) & 3u) == 1u) &&
                                                ((nds->GPU.GPU2D_A.DispCnt & 0x108u) == 0x108u);
                        if (battleGpu3d && tu == 0 && wideFrames >= 1 && melonDS::Wide.FrontVitaGL &&
                            !melonDS::rc_ds3d_in_frontbuf && battle3dOn)
                            attachLayeredVitaGL(wideImage, -1);
#endif
                        return;
                    }
                }
                else if (vw >= 300 && battleWide.Build(*nds, topImage, extend, &world, vw, wideImage, tu))
                {
                    scene.wide = true;
#ifdef __vita__
                    const bool battle3dOn = (((nds->GPU.GPU2D_A.DispCnt >> 16) & 3u) == 1u) &&
                                            ((nds->GPU.GPU2D_A.DispCnt & 0x108u) == 0x108u);
                    if (battleGpu3d && tu == 0 && wideFrames >= 1 && melonDS::Wide.FrontVitaGL &&
                        !melonDS::rc_ds3d_in_frontbuf && battle3dOn)
                    {
                        attachLayeredVitaGL(wideImage, -1);
                        wideImage.vitaGLShiftedHp = battleWide.CenterHpMaskPtr();
                    }
#endif
                    return;
                }
            }
            else
                battleWide.Reset();
            // (Not while the screen shows no 3D at all: its display off, or the 3D layer not
            // shown. Black 2 has that for a frame between CONTINUE and the season's screen, with
            // the world already drawn: it flashed up for that frame.)
            // (The 3D is always engine A's.)
            const u32 dispA = nds->GPU.GPU2D_A.DispCnt;
            const bool show3D = ((dispA >> 16) & 3) == 1 && (dispA & (1 << 8)) && (dispA & (1 << 3));
            const auto& wideUnit = topUnitOf() == 0
#ifdef __vita__
                || sceneGpu3d || bagGpu3d
#endif
                ? nds->GPU.GPU2D_A : nds->GPU.GPU2D_B;
            // (But while the screen is wholly white or black, the picture is kept: the fade below
            // covers it entirely, and the sides then match. SoulSilver turns the 3D layer off
            // while a cave's map loads behind the white of its warp, which showed black bars.)
            const int wideBright = (wideUnit.MasterBrightness >> 14) & 3;
            const bool fullFade = (wideBright == 1 || wideBright == 2) && (wideUnit.MasterBrightness & 0x1F) >= 16;
            const bool wideWarmReady =
#ifdef __vita__
                melonDS::VitaGLWide::IsEnabled()
                    ? (wideFrames >= 1 || nds->GPU.GPU3D.WideSkippedLastFrame)
                    : (wideFrames > 3);
#else
                (wideFrames > 3);
#endif
            if (wideWarmReady && (melonDS::Wide.Front || melonDS::Wide.FrontVitaGL) && (show3D || fullFade))
            {
                wideImage.pixels = melonDS::Wide.Front;
                wideImage.vitaGL = melonDS::Wide.FrontVitaGL;
                wideImage.w = melonDS::Wide.FrontW;
                wideImage.h = melonDS::Wide.FrontH;
                wideImage.serial = melonDS::Wide.FrontSerial;
                // Fades: the game darkens or whitens its screen with the master brightness
                // register, or with a brightness effect on the 3D layer.
                const auto& unit = wideUnit;
                int mode = (unit.MasterBrightness >> 14) & 3, f = std::min(16, unit.MasterBrightness & 0x1F);
                if ((mode != 1 && mode != 2) || !f)
                {
                    int effect = (unit.BlendCnt >> 6) & 3;
                    if ((unit.BlendCnt & 1) && effect >= 2 && !(unit.DispCnt & 0xE000u))
                    {
                        mode = effect == 2 ? 1 : 2;
                        f = std::min<int>(16, unit.EVY);
                    }
                    else
                        mode = 0;
                }
                wideImage.fadeMode = mode;
                wideImage.fade = f;
#ifdef __vita__
                if (bagGpu3d || battleGpu3d)
                {
                    if (wideImage.vitaGL && !melonDS::rc_ds3d_in_frontbuf && show3D)
                        attachLayeredVitaGL(wideImage, topUnitOf() == 0 ? 0 : 1);
                    else
                        wideImage = WideImage();
                }
                else if (sceneGpu3d)
                {
                    if (wideImage.vitaGL && (sceneGpuAllowed(false) || nds->GPU.GPU3D.WideSkippedLastFrame || (!melonDS::rc_ds3d_in_frontbuf && show3D)))
                        wideImage.vitaGLScreen = topUnitOf() == 0 ? 0 : 1;
                    else
                        wideImage = WideImage();
                }
                if (wideImage.vitaGL && !wideImage.vitaGLLayered)
                {
                    const u16 bc = nds->GPU.GPU2D_A.BlendCnt;
                    if ((((bc >> 6) & 3u) == 1u) && (bc & 0x0100u) && (bc & 0x001Eu) && nds->GPU.GPU2D_A.EVB > 0)
                    {
                        wideImage.blend2dMask = (uint8_t)(bc & 0x001Eu);
                        const int eva = std::min<int>(16, (int)nds->GPU.GPU2D_A.EVA);
                        wideImage.blend2dAlpha = (uint8_t)((eva * 255 + 8) / 16);
                    }
                }
#endif
            }
            if (opt.logSections)
            {
                // Where the widescreen picture comes and goes, and why.
                static int last = -1;
                int now = (wideImage.pixels ? 1 : 0) | (scene.wide ? 2 : 0) | (melonDS::Wide.Owner ? 4 : 0);
                if (now != last)
                    fprintf(stderr, "[wide] frame %u: picture %d, scene %s wide %d, renderer on %d, fade %d/%d\n", frame,
                        now & 1, scene.name, (now >> 1) & 1, (now >> 2) & 1, wideImage.fadeMode, wideImage.fade);
                last = now;
            }
        };
        if (!paused)
        {
            static bool wasMouseDown = false;
            const bool mouseNow = mouseDown || mouseTapHold > 0;
            if (mouseTapHold > 0) mouseTapHold--;
            if (!opt.headless && mouseNow)
            {
                if (merged)
                {
                    float bx = (mouseX - view.originX) / view.unit, by = (mouseY - view.originY) / view.unit;
                    // (The Running Shoes button drawn beside SoulSilver's X menu: see shoesStep.)
                    if (shoesRect[2] > 0 && bx >= shoesRect[0] && bx < shoesRect[0] + shoesRect[2] && by >= shoesRect[1] &&
                        by < shoesRect[1] + shoesRect[3])
                    {
                        if (!wasMouseDown && shoesStep == 0) { shoesStep = 1; shoesStepAt = frame; }
                    }
                    else if (touchAt(bx, by, touchX, touchY)) touching = true;
                    // (Each press in game.log: where it was and what it touched, for reports of
                    // touches that did nothing.)
                    if (!wasMouseDown)
                        fprintf(stderr, "[touch] %d,%d: picture %.0f,%.0f, scene %s: %s %d,%d\n", mouseX, mouseY, bx, by,
                                scene.name, touching ? "touch screen" : "nothing", touching ? touchX : -1, touching ? touchY : -1);
                }
                else if (LayoutTouch(layout, rects, mouseX, mouseY, touchX, touchY)) touching = true;
            }
            wasMouseDown = !opt.headless && mouseNow;
            if (curDX != 0 || curDY != 0 || curPress)
            {
                // Faster with a fuller stick deflection, for both precision and reach.
                float mag = sqrtf(curDX * curDX + curDY * curDY);
                float step = 1.0f + 3.5f * mag;
                cursorX += curDX * step;
                cursorY += curDY * step;
                // In the merged view the cursor can also reach pieces drawn beside the 4:3 area.
                float margin = merged ? (view.width - 256) / 2 : 0;
                if (cursorX < -margin) cursorX = -margin;
                if (cursorX > 255 + margin) cursorX = 255 + margin;
                if (cursorY < 0) cursorY = 0;
                if (cursorY > 191) cursorY = 191;
                cursorShownUntil = frame + 180;
            }
            if (curPress && !touching)
            {
                if (!merged)
                {
                    touching = true;
                    touchX = (int)cursorX;
                    touchY = (int)cursorY;
                }
                else if (touchAt(cursorX, cursorY, touchX, touchY)) touching = true;
            }
        }

        // Battle buttons (the panel in the lower right; the single-screen build's strip): the
        // arrows move the outline and A presses the chosen button by touching it on the touch
        // screen. The game's own cursor is not used (its red corners would show on the
        // touch screen's picture), so the arrows and A do not reach the game here.
        {
            static std::string stripKind;
            static uint32_t prevStripKeys = 0;
            static int stripTouch = 0, stripTouchX = 0, stripTouchY = 0;
            struct MoveCursorMemory
            {
                int lastMove = 0;
                uint32_t lastStripFrame = 0;
                uint64_t lastMoveListSig = 0;
                uint64_t candidateSig = 0;
                int stableSigFrames = 0;
                bool pendingSigCheck = false;
                bool userMoved = false;

                void reset()
                {
                    lastMove = 0;
                    lastMoveListSig = 0;
                    candidateSig = 0;
                    stableSigFrames = 0;
                    pendingSigCheck = false;
                    userMoved = false;
                }
            };
            static MoveCursorMemory moveMem;
            if (sectionActive("field"))
                moveMem.reset();
            const bool cmd = merged && !strcmp(scene.name, "battle-cmd"), moves = merged && !strcmp(scene.name, "battle-moves");
            if (!paused && (cmd || moves))
            {
                // The move list starts on the move chosen last for the active Pokemon in this
                // battle, and resets to slot 1 on a new battle or whenever the active Pokemon
                // switches (voluntary POKeMON switch, faint switch, U-turn, Roar, or double slot).
                if (frame - moveMem.lastStripFrame > 3600)
                    moveMem.reset();
                moveMem.lastStripFrame = frame;
                static const int cmdX[4] = { 128, 39, 216, 128 }, cmdY[4] = { 84, 168, 168, 172 };
                static const int movX[4] = { 64, 192, 64, 192 }, movY[4] = { 52, 52, 116, 116 };
                const u32* screenImagesPrev = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][1].get();
                auto moveListSignature = [&]() -> uint64_t {
                    uint64_t h = 0xcbf29ce484222325ull;
                    for (int i = 0; i < 4; i++)
                    {
                        for (int y = movY[i] - 18; y <= movY[i] - 10; y += 2)
                        {
                            uint32_t bits = 0;
                            for (int x = movX[i] - 44, b = 0; x <= movX[i] + 44; x += 3, b++)
                            {
                                const uint32_t c = screenImagesPrev[y * 256 + x];
                                const bool bright = ((c >> 16) & 0xFF) > 200 && ((c >> 8) & 0xFF) > 200 &&
                                                    (c & 0xFF) > (pt.on ? 140 : 200);
                                if (bright) bits |= (1u << (b & 31));
                            }
                            h ^= bits;
                            h *= 0x100000001b3ull;
                        }
                    }
                    return h;
                };
                // Empty move slots are skipped: theirs is a plain grey where a move's name is white.
                auto usable = [&](int i) {
                    if (cmd) return !battleFightOnly || i == 0;
                    // One pixel at the name's centre can fall between two letters (a move whose
                    // name has a gap there could not be chosen): look across the name instead.
                    for (int y = movY[i] - 16; y <= movY[i] - 12; y++)
                        for (int x = movX[i] - 28; x <= movX[i] + 28; x++)
                        {
                            const uint32_t c = screenImagesPrev[y * 256 + x];
                            // (Platinum's moves are on a pale yellow panel.)
                            if (((c >> 16) & 0xFF) > 200 && ((c >> 8) & 0xFF) > 200 && (c & 0xFF) > (pt.on ? 140 : 200))
                                return true;
                        }
                    return false;
                };
                bool checkSel = false;
                if (stripKind != scene.name)
                {
                    stripKind = scene.name;
                    moveMem.pendingSigCheck = moves;
                    moveMem.candidateSig = 0;
                    moveMem.stableSigFrames = 0;
                    moveMem.userMoved = false;
                    battleSel = moves ? moveMem.lastMove : 0;
                    checkSel = moves;
                    prevStripKeys = keys; // a key still held from before does not count
                }
                if (moves && moveMem.pendingSigCheck && usable(0))
                {
                    // Wait until the move names finish fading/sliding in (3 identical frames)
                    // before hashing the move list to detect a Pokemon switch.
                    const uint64_t sig = moveListSignature();
                    if (sig == moveMem.candidateSig)
                        moveMem.stableSigFrames++;
                    else
                    {
                        moveMem.candidateSig = sig;
                        moveMem.stableSigFrames = 1;
                    }
                    if (moveMem.stableSigFrames >= 3)
                    {
                        if (moveMem.lastMoveListSig != 0 && sig != moveMem.lastMoveListSig)
                        {
                            moveMem.lastMove = 0;
                            if (!moveMem.userMoved) battleSel = 0;
                        }
                        else if (!moveMem.userMoved)
                        {
                            battleSel = usable(moveMem.lastMove) ? moveMem.lastMove : 0;
                        }
                        moveMem.lastMoveListSig = sig;
                        moveMem.pendingSigCheck = false;
                    }
                }
                const uint32_t edge = keys & ~prevStripKeys;
                prevStripKeys = keys;
                if (checkSel && !moveMem.pendingSigCheck && usable(0) && !usable(battleSel)) battleSel = 0;
                if (singleView())
                {
                    // (The single-screen build's strip: one row.)
                    for (int dir : { (edge & (1 << KEY_RIGHT)) ? 1 : 0, (edge & (1 << KEY_LEFT)) ? -1 : 0 })
                        if (dir)
                            for (int i = battleSel + dir; i >= 0 && i < 4; i += dir)
                                if (usable(i))
                                {
                                    battleSel = i;
                                    if (moves) moveMem.userMoved = true;
                                    break;
                                }
                }
                else
                {
                    // The panel's arrangement. Commands (0 FIGHT, 1 BAG, 2 POKeMON, 3 RUN): FIGHT
                    // above BAG, RUN, POKeMON. Moves: two by two, an empty slot is not chosen.
                    static const int8_t cmdTo[4][4] = { // left, right, up, down
                        { 1, 2, 0, 3 }, { 1, 3, 0, 1 }, { 3, 2, 0, 2 }, { 1, 2, 0, 3 } };
                    static const int8_t movTo[4][4] = { { 0, 1, 0, 2 }, { 0, 1, 1, 3 }, { 2, 3, 0, 2 }, { 2, 3, 1, 3 } };
                    const int keyOf[4] = { KEY_LEFT, KEY_RIGHT, KEY_UP, KEY_DOWN };
                    for (int k = 0; k < 4; k++)
                        if (edge & (1 << keyOf[k]))
                        {
                            const int to = (cmd ? cmdTo : movTo)[battleSel][k];
                            if (usable(to))
                            {
                                if (moves && to != battleSel) moveMem.userMoved = true;
                                battleSel = to;
                            }
                        }
                }
                if (cmd)
                {
                    if (edge & (1 << KEY_LEFT)) stripNav += 'L';
                    if (edge & (1 << KEY_RIGHT)) stripNav += 'R';
                    if (edge & (1 << KEY_UP)) stripNav += 'U';
                    if (edge & (1 << KEY_DOWN)) stripNav += 'D';
                }
                if (opt.logSections && edge) fprintf(stderr, "[strip] frame %u: keys %03x, chosen %d\n", frame, edge, battleSel);
                if ((edge & (1 << KEY_A)) && !(moves && moveMem.pendingSigCheck && !moveMem.userMoved))
                {
                    stripTouch = 4;
                    // The chosen button is the one outlined: battleSel, except on the command
                    // strip of the single-screen build, which has its own cursor (stripSel).
                    // (Taking stripSel for the panel too pressed FIGHT whatever was chosen.)
                    const int pick = cmd && singleView() ? stripSel : battleSel;
                    if (moves) moveMem.lastMove = battleSel;
                    else if (cmd && pick == 2) moveMem.reset();
                    stripTouchX = cmd ? cmdX[pick] : movX[pick];
                    stripTouchY = cmd ? cmdY[pick] : movY[pick];
                }
                // B in the move list touches CANCEL. Given to the game as a key, the first
                // press only brought up its own cursor. On the command row it does nothing.
                if (moves && (edge & (1 << KEY_B)))
                {
                    stripTouch = 4;
                    stripTouchX = 128;
                    stripTouchY = 172;
                }
                keys &= ~((1u << KEY_LEFT) | (1u << KEY_RIGHT) | (1u << KEY_UP) | (1u << KEY_DOWN) | (1u << KEY_A) | (1u << KEY_B));
            }
            else
                stripKind.clear();
            if (!paused && stripTouch > 0)
            {
                touching = true;
                touchX = stripTouchX;
                touchY = stripTouchY;
                stripTouch--;
            }
        }

        // SoulSilver and HeartGold's Running Shoes button (see shoesPix): its picture kept while the
        // game shows it, Y beside the X menu toggling it, and the steps that do it.
        if (probeStartMenu >= 0 && !paused)
        {
            const u32* tb = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][1].get();
            auto nearC = [&](int x, int y, uint32_t c) {
                const u32 p = tb[y * 256 + x];
                return std::abs((int)((p >> 16) & 255) - (int)(c >> 16)) < 14 && std::abs((int)((p >> 8) & 255) - (int)((c >> 8) & 255)) < 14 &&
                    std::abs((int)(p & 255) - (int)(c & 255)) < 14;
            };
            const bool menuOpenNow = probeActive(probeStartMenu);
            if (getenv("SSR_SHOES_DEBUG") && frame % 50 == 0)
                fprintf(stderr, "[shoes] frame %u: field %d menu %d px %06x %06x %06x scene %s\n", frame, fieldActive(), menuOpenNow,
                    tb ? tb[100 * 256 + 183] & 0xFFFFFF : 0, tb ? tb[100 * 256 + 186] & 0xFFFFFF : 0, tb ? tb[93 * 256 + 230] & 0xFFFFFF : 0, scene.name);
            // (Its dark outline, its orange rim and the orange top of its face: on or off.)
            if (tb && fieldActive() && !menuOpenNow && nearC(186, 100, 0xBA6910) && nearC(186, 120, 0xBA6910) && nearC(230, 93, 0xEBAA59))
            {
                for (int y = 0; y < SHOES_H; y++)
                    for (int x = 0; x < SHOES_W; x++) shoesPix[y * SHOES_W + x] = tb[(SHOES_Y + y) * 256 + SHOES_X + x] | 0xFF000000u;
                // (The game draws the button off the right edge of the screen, so its right side is cut flat:
                // the left side's outline, rim and corners mirrored over it, to close it.)
                for (int y = 0; y < SHOES_H; y++)
                    for (int k = 0; k < 3; k++) shoesPix[y * SHOES_W + SHOES_W - 1 - k] = shoesPix[y * SHOES_W + 2 + k];
                if (!shoesSeen) fprintf(stderr, "[shoes] frame %u: the Running Shoes button seen\n", frame);
                shoesSeen = true;
                shoesPixVer++;
                shoesOn = nearC(200, 120, 0xBA6910); // (off: the shoes grey on the orange)
            }
            static uint32_t prevShoesKeys = 0;
            const uint32_t edge = keys & ~prevShoesKeys;
            prevShoesKeys = keys;
            if (shoesRect[2] > 0 && !strcmp(scene.name, "start-menu"))
            {
                if ((edge & (1u << KEY_Y)) && shoesStep == 0)
                {
                    shoesStep = 1;
                    shoesStepAt = frame;
                }
                keys &= ~(1u << KEY_Y); // (the game's own Y, the registered item, does nothing in the menu)
            }
            // 1: B closes the menu; 2: once the overworld is back without it, wait a moment;
            // 3: the button touched; 4: X opens the menu again. (Given up after 2 seconds.)
            const uint32_t since = frame - shoesStepAt;
            if (shoesStep == 1)
            {
                keys |= 1u << KEY_B;
                if (since >= 3) { shoesStep = 2; shoesStepAt = frame; }
            }
            else if (shoesStep == 2)
            {
                if (!menuOpenNow && fieldActive() && since >= 8) { shoesStep = 3; shoesStepAt = frame; }
                else if (since > 120) shoesStep = 0;
            }
            else if (shoesStep == 3)
            {
                touching = true;
                touchX = SHOES_X + SHOES_W / 2;
                touchY = SHOES_Y + SHOES_H / 2;
                if (since >= 4) { shoesStep = 4; shoesStepAt = frame; }
            }
            else if (shoesStep == 4)
            {
                if (since >= 10) keys |= 1u << KEY_X;
                if (since >= 13)
                {
                    shoesStep = 0;
                    fprintf(stderr, "[shoes] frame %u: running shoes %s\n", frame, shoesOn ? "on" : "off");
                }
            }
        }

        // Platinum's Pokedex list: SEARCH, SWITCH and CHECK are touch-only. Y, X and A
        // (Triangle, Square and Cross on a PlayStation pad) tap them. The flag is what the
        // last layout showed, so a press is not missed if the pixel check flickers.
        if (pt.on && !paused && g_ptDexBtns)
        {
            static uint32_t prevDexKeys = 0;
            static int dexBtnTouch = 0, dexBtnX = 0, dexBtnY = 0;
            const uint32_t edge = keys & ~prevDexKeys;
            prevDexKeys = keys;
            const uint32_t yxA = (1u << KEY_Y) | (1u << KEY_X) | (1u << KEY_A);
            if (dexBtnTouch == 0 && (edge & yxA))
            {
                dexBtnTouch = 8;
                dexBtnX = 60;
                dexBtnY = (edge & (1u << KEY_Y)) ? 42 : (edge & (1u << KEY_X)) ? 88 : 160;
                fprintf(stderr, "[pokedex] frame %u: touched %s\n", frame,
                        dexBtnY == 42 ? "SEARCH" : dexBtnY == 88 ? "SWITCH" : "CHECK");
            }
            if (dexBtnTouch > 0)
            {
                keys &= ~yxA;
                touching = true;
                touchX = dexBtnX;
                touchY = dexBtnY;
                dexBtnTouch--;
            }
        }

        // Platinum's introduction: two of Professor Rowan's questions take only a touch, and the
        // game ignores the buttons there (PtFuncs::IntroTouch): his YES / NO ("Please touch a
        // button on the Touch Screen below"), where A touches YES and B touches NO, and "Touch the
        // button on the middle of the Poke Ball", where A touches it. So a controller can answer.
        if (pt.on && funcWatchOn && !paused && funcWatch.Ran(pt.intro, 2))
        {
            static uint32_t prevIntroKeys = 0;
            static int introTouch = 0, introX = 0, introY = 0;
            const uint32_t edge = keys & ~prevIntroKeys;
            prevIntroKeys = keys;
            const int kind = PtFuncs::IntroTouch(nds->GPU.Framebuffer[nds->GPU.FrontBuffer][1].get());
            const uint32_t answer = kind == PtFuncs::INTRO_YESNO ? (1u << KEY_A) | (1u << KEY_B) : kind ? (1u << KEY_A) : 0;
            if (answer || introTouch > 0)
            {
                if (answer && introTouch == 0 && (edge & answer))
                {
                    introTouch = 4;
                    introX = kind == PtFuncs::INTRO_YESNO ? 120 : 128;
                    introY = kind == PtFuncs::INTRO_BALL ? 96 : (edge & (1u << KEY_A)) ? 81 : PtFuncs::IntroNoY;
                    fprintf(stderr, "[intro] frame %u: touched %s\n", frame,
                            kind == PtFuncs::INTRO_BALL ? "the Poke Ball" : introY == 81 ? "YES" : "NO");
                }
                // (Given to the game, A would only bring up "Please touch a button" or "Not that
                // button!".)
                // The ball is already visible while Rowan's preceding dialogue still needs A.
                // Keep A alongside the touch there; consuming it traps the introduction on that page.
                keys = PtFuncs::IntroDialogueKeys(kind, keys, answer);
            }
            if (introTouch > 0)
            {
                touching = true;
                touchX = introX;
                touchY = introY;
                introTouch--;
            }
        }

        if (dexSwipeFrames > 0 && !paused)
        {
            keys |= 1u << dexSwipeKey;
            dexSwipeFrames--;
        }

        if (ref && !paused)
        {
            TraceLog.clear();
            TracePos = 0;
            TraceFrame = frame;
            ref->SetKeyMask(~keys & 0xFFF);
            if (touching) ref->TouchScreen((u16)touchX, (u16)touchY);
            else ref->ReleaseScreen();
            ref->RunFrame();
            TracePrevR15 = nds->ARM9.R[15];
            TracePrevCPSR = nds->ARM9.CPSR;
        }

        perfMark(0);
        int got = 0;
        if (!paused)
        {
            // Black 2 asks after CONTINUE whether to launch the C-Gear's wireless
            // communications (if the C-Gear was on when the game was saved), which nothing here
            // can take part in. With cgear_start=off in the settings (the default) the question
            // is never seen: while the start menu's CONTINUE runs, the view is black and the
            // sound silent, the player's buttons are kept from it, and it is answered as fast
            // as the game takes it: NO, then YES to "some functions of the C-Gear will be
            // restricted. Is that OK?". The answer's button is tapped every other two frames: held,
            // it hurries the message along; each tap goes on past a pause or answers the
            // question once it is up. Back at the start menu later (a reset), the same again.
            cgearHidden = false;
            if (funcWatchOn && cfg.cgearOff)
            {
                if (!funcWatch.Ran(bw2.startContinue, 600))
                {
                    cgearStep = 0;
                    cgearAsked = false;
                }
                // (Black also for a moment after: CONTINUE does not run in every frame of it,
                // and the start menu fades out behind it.)
                if (funcWatch.Ran(bw2.startContinue, 30))
                {
                    cgearHidden = true;
                    keys &= ~((1u << KEY_A) | (1u << KEY_B) | (1u << KEY_UP) | (1u << KEY_DOWN) | (1u << KEY_LEFT) |
                        (1u << KEY_RIGHT) | (1u << KEY_START) | (1u << KEY_SELECT));
                }
                if (funcWatch.Ran(bw2.startContinue, 1))
                {
                    const bool asking = funcWatch.Ran(bw2.confirmDialog, 1);
                    if (cgearAsked && !asking && cgearStep < 2)
                    {
                        // (The question has gone: answered.)
                        fprintf(stderr, "[bw2] frame %u: C-Gear question answered: %s\n", frame, cgearStep == 0 ? "no" : "yes, restricted is OK");
                        cgearStep++;
                    }
                    cgearAsked = asking;
                    if (cgearStep < 2 && (frame & 3) < 2) keys |= 1u << (cgearStep == 0 ? KEY_B : KEY_A);
                }
            }
            // Keep an explicit second-display touch as a player input before deciding whether
            // to automatically dismiss the new-game tutorial menu.
            int secondX = 0, secondY = 0;
            if (DsDisplayState::Touch(secondScreenState, secondX, secondY))
            {
                touching = true;
                touchX = secondX;
                touchY = secondY;
            }

            // The new-game tutorial menu is on the lower screen. Automatically choose
            // NO INFO NEEDED only while its pixels are positively identified and the
            // player has not started making a choice. Never block player input: if the
            // detector misses the menu, the tutorial remains manually operable.
            if (soulSilverRom)
            {
                static unsigned skipFrames = 0;
                static bool skipDone = false;
                static bool autoTapSent = false;
                if (!sectionActive("OVY_53"))
                {
                    skipFrames = 0;
                    skipDone = false;
                    autoTapSent = false;
                }
                else if (!skipDone)
                {
                    const u32* b = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][singleView() ? 0 : 1].get();
                    auto teal = [&](int x, int y) {
                        const u32 p = b[y * 256 + x];
                        return std::abs((int)((p >> 16) & 255) - 24) < 16 && std::abs((int)((p >> 8) & 255) - 186) < 16 &&
                            std::abs((int)(p & 255) - 195) < 16;
                    };
                    const bool menu = teal(60, 40) && teal(60, 96) && teal(60, 152) && teal(200, 96);
                    if (menu)
                    {
                        // Respect any choice the player makes, including on a second display.
                        const unsigned choiceKeys = (1u << KEY_A) | (1u << KEY_B) | (1u << KEY_UP) |
                            (1u << KEY_DOWN) | (1u << KEY_LEFT) | (1u << KEY_RIGHT) | (1u << KEY_START);
                        if ((keys & choiceKeys) || touching)
                            skipDone = true;
                        else if (++skipFrames >= 10 && (skipFrames - 10) % 24 < 6)
                        {
                            touching = true;
                            touchX = 132;
                            touchY = 152;
                            if ((skipFrames - 10) % 24 == 0)
                                fprintf(stderr, "[ss] frame %u: tapping NO INFO NEEDED on the new game's first menu\n", frame);
                            autoTapSent = true;
                        }
                    }
                    else
                    {
                        // A disappearing menu after an automatic tap usually means it was
                        // accepted; never treat that as proof that player input must be held.
                        if (autoTapSent) skipDone = true;
                        skipFrames = 0;
                    }
                }
            }
            if(cfg.turboA && (frame/3)%2)keys&=~(1u<<KEY_A);
            nds->SetKeyMask(~keys & 0xFFF);
            if (touching) nds->TouchScreen((u16)touchX, (u16)touchY);
            else nds->ReleaseScreen();

            emuSpeed = speed;
            ffMusicWanted = FfMusic::Supported() && !cfg.ffMute && !opt.lockstep;
            // (No in-between frames while fast forwarding: only one frame in several is shown.)
            nds->GPU.GPU3D.InterpolationEnabled = cfg.fps60 && !opt.lockstep && speed == 1;
            if (ahead)
            {
#ifdef __vita__
                const bool boot = vitaWaitingFirstVisual.load(std::memory_order_acquire);
                const bool singleFrameKick = speed == 1 && !boot;
                DrawJob* newest = aheadCount ? &aheadJobs[(aheadHead + aheadCount - 1) % 3] : nullptr;
                auto finishBattle = [&](DrawJob& job) {
                    if (!job.battleRender) return;
                    BattleRender(battleWide, job.wide, 0);
                    job.battleRender = false;
                    job.KeepWide();
                };
                if (!singleFrameKick && newest)
                {
                    newest->KeepLater(!boot);
                    finishBattle(*newest);
                }
                auto steadyField = [](const DrawJob& job) {
                    return job.scene.wide && !job.scene.narrow && job.wide.vitaGL &&
                        !job.wide.placed && !job.battleRender && !job.wantShot &&
                        std::strcmp(job.scene.name, "top") == 0;
                };
                // Sample only a completed field frame, before the worker writes emuMs again.
                const bool field = singleFrameKick && newest && steadyField(*newest);
                if (!field) fieldReserveFrames = 0;
                else if (emuMs >= 0.85 * paceTime * 1000.0) fieldReserveFrames = 45;
                else if (fieldReserveFrames > 0) --fieldReserveFrames;
                emuThread.Kick();
                if (singleFrameKick && newest) newest->KeepLater(true);

                const bool busyField = field && fieldReserveFrames > 0;
                const bool canBuffer = busyField && aheadCount >= 2 && steadyField(aheadJobs[aheadHead]);
                // Light fields and menus use depth=1 (~32ms input-to-swap). Battle scenes (including
                // battle-moves/battle-target/battle-strip) stay at depth=2 so BattleWide::Render()
                // overlaps 100% with the next emulation frame instead of stalling compose!
                const bool interactive = singleFrameKick && newest &&
                    (!std::strncmp(newest->scene.name, "pokedex", 7) ||
                     !std::strcmp(newest->scene.name, "party") || !std::strcmp(newest->scene.name, "bottom") ||
                     !std::strcmp(newest->scene.name, "start-menu") ||
                     (!busyField && field));
                const int depth = interactive && aheadCount < 3 ? 1 : 2;
                bool emuFinished = false;
                while (aheadCount >= depth)
                {
                    DrawJob& oldest = aheadJobs[aheadHead];
                    if (!handleVitaFirstVisual(oldest))
                    {
                        if (!aheadRendered)
                        {
                            finishBattle(oldest);
                            renderFrame(oldest);
                            aheadRendered = true;
                        }
                        if (newest) finishBattle(*newest);
                        if (canBuffer && aheadCount == 2)
                        {
                            const uint64_t now = SDL_GetPerformanceCounter();
                            if (now < nextTick && emuThread.WaitFor(double(nextTick - now) / perfFreq))
                            {
                                emuFinished = true;
                                break;
                            }
                        }
                        presentFrame(oldest, true);
                    }
                    aheadRendered = false;
                    oldest.valid = false;
                    aheadHead = (aheadHead + 1) % 3;
                    aheadCount--;
                }
                if (newest) finishBattle(*newest);
                if (!emuFinished) emuThread.Wait();
                perfEmu += emuMs;
#else
                // Room for this frame's picture: at most two waiting to be shown.
                while (aheadCount >= 2)
                    if (!presentDue(false))
                    {
                        renderAhead();
                        if (!presentDue(false)) SleepPrecise(std::max(0.0002, secondsToTick()));
                    }
                emuThread.Kick();
                // The newest waiting picture's widened battle picture, from what its frame
                // grabbed, made now that the next frame runs (and before that grabs again),
                // into the picture's own memory.
                if (aheadCount)
                {
                    DrawJob& nj = aheadJobs[(aheadHead + aheadCount - 1) % 3];
                    nj.KeepLater(false);
                    if (nj.battleRender)
                    {
                        BattleRender(battleWide, nj.wide, 0);
                        nj.battleRender = false;
                        nj.KeepWide();
                    }
                }
                // The waiting pictures shown as their times come while the frame runs.
                for (;;)
                {
                    if (presentDue(false)) continue;
                    renderAhead();
                    if (presentDue(false)) continue;
                    if (emuThread.WaitFor(aheadCount ? std::max(0.0001, secondsToTick()) : 0.1)) break;
                }
                perfEmu += emuMs;
#endif
            }
            else if (pipelined && pendingJob.valid)
            {
                // The last frame is shown while this one is emulated.
#ifdef SSR_GPU3D
                // The 3D on the graphics chip is drawn on this thread, between the turns of
                // SDL's drawing (see GPU3D_GLThread.h): what the emulation handed over at the end
                // of the last frame, in one turn (switching OpenGL contexts costs), before the
                // next frame starts (it needs the DS-resolution picture at once); anything
                // handed over during a frame (several frames at a time when fast forwarding)
                // while waiting for it.
                if (auto* gl = melonDS::GLThreadRenderer::Current) gl->Service();
#endif
                if (emuSpeed > 1 && pendingJob.battleRender)
                {
                    BattleRender(battleWide, pendingJob.wide, 0);
                    pendingJob.battleRender = false;
                }
                emuThread.Kick();
                drawFrame(pendingJob);
                pendingJob.valid = false;
#ifdef SSR_GPU3D
                if (melonDS::GLThreadRenderer::Current)
                    emuThread.WaitServicing([] { if (auto* gl = melonDS::GLThreadRenderer::Current) gl->Service(); });
                else
#endif
                emuThread.Wait();
                perfEmu += emuMs;
            }
            else
            {
                runFrames();
                if (pipelined) perfEmu += emuMs;
            }
            got = emuGot;
            perfDsFrames += emuSpeed;
            if (emuSpeed > 1) ffFrameMs = ffFrameMs > 0 ? ffFrameMs * 0.8 + 0.2 * emuMs / emuSpeed : emuMs / emuSpeed;
            // (Silent while the C-Gear's question is answered unseen.)
            if (cgearHidden && got > 0) std::fill(audioBuf.begin(), audioBuf.begin() + (size_t)got * 2, (int16_t)0);
        }
        else if (pendingJob.valid)
        {
            drawFrame(pendingJob);
            pendingJob.valid = false;
        }
        else if (ahead && aheadCount)
        {
            // (Not emulating, as while paused: the waiting pictures shown in turn.)
#ifdef __vita__
            while (aheadCount)
                presentDue(true);
            // Pace the paused/menu loop to ~60 Hz so Vita does not spin at 236 FPS
            // (which causes 4x nav auto-repeat and vitaGL CDRAM texture-update stalls).
            {
                const uint64_t now = SDL_GetPerformanceCounter();
                const uint64_t ft = (uint64_t)(paceTime * perfFreq);
                if (now < nextTick)
                {
                    const double left = (double)(nextTick - now) / perfFreq;
                    if (left > 0.0005) SleepPrecise(std::min(left, 0.025));
                }
                else if (now - nextTick > ft)
                {
                    nextTick = now;
                }
            }
#else
            while (aheadCount)
                if (!presentDue(false)) SleepPrecise(std::max(0.0002, secondsToTick()));
#endif
        }
        if(pokeActionJob)
        {
            const int result=pk_nds_call_status(pokeActionJob);
            if(result){if(result<0)say("PC ACTION CANCELLED - GAME SCENE CHANGED");pokeActionJob=0;}
        }
#ifdef __vita__
        // Throttle live companion polling to 0.5 Hz on Vita to keep 60 FPS headroom.
        if(!paused && companionProfile.supported && liveCompanionWanted() && frame%120==0)readCompanion();
#else
        if(!paused && companionProfile.supported && liveCompanionWanted() && frame%30==0)readCompanion();
#endif
        if(!paused && cfg.rewindMb && !opt.lockstep && frame%60==0)
        {
            try
            {
                rewindHistory.Limit((size_t)cfg.rewindMb*1024*1024);
                Savestate state;
                if(nds->DoSavestate(&state)&&!state.Error)
                {
                    state.Finish();
                    const auto* begin=(const unsigned char*)state.Buffer();
                    rewindHistory.Push(std::vector<unsigned char>(begin,begin+state.Length()));
                }
            }
            catch(const std::bad_alloc&){rewindHistory.Clear();cfg.rewindMb=0;say("REWIND DISABLED - NOT ENOUGH MEMORY");}
        }
        perfMark(1);
        sceneMark(-1);
        frame++;
#ifdef __SWITCH__
        if (frame == 300) SwitchPlatform::JitStarted();
#endif
        if (melonDS::WideGpuCurrent && ++WideGpuFrames == 600 && !WideGpuMarker.empty())
        {
            remove(WideGpuMarker.c_str());
            fprintf(stderr, "[widegpu] 600 frames: kept on\n");
        }
#ifdef SSR_GPU3D
        if (UseGpu3D && ++Gpu3DFrames == 600 && !Gpu3DMarker.empty())
        {
            remove(Gpu3DMarker.c_str());
            Gpu3DTrace("600 frames drawn: kept on");
        }
        // Test aid: SSR_GPU3D_TOGGLE=<frame> switches the 3D renderer there, as the menu does.
        static const uint32_t gpu3dToggleAt = getenv("SSR_GPU3D_TOGGLE") ? (uint32_t)atoi(getenv("SSR_GPU3D_TOGGLE")) : 0;
        if (gpu3dToggleAt && frame == gpu3dToggleAt) ApplyRenderer3D(*nds, !UseGpu3D);
#endif
        if (!holdScript) scriptClock++;

        // Test aid: SSR_PEEK="name=0xADDR>off>off;..." prints, every SSR_PEEK_EVERY frames (60), a
        // word of the console's memory, following pointers (each > reads the word at the address
        // so far and adds the offset after it), for test scripts that follow the game's state.
        static const char* peekSpec = getenv("SSR_PEEK");
        if (peekSpec && frame % (getenv("SSR_PEEK_EVERY") ? (uint32_t)atoi(getenv("SSR_PEEK_EVERY")) : 60u) == 0)
        {
            auto word = [&](uint32_t a) -> uint32_t {
                if (a < 0x02000000 || a >= 0x03000000) return 0;
                uint32_t v;
                memcpy(&v, &nds->MainRAM[a & nds->MainRAMMask], 4);
                return v;
            };
            std::string line = "[peek] " + std::to_string(frame);
            std::stringstream specs(peekSpec);
            std::string item;
            while (std::getline(specs, item, ';'))
            {
                const size_t eq = item.find('=');
                std::string name = eq == std::string::npos ? item : item.substr(0, eq);
                std::string expr = eq == std::string::npos ? item : item.substr(eq + 1);
                std::stringstream parts(expr);
                std::string part;
                uint32_t addr = 0;
                bool first = true;
                while (std::getline(parts, part, '>'))
                {
                    const uint32_t v = (uint32_t)strtoul(part.c_str(), nullptr, 0);
                    addr = first ? v : word(addr) + v;
                    first = false;
                }
                line += " " + name + "=" + std::to_string((int32_t)word(addr));
            }
            fprintf(stderr, "%s\n", line.c_str());
        }
        if (opt.traceFuncsAt.count(frame))
        {
            char name[64];
            snprintf(name, sizeof(name), "/funcs_%06u.txt", frame);
            std::ofstream out((opt.shotDir.empty() ? std::string(".") : opt.shotDir) + name);
            unsigned now = rc_current_frame();
            for (auto& tp : traceProbes)
                if (rc_probe_last_frame(tp.first) + 1 >= now) out << tp.second << "\n";
            if (funcWatchOn)
            {
                out.close();
                // SSR_FUNCS_WINDOW=<frames> widens the window (test aid: functions that run once a step).
                const char* window = getenv("SSR_FUNCS_WINDOW");
                funcWatch.Dump((opt.shotDir.empty() ? std::string(".") : opt.shotDir) + name, window ? (unsigned)atoi(window) : 1);
            }
        }

        if (opt.logSections)
        {
            static std::string lastActive;
            std::string active;
            for (u32 i = 0; i < rc_num_sections; i++)
                if (rc_section_last_frame[i] == rc_frame && strcmp(rc_sections[i].name, "main") && strcmp(rc_sections[i].name, "ITCM") &&
                    strcmp(rc_sections[i].name, "bios9"))
                    active += std::string(" ") + rc_sections[i].name;
            if (active != lastActive)
            {
                fprintf(stderr, "[sections] frame %u:%s\n", frame, active.c_str());
                lastActive = active;
            }
        }

        if (ref && !paused)
        {
            if (!TraceFailed && TracePos != TraceLog.size())
            {
                fprintf(stderr, "LOCKSTEP MISMATCH frame %u: recomp ran %lu instructions, interpreter %lu\n",
                    frame - 1, (unsigned long)TracePos, (unsigned long)TraceLog.size());
                TraceFailed = true;
            }
            if (TraceFailed) break;
            if (frame % 300 == 0)
                fprintf(stderr, "[lockstep] %u frames identical (%lu instructions in the last one)\n", frame, (unsigned long)TraceLog.size());
        }

        AutoFocus::BeginBlankFrame();
        const u32* top = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][singleView() ? 1 : 0].get();
        const u32* bot = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][singleView() ? 0 : 1].get();
        bool vitaBootSplashActive = false;
#ifdef __vita__
        if (vitaWaitingFirstVisual.load(std::memory_order_acquire))
        {
            if (!menu.open && rc_frame < 500 && AutoFocus::Blank(top) && AutoFocus::Blank(bot))
            {
                if (pipelined && frame > 2)
                {
                    pendingJob.top = top;
                    pendingJob.bot = bot;
                    pendingJob.frameNo = frame;
                    pendingJob.valid = true;
                }
                else
                {
                    const int bootDenom = nds->HLE7Enabled ? 95 : 345;
                    vitaSplash.Draw("STARTING ADVENTURE...", std::min(99, 58 + (int)(rc_frame * 41 / bootDenom)));
                }
                perfMark(2);
                vitaBootSplashActive = true;
            }
            else
            {
                vitaWaitingFirstVisual.store(false, std::memory_order_release);
                vitaSplash.ReleaseSplashTexture();
                audioStretch.Reset();
                if (audio) clearAudio();
                nextTick = SDL_GetPerformanceCounter();
            }
        }
#endif
        if (!vitaBootSplashActive)
        {
            DrawJob& job = ahead ? aheadJobs[(aheadHead + aheadCount) % 3] : pipelined ? pendingJob : nowJob;
#ifdef __vita__
            if (!VitaPlatform::HasDexRomPatch() && VitaDexPrompts::HasBar(bot) && appActive("Pokedex"))
            {
                auto& pixels = job.screenPixels[1];
                pixels.assign(bot, bot + 256 * 192);
                VitaDexPrompts::Draw(pixels.data(), cfg.controls, cfg.byLabel);
                bot = pixels.data();
            }
#endif
            // The two screens with their per-pixel layer flags, for the merged view.
            auto& renderer2d = static_cast<GPU2D::SoftRenderer&>(nds->GPU.GetRenderer2D());
            const int topUnit = topUnitOf();
            ScreenImage screenImages[6] = {
                { top, renderer2d.LayerFlags[topUnit], renderer2d.EdgeColour[topUnit], renderer2d.EdgeBlend[topUnit], renderer2d.EdgeFlat[topUnit] },
                { bot, renderer2d.LayerFlags[1 - topUnit], renderer2d.EdgeColour[1 - topUnit], renderer2d.EdgeBlend[1 - topUnit], renderer2d.EdgeFlat[1 - topUnit] },
                { g_dexCover[0], nullptr },
                { g_dexCover[1], nullptr },
                { g_dexPages[0], nullptr },
                { g_dexPages[1], nullptr },
            };
#ifdef __vita__
            {
                // When vitaGL replaces DS-res 3D (wideSkip), GPU3D_Soft fills ColorBuffer with a uniform
                // sentinel (0x1F010101) so 2D layer flags stay LAYER_3D. Mark Engine A's framebuffer as
                // non-blank whenever active 3D is visible and not fully faded by MasterBrightness so:
                //  1) Title screen does not drop out of side-by-side layout when "TOUCH TO START" blinks off;
                //  2) Overworld AutoFocus::Blank(top) exits in O(1) instead of scanning 49,152 cold pixels.
                const u32 dispA = nds->GPU.GPU2D_A.DispCnt;
                const u16 mbA = nds->GPU.GPU2D_A.MasterBrightness;
                const bool show3DA = ((dispA >> 16) & 3u) == 1u && (dispA & (1u << 8)) && (dispA & (1u << 3));
                const bool fullFadeA = ((mbA >> 14) == 1u || (mbA >> 14) == 2u) && (mbA & 0x1Fu) >= 16u;
                const bool wideSkippedA = nds->GPU.GPU3D.WideSkippedLastFrame ||
                    (rc_wide_replaces_ds3d && melonDS::Wide.FrontVitaGL && nds->GPU.GPU3D.RenderNumPolygons > 0);
                if (wideSkippedA && show3DA && !fullFadeA && renderer2d.LayerFlags[0])
                {
                    AutoFocus::SetWideNonBlank(topUnit == 0 ? top : bot);
                }
            }
#endif
            bool appBottom = false;
            for (const RcApp* app : focus.bottomApps)
                if (appActive(app->name)) appBottom = true;
            // The Vs. Recorder (overlay 40, not in the applications table): its title and menus are
            // all on the touch screen.
            if (sectionActive("OVY_40")) appBottom = true;
            {
            bool athlon = false;
            for (const RcApp* app : focus.athlonApps)
                if (appActive(app->name)) athlon = true;
            if (focus.AthlonBottom(athlon, top, bot)) appBottom = true;
            athlonNow = athlon;
            bool touchOnly = false;
            for (const RcApp* app : focus.touchOnlyApps)
                if (appActive(app->name)) touchOnly = true;
            for (int f : g_touchOnlyFuncs)
                if (funcWatch.Ran(f, 2)) touchOnly = true;
            touchOnlyNow = touchOnly;
            // The stick touch cursor came on for the course or the puzzle (the setting is off): say
            // how it is used, where there is no touch screen to tap instead.
            static bool prevAthlon = false;
            if ((athlon || touchOnly) && !prevAthlon && !cfg.padTouch && SDL_GetNumTouchDevices() == 0)
            {
                toast = "RIGHT STICK: MOVE THE CURSOR / LEFT TRIGGER: TOUCH";
                toastUntil = frame + 300;
            }
            prevAthlon = athlon || touchOnly;
        }
        appBottomNow = appBottom;
        {
            const unsigned last = rc_probe_last_frame(probeFieldMap);
            const unsigned now = rc_current_frame();
            fieldHeldByFade = last && last + 90 >= now && top && AutoFocus::Blank(top) && !appBottom;
        }
        if (funcWatchOn && funcWatch.IsRecompBacked()) funcWatch.SyncFromRecomp(rc_current_frame());
        const bool fieldNow = (rc_probe_last_frame(probeFieldMap) + 1 >= rc_current_frame() && rc_probe_last_frame(probeFieldMap)) ||
            (pt.on && funcWatchOn && funcWatch.Ran(pt.field, 16)) ||
            fieldHeldByFade;
        lastFieldForSpeed=fieldNow && !appBottom;
        for (u32 sec = 0; sec < rc_num_sections; sec++)
        {
            // (A section that misses a frame or two still counts as running; only a gap of
            // more than three frames starts the count again.)
            const unsigned last = rc_section_last_frame[sec];
            if (!last || last + 3 < rc_current_frame()) sectionStreak[sec] = 0;
            else if (last == rc_current_frame()) sectionStreak[sec]++;
        }
        if (sectionWithin("OVY_8", 0) && !sectionWithin("OVY_6", 0) && !sectionWithin("OVY_7", 0))
            battleSubmenuLast = rc_current_frame();
        if (top && bot && !paused) focus.Update(top, bot, fieldNow, appBottom);
        sceneMark(0);
        layout.swapped = focus.Swapped();
        // While the touch cursor is in use the bottom screen has to be big enough to aim at.
        if (!merged && focus.mode == 0 && frame < cursorShownUntil) layout.swapped = true;
        effectiveLayout.swapped = layout.swapped;
        LayoutRects(effectiveLayout, outW, outH, rects);
        // (Where the top screen is, until the menu opens: 3D RESOLUTION's preview sets a part of
        // the picture beside the same part of the DS's own.)
        if (!menu.open)
        {
            if (merged)
            {
                const MergedView v = MergedMakeView(outW, outH);
                canvas.baseX = (int)v.originX; canvas.baseY = (int)v.originY;
                canvas.baseW = (int)(256 * v.unit); canvas.baseH = (int)(192 * v.unit);
            }
            else
            {
                canvas.baseX = rects[0].x; canvas.baseY = rects[0].y; canvas.baseW = rects[0].w; canvas.baseH = rects[0].h;
            }
        }
        if (!paused)
        {
            // A new layout has to be asked for a few frames in a row before it replaces the
            // one on screen, so that the frames of a transition in which the game is between
            // two states do not flash a third layout. The battle panel stays longer: the
            // game stops polling it while its buttons animate between menus.
            const bool writing = saveWriting() || (pt.on && funcWatchOn && funcWatch.Ran(pt.saving, 8));
            fieldHeldBySave = writing && fieldActive();
            Scene picked = funcWatchOn ? pickSceneBw2(view.width, screenImages)
                                       : pickScene(frame < cursorShownUntil, view.width, screenImages);
            if (funcWatchOn) bw1.Adjust(picked, view.width, screenImages); // Pokemon Black and White
            // A whole screen shown alone whose sides are one colour, not black (a fade to white:
            // the starter chosen, whiting out and its message on white) fills the view with that
            // colour instead of a 4:3 square with black bars beside it.
            // (SoulSilver and HeartGold: the Black games have layouts of their own for theirs.)
            if (!funcWatchOn && picked.items.size() == 1 && !picked.wide && picked.bgScreen < 0)
            {
                const Element& el = picked.items[0];
                if (el.screen >= 0 && el.sx == 0 && el.sy == 0 && el.sw == 256 && el.sh == 192 && screenImages[el.screen].pixels)
                {
                    const uint32_t* px = screenImages[el.screen].pixels;
                    const uint32_t c0 = px[0] & 0xFFFFFF;
                    bool uniform = c0 != 0;
                    for (int y = 0; y < 192 && uniform; y++)
                        for (int x : { 0, 1, 2, 3, 252, 253, 254, 255 })
                            if ((px[y * 256 + x] & 0xFFFFFF) != c0)
                            {
                                uniform = false;
                                break;
                            }
                    if (uniform)
                    {
                        picked.bgScreen = el.screen;
                        picked.bgX = 0;
                        picked.bgY = 0;
                    }
                }
            }
            // An application's own layout stays while it fades out: the game is still ending it
            // (and its picture is still what is on the screens) when only a general layout
            // would be chosen, until the overworld runs again or a moment has passed.
            {
                static Scene lastApp;
                static uint32_t lastAppFrame = 0;
                static const char* const appScenes[] = { "bag", "summary", "phone", "pc-box", "map", "pokedex",
                    "pokedex-cover", "pokedex-list", "pokedex-page", "mart", "naming" };
                // (Platinum's own: frontend/platinum.h.)
                const bool isApp = std::any_of(std::begin(appScenes), std::end(appScenes),
                    [&](const char* n) { return !strcmp(picked.name, n); }) || (pt.on && PtFuncs::AppScene(picked.name));
                const bool generic = !strcmp(picked.name, "top") || !strcmp(picked.name, "bottom") || !strcmp(picked.name, "spread");
                if (isApp)
                {
                    lastApp = picked;
                    lastAppFrame = frame;
                }
                else if (generic && lastAppFrame && frame - lastAppFrame < 90 && !fieldNow && !appBottomNow &&
                         !(pt.on && funcWatch.Ran(pt.field, 2)))
                    // (Not when another application has started, e.g. the party after a summary;
                    // nor once Platinum's overworld runs, which fieldNow, from SoulSilver's code,
                    // doesn't see: after CONTINUE the Journal's layout, 4:3, stayed over the
                    // overworld for a second and a half.)
                    picked = lastApp;
                else if (!generic)
                    lastAppFrame = 0;
            }
            // With the X menu open the game covers the bottom of the overworld with a strip
            // that points at the other screen. It means nothing here, so the layers it is
            // drawn on are left out and the overworld shows through.
            {
                int topUnit = topUnitOf();
                // The strip of the X menu on the top screen: 2D across the full width of its
                // lower rows, with the 3D world above it.
                const uint8_t* tf = screenImages[0].flags;
                auto is2D = [&](int x, int y) { uint8_t c = LayerClass(tf[y * 256 + x]); return c != LAYER_3D && c != LAYER_BACKDROP; };
                // Only while the overworld's code is what is running: a battle's opening has
                // the same shape on screen.
                const bool strip = tf && sectionActive("field") && !sectionActive("OVY_12") &&
                    is2D(0, 152) && is2D(255, 152) && is2D(0, 189) && is2D(255, 189) && LayerClass(tf[170 * 256 + 128]) == LAYER_OBJ &&
                    LayerClass(tf[60 * 256 + 128]) == LAYER_3D && LayerClass(tf[100 * 256 + 20]) == LAYER_3D;
                if (probeActive(probeStartMenu) || appBottomNow) lastMenuishFrame = frame;
                if (probeActive(probeStartMenu) && fieldActive()) menuReturn = 0;
                else if (strip && merged && lastMenuishFrame && frame - lastMenuishFrame < 180)
                    menuReturn = 30;
                else if (menuReturn > 0) menuReturn--;
                bool menuOpen = merged && ((probeActive(probeStartMenu) && fieldActive()) || menuReturn > 0);
                rc_hide_layers[topUnit] = menuOpen ? 0x18 : 0;
                rc_hide_layers[1 - topUnit] = 0;
            }
            // The start menu, the layouts of the applications opened from it, and the plain
            // bottom screen (the party).
            auto menuScene = [&](const char* n) {
                static const char* const names[] = { "start-menu", "bottom", "bag", "summary", "phone", "pc-box", "map",
                    "pokedex", "pokedex-cover", "pokedex-list", "pokedex-page", "mart", "naming" };
                return std::any_of(std::begin(names), std::end(names), [&](const char* m) { return !strcmp(n, m); }) ||
                    (pt.on && PtFuncs::AppScene(n));
            };
            static std::string shownName, pendingName;
            static int pending = 0;
            if (writing && !shownName.empty())
                // The layout on screen stays until the save is written (see probeSaveWrite).
                pending = 0;
            else if (shownName.empty() || shownName == picked.name ||
                // (Back from a menu to the X menu: at once, not the menu's layout over the X menu's
                // screens for a few frames.)
                (!strcmp(picked.name, "start-menu") && menuScene(shownName.c_str())) ||
                // (To the Pokedex's closed cover from its other layouts: at once, or the list's cut
                // the closing cover into pieces for a few frames.)
                (!strcmp(picked.name, "pokedex-cover") && !shownName.compare(0, 7, "pokedex")) ||
                // Between menus, with both screens black nothing on screen changes, so the new
                // layout can take over at once and is in place when the picture fades in.
                // (Not around battles: there the timing of the layouts decides which buttons
                // are on screen.)
                (AutoFocus::Blank(top) && AutoFocus::Blank(bot) && !sectionActive("OVY_12") && !sectionActive("OVY_8") &&
                 (menuScene(picked.name) || menuScene(shownName.c_str()))))
            {
                scene = picked;
                shownName = picked.name;
                pending = 0;
            }
            else
            {
                if (pendingName != picked.name) pending = 0;
                pendingName = picked.name;
                int need = (shownName == "bottom" && fieldNow) ||
                    pendingName == "battle-submenu" ||
                    (shownName == "battle-submenu" && pendingName.compare(0, 6, "battle") == 0) ? 1 :
                    shownName == "battle-menu" && (pendingName == "top" || pendingName == "battle") ? 40 :
                    (shownName == "starter" || shownName == "intro") && pendingName == "top" ? 16 : 4;
                if (++pending >= need)
                {
                    scene = picked;
                    shownName = picked.name;
                    pending = 0;
                }
                else if (pendingName.compare(0, 6, "battle") != 0)
                {
                    // Held while the next layout (not another of the battle's) waits its turn:
                    // without its holes and the pieces drawn elsewhere (Black 2's HP boxes), which
                    // belong to the screen they were made for. A battle fading out into an
                    // evolution showed the evolution's world through the holes.
                    for (Element& el : scene.items) el.holeCount = 0;
                    scene.items.erase(std::remove_if(scene.items.begin(), scene.items.end(),
                        [](const Element& el) { return el.wideOnly; }), scene.items.end());
                }
            }
        }
        MergedPrepareEdgeWindows(scene, screenImages);
        sceneMark(1);
        // Black 2: a picture in 2D covering the world (the Surf and Fly cut-ins) is shown at 4:3:
        // continuing it beside the screen would only make streaks.
        // (Back to wide only after 10 frames without one: the cut-in's flashes come in between.)
        if (funcWatchOn)
        {
            static uint32_t pictureFrame = 0;
            if (scene.wide && MergedEdgesArePicture(scene, screenImages)) pictureFrame = frame ? frame : 1;
            // Screens drawn on below their last line (Scene::extraRows): copies with the rows
            // added, two of each in turn (the pipeline shows one while the next is made).
            for (int s = 0; s < 2; s++)
            {
                const int extra = std::max(scene.extraRows[s], 0), skip = scene.redrawSkip[s];
                if ((extra <= 0 && skip < 0) || !screenImages[s].pixels) continue;
                static std::vector<uint32_t> tallPx[2][2];
                static std::vector<uint8_t> tallFlags[2][2];
                std::vector<uint32_t>& px = tallPx[s][frame & 1];
                std::vector<uint8_t>& fl = tallFlags[s][frame & 1];
                px.assign((size_t)256 * (192 + extra), 0);
                fl.assign((size_t)256 * (192 + extra), 0);
                memcpy(px.data(), screenImages[s].pixels, 256 * 192 * 4);
                if (screenImages[s].flags) memcpy(fl.data(), screenImages[s].flags, 256 * 192);
                const int unitNum = s == 0 ? topUnit : 1 - topUnit;
                if (skip >= 0)
                {
                    // Drawn again without the layers left out (and the list's scroll undone);
                    // the sprites kept as they were (moved with the scroll).
                    int unscroll = 0;
                    if (scene.redrawUnscroll[s] >= 0)
                    {
                        auto& r2d = static_cast<GPU2D::SoftRenderer&>(nds->GPU.GetRenderer2D());
                        unscroll = r2d.LineScroll[unitNum][0][scene.redrawUnscroll[s] & 3][1] & 511;
                        if (unscroll >= 256) unscroll -= 512;
                    }
                    std::vector<uint32_t> again((size_t)256 * (192 + extra));
                    std::vector<uint8_t> againFlags((size_t)256 * (192 + extra));
                    if (RenderScreenRows(*nds, unitNum, 0, 192 + extra, again.data(), againFlags.data(), skip, unscroll))
                    {
                        const size_t n = again.size();
                        // The sprites seen at each place of the unscrolled list (the saved game's
                        // character on Black's card, scrolled off the top of the screen as the
                        // cursor goes down the list, is shown as it was last seen).
                        static std::vector<uint32_t> spriteSeen[2];
                        static std::vector<uint8_t> spriteSeenFlags[2];
                        if (spriteSeen[s].size() != n)
                        {
                            spriteSeen[s].assign(n, 0);
                            spriteSeenFlags[s].assign(n, 0);
                        }
                        for (size_t i = 0; i < n; i++)
                        {
                            // (A sprite drawn at row y shows at row y + unscroll.)
                            const long src = (long)i - (long)unscroll * 256;
                            if (src >= 0 && src < 256 * 192)
                            {
                                const bool sprite = LayerClass(fl[src]) == LAYER_OBJ;
                                spriteSeenFlags[s][i] = sprite ? fl[src] : 0;
                                spriteSeen[s][i] = px[src];
                                if (!sprite) continue;
                                again[i] = px[src];
                                againFlags[i] = fl[src];
                            }
                            else if (spriteSeenFlags[s][i])
                            {
                                again[i] = spriteSeen[s][i];
                                againFlags[i] = spriteSeenFlags[s][i];
                            }
                        }
                        for (size_t i = 0; i < n; i++)
                        {
                            px[i] = again[i];
                            fl[i] = againFlags[i];
                        }
                    }
                }
                else if (!RenderBelowScreen(*nds, unitNum, extra, px.data() + 256 * 192, fl.data() + 256 * 192))
                    for (int r = 0; r < extra; r++) // (the last line, repeated)
                        memcpy(px.data() + 256 * (192 + r), screenImages[s].pixels + 256 * 191, 256 * 4);
                screenImages[s].pixels = px.data();
                screenImages[s].flags = fl.data();
                screenImages[s].edge = nullptr;
                screenImages[s].edgeBlend = nullptr;
                screenImages[s].edgeFlat = nullptr;
            }
            scene.narrow = scene.wide && pictureFrame && frame - pictureFrame < 10;
        }
#ifdef __vita__
        {
            bool subNeeded = opt.headless || opt.lockstep || !merged || singleView() || menu.open ||
                topUnit != 0 || appBottomNow || !fieldNow || touching ||
                std::strcmp(scene.name, "top") != 0 ||
                std::any_of(std::begin(probeChoice), std::end(probeChoice), probeActive) ||
                probeActive(probeListMenu) ||
                std::any_of(std::begin(probeSave), std::end(probeSave), probeActive) ||
                probeActive(probeStartMenu) || probeActive(probeStartMenuWait) ||
                probeActive(probeMart) || probeActive(probeBattleInput) ||
                menuReturn > 0 || shoesStep > 0 || focus.wantBottom || focus.manualFlip ||
                (!pt.on && !shoesSeen && (frame & 15) == 0);
            if (!subNeeded)
                for (const Element& el : scene.items)
                    if (el.screen == 1) { subNeeded = true; break; }
            rc_skip_sub2d = !subNeeded;
            melonDS::GPU2D::rc_edge_unit = (!merged || scene.items.empty() || scene.items[0].screen != 0) ? -1 : topUnit;
            static int wideSteadyFrames = 0;
            bool extraTopItem = false;
            for (size_t ii = 1; ii < scene.items.size(); ii++)
                if (scene.items[ii].screen == 0) { extraTopItem = true; break; }
            const u32 dispA = nds->GPU.GPU2D_A.DispCnt;
            const bool show3D = ((dispA >> 16) & 3) == 1 && (dispA & (1 << 8)) && (dispA & (1 << 3));
            const bool vitaGlActive = melonDS::VitaGLWide::IsEnabled();
            const bool wideReadyNow = (vitaGlActive
                    ? ((wideFrames >= 1) && melonDS::Wide.FrontVitaGL)
                    : ((wideFrames > 3) && (melonDS::Wide.Front || melonDS::Wide.FrontVitaGL))) &&
                melonDS::Wide.FrontW > 0 && melonDS::Wide.FrontH > 0 && show3D && !scene.edgeFill;
            const bool fieldWideLayout = !opt.headless && !opt.lockstep && merged && !singleView() &&
                (fieldNow || menuReturn > 0 || (pt.on && funcWatchOn && funcWatch.Ran(pt.starter, 4))) &&
                topUnit == 0 && !appBottomNow && !extraTopItem && !menu.open &&
                std::strncmp(scene.name, "battle", 6) != 0 &&
                scene.wide && !scene.narrow && !scene.edgeFill &&
                !scene.items.empty() && scene.items[0].screen == 0;
            const bool wideReplacesNow = fieldWideLayout && wideReadyNow;
            const int engAScreen = topUnit == 0 ? 0 : 1;
            bool engAVisible = false;
            for (const Element& el : scene.items)
                if (el.screen == engAScreen) { engAVisible = true; break; }
            const bool sceneReplacesNow = sceneGpu3d && sceneGpuAllowed(false) && wideFrames >= 1 &&
                melonDS::Wide.FrontVitaGL && engAVisible;
            const bool battleReplacesNow = battleGpu3d && sceneGpuAllowed(true) && wideFrames >= 1 &&
                melonDS::Wide.FrontVitaGL && topUnit == 0;
            const bool bagReplacesNow = bagGpu3d && sceneGpuAllowed(true) && wideFrames >= 1 &&
                melonDS::Wide.FrontVitaGL && engAVisible;
            // Pre-arm VitaGL replacement immediately on known 3D VitaGL scenes (Title / Field / Battle / Bag)
            // even on Frame 0 before wideFrames >= 1 latches, eliminating the 1-2 frame CPU SoftRenderer
            // wakeup spike (126.8 ms Intro->Title transition in SS #5) and cold Bag entry stalls.
            const bool preArmVitaGl = vitaGlActive && show3D &&
                ((!scene.edgeFill && (fieldWideLayout || (sceneGpu3d && sceneGpuAllowed(false) && engAVisible))) ||
                 (battleGpu3d && sceneGpuAllowed(true) && topUnit == 0) ||
                 (bagGpu3d && sceneGpuAllowed(true) && engAVisible));
            const bool softKeepWide = !opt.headless && !opt.lockstep && merged && !singleView() &&
                !menu.open && !appBottomNow && std::strncmp(scene.name, "battle", 6) != 0 && !scene.edgeFill &&
                !bagGpu3d && !isSummaryScene;
            if (wideReplacesNow || sceneReplacesNow || battleReplacesNow || bagReplacesNow || preArmVitaGl)
            {
                if (wideSteadyFrames < 4) wideSteadyFrames++;
            }
            else if (vitaGlActive && softKeepWide && wideSteadyFrames >= 2)
            {
                // 1-2 frame grace against transient fieldNow/scene.wide/show3D/FrontVitaGL flickers
                // on overworld zone crossings (drops immediately on battle/bag/menu/subscreen entry).
                wideSteadyFrames--;
            }
            else
            {
                wideSteadyFrames = 0;
            }
            rc_wide_replaces_ds3d = vitaGlActive ? (wideSteadyFrames >= 1) : (wideSteadyFrames >= 2);
            melonDS::rc_wide_3d_transparent = rc_wide_replaces_ds3d &&
                (battleReplacesNow || bagReplacesNow ||
                 (vitaGlActive && ((battleGpu3d && sceneGpuAllowed(true) && topUnit == 0) ||
                                   (bagGpu3d && sceneGpuAllowed(true) && engAVisible))));
            static int topHiddenSteady = 0;
            bool topItemUsed = (scene.bgScreen == 0) || scene.wide || scene.edgeFill;
            for (const Element& el : scene.items)
                if (el.screen == 0) { topItemUsed = true; break; }
            const bool topHiddenNow = !opt.headless && !opt.lockstep && merged && !singleView() &&
                !menu.open && topUnit == 0 && !topItemUsed;
            if (topHiddenNow) { if (topHiddenSteady < 4) topHiddenSteady++; }
            else topHiddenSteady = 0;
            rc_top_hidden_skip_3d = (topHiddenSteady >= 2);
        }
#endif
        if (opt.logSections)
        {
            static bool lastNarrow = false;
            if (scene.narrow != lastNarrow) fprintf(stderr, "[wide] frame %u: %s\n", frame, scene.narrow ? "4:3 (a 2D picture covers the edges)" : "wide again");
            lastNarrow = scene.narrow;
            static std::string lastScene;
            if (lastScene != scene.name)
            {
                lastScene = scene.name;
                fprintf(stderr, "[scene] frame %u: %s\n", frame, lastScene.c_str());
                g_sceneShots.insert(frame);
                g_sceneShots.insert(frame + 2);
                g_sceneShots.insert(frame + 20);
            }
        }

        // Fast forward runs several DS frames in one go, and each one produces a frame of
        // sound. Playing all of it in that one moment would rush the music and raise its pitch.
        // It is played at its normal speed and pitch instead, a stretch at a time, never more
        // than about two seconds behind the picture (FastForwardAudio). Letting go drops what
        // waits. Keep the short device queue (normally about 100 ms) playing so the next samples
        // have time to arrive; clearing it here creates a hole in playback. A battle has its own
        // music: when one starts or ends, what waits is dropped so that track starts with the
        // battle instead of waiting behind whatever was playing before it.
        const bool audioFastForward = speed > 1;
        if (audioFastForward != audioWasFastForward)
        {
            // The fast-forward backlog and live audio are different timelines. Discard
            // buffered overlap pieces and timing measurements when changing between them.
            audioStretch.Reset();
            audioSlow = 1.0;
            audioTick = 0;
            audioWasFastForward = audioFastForward;
        }
        const bool inBattle = std::strncmp(scene.name, "battle", 6) == 0;
        if (speed > 1 && inBattle != ffInBattle && !ffAudio.Empty())
        {
            ffAudio.Clear();
            if (audio) clearAudio();
        }
        ffInBattle = inBattle;
        // Opt-in timing evidence distinguishes fast emulation from uneven rendered frames.
        static const bool battleTiming = getenv("SSR_BATTLE_TIMING") != nullptr;
        if (battleTiming)
        {
            static std::string timingScene;
            static double timingStart = 0;
            static unsigned timingFrame = 0, timingInterp = 0;
            const double now = perfNow();
            const unsigned current = rc_frame;
            const unsigned generated = nds->GPU.GPU3D.InterpolatedFrames;
            if (paused || timingScene != scene.name || !timingStart || current < timingFrame)
            {
                timingScene = scene.name; timingStart = now;
                timingFrame = current; timingInterp = generated;
            }
            else if (current - timingFrame >= 120)
            {
                const double elapsed = now - timingStart;
                fprintf(stderr, "[battle-timing] scene=%s ds_frames=%u elapsed_ms=%.1f ds_fps=%.2f speed=%d interpolation=%d generated=%u\n",
                    timingScene.c_str(), current - timingFrame, elapsed,
                    elapsed > 0 ? (current - timingFrame) * 1000.0 / elapsed : 0.0,
                    speed, cfg.fps60 ? 1 : 0, generated - timingInterp);
                timingStart = now; timingFrame = current; timingInterp = generated;
            }
        }

        const bool steadyMusic = speed > 1 && emuMusicGot > 0;
        if (steadyMusic)
        {
            // (The song at its own speed, from the copy that only plays it: nothing waits.)
            if (!ffAudio.Empty()) ffAudio.Clear();
            got = std::min(emuMusicGot, (int)(audioBuf.size() / 2));
            memcpy(audioBuf.data(), musicBuf.data(), (size_t)got * 4);
        }
        else if (speed > 1)
        {
            ffAudio.Push(audioBuf.data(), got, 48000);
            got = ffAudio.Pull(audioBuf.data(), frameTime, 48000, (int)(audioBuf.size() / 2));
        }
        else if (!ffAudio.Empty()) ffAudio.Clear();

        // (Tests, FULLDEX_AUDIO_RAW=file: what is heard, before the volume, as 16-bit stereo at 48000.)
        {
            static FILE* raw = getenv("FULLDEX_AUDIO_RAW") ? fopen(getenv("FULLDEX_AUDIO_RAW"), "wb") : nullptr;
            if (raw && got > 0) fwrite(audioBuf.data(), 4, (size_t)got, raw);
        }
        if (audio && got > 0)
        {
            // How much longer than a DS frame the frames are taking: above full speed's 1 the
            // sound is stretched to match (see AudioStretch), steered towards 100 ms of sound
            // waiting in the queue. Averaged over about a second, so that frames that come
            // quicker and slower in turn do not make the music speed up and slow down with
            // them (the queue takes up the difference).
            const uint64_t t = SDL_GetPerformanceCounter();
            if (audioTick)
            {
                const double dt = (double)(t - audioTick) / perfFreq;
                if (dt < 0.50)
                {
                    const double inst = std::min(dt / frameTime, 4.0);
                    const double alpha = inst > audioSlow ? 0.15 : 0.04;
                    audioSlow += (inst - audioSlow) * alpha;
                }
            }
            audioTick = t;
#ifdef __vita__
            SDL_LockAudioDevice(audio);
            const int queued = vitaAudio.Queued();
            constexpr int queueLimit = VitaAudioQueue::Capacity;
            const double slowdown = speed == 1 || steadyMusic ? vitaAudio.Slowdown(audioSlow) : 1.0;
            SDL_UnlockAudioDevice(audio);
#else
            const int queued = (int)SDL_GetQueuedAudioSize(audio) / 4;
            constexpr bool primed = true;
            constexpr int queueTarget = 4800;
            constexpr int queueLimit = 48000 / 4;
            const double slowdown = primed && (speed == 1 || steadyMusic) ? AudioQueueSlowdown(audioSlow, queued, queueTarget) : 1.0;
#endif
            audioOut.clear();
            audioStretch.Process(audioBuf.data(), got, slowdown, audioOut);
            // VOLUME: scaled here, after the game's own mixing (silence at OFF, still queued, so
            // the timing the queue gives stays the same).
            if (cfg.ffMute && speed > 1)
                std::fill(audioOut.begin(), audioOut.end(), (int16_t)0); // (FAST FORWARD SOUND off)
            else if (cfg.volume < 100)
                for (int16_t& v : audioOut) v = (int16_t)(v * cfg.volume / 100);
            // Drop audio rather than let latency grow if the queue backs up.
            if (queued < queueLimit && !audioOut.empty())
            {
#ifdef __vita__
                SDL_LockAudioDevice(audio);
                vitaAudio.Push(audioOut.data(), (int)audioOut.size() / 2);
                SDL_UnlockAudioDevice(audio);
#else
                SDL_QueueAudio(audio, audioOut.data(), (Uint32)(audioOut.size() * 2));
#endif
            }
        }
        if (opt.audioStats && got > 0)
        {
            for (int i = 0; i < got * 2; i++)
            {
                int v = abs(audioBuf[i]);
                if (v > AudioPeak) AudioPeak = v;
                AudioSumSq += (double)audioBuf[i] * audioBuf[i];
            }
            AudioSamples += (uint64_t)got * 2;
            // (Every 300 frames with FULLDEX_SOUND_LOG: how loud, and which hardware channels play,
            // each as channel:format:volume/shift; for finding music the menus do not reach.)
            static double windowSq = 0; static uint64_t windowN = 0;
            for (int i = 0; i < got * 2; i++) windowSq += (double)audioBuf[i] * audioBuf[i];
            windowN += (uint64_t)got * 2;
            if (gameMusic.Log && frame % 300 == 0 && windowN)
            {
                std::string channels;
                for (int c = 0; c < 16; c++)
                {
                    const u32 cnt = nds->SPU.Read32(0x04000400 + c * 16);
                    if (!(cnt & 0x80000000)) continue;
                    channels += " " + std::to_string(c) + ":" + std::to_string((cnt >> 29) & 3) + ":" + std::to_string(cnt & 0x7F) + "/" + std::to_string((cnt >> 8) & 3);
                }
                fprintf(stderr, "[audio] frame %u rms %.0f channels%s\n", frame, std::sqrt(windowSq / windowN), channels.c_str());
                windowSq = 0; windowN = 0;
            }
        }

        if (opt.countChanges && top)
        {
            static uint64_t lastTop = 0;
            uint64_t h = Fnv1a(top, 256 * 192 * 4);
            if (h != lastTop) TopChanges++;
            lastTop = h;
        }

        if (opt.posEvery && frame % opt.posEvery == 0)
        {
            // sFieldSysPtr -> location (map id) and playerAvatar -> mapObject -> current tile.
            auto rd = [&](uint32_t a) -> uint32_t {
                if (a < 0x02000000 || a >= 0x02400000) return 0;
                uint32_t v;
                memcpy(&v, nds->MainRAM + (a & nds->MainRAMMask), 4);
                return v;
            };
            uint32_t fs = rd(0x021D4158), loc = rd(fs + 0x20), obj = rd(rd(fs + 0x40) + 0x30);
            printf("pos %u map %u x %u z %u\n", frame, rd(loc), rd(obj + 0x64), rd(obj + 0x6C));
        }
        if (opt.hashEvery && frame % opt.hashEvery == 0)
        {
            uint64_t fb = Fnv1a(top, 256 * 192 * 4);
            fb = Fnv1a(bot, 256 * 192 * 4, fb);
            uint64_t ram = Fnv1a(nds->MainRAM, nds->MainRAMMask + 1);
            printf("frame %u fb %016llx ram %016llx pc9 %08x pc7 %08x\n", frame,
                (unsigned long long)fb, (unsigned long long)ram, nds->ARM9.R[15], nds->ARM7.R[15]);
        }

        sceneMark(2);
        // Overlay: touch cursor, status message, pause menu.
        bool overlayUsed = false;
        bool liveUsed = false;
        // The pause menu, nothing in it moving, drawn again only when something may have changed:
        // any input, its page or row, the frosted picture behind it, and twice a second for what
        // changes by itself (the music playing, achievements arriving). Drawn every frame, the
        // Switch spent most of each frame on it and the menu answered slowly.
        static unsigned menuDrawnEvents = ~0u;
        static uint32_t menuDrawnTicks = 0;
        static std::string menuDrawnKey;
        bool menuKeep = false;
        if (menu.open)
        {
            char mk[160];
#ifdef __vita__
            const uint32_t toastKey = (frame < toastUntil) ? toastUntil : 0u;
            snprintf(mk, sizeof(mk), "%d %d %d%d%d%d%d%d %dx%d %llx %lu %d %lu %u", menuPage, menu.selected, nav.up, nav.down, nav.left, nav.right, nav.accept,
                nav.back, outW, outH, (unsigned long long)canvas.BackdropSig(), (unsigned long)canvas.dsTop.size(), capturing, (unsigned long)menu.items.size(), toastKey);
            const bool needPeriodicRefresh =
                (menuPage == PAGE_KEYS && capturing >= 0) ||
                ((menuPage == PAGE_RA || menuPage == PAGE_RA_LIST || menuPage == PAGE_RA_DETAIL) && Achievements::Busy());
            const bool timeOk = !needPeriodicRefresh || (SDL_GetTicks() - menuDrawnTicks < 500);
            menuKeep = menuDrawnKey == mk && menuDrawnEvents == menuEvents && timeOk && canvas.w == outW && canvas.h == outH &&
                canvas.Dirty();
#else
            snprintf(mk, sizeof(mk), "%d %d %d%d%d%d%d%d %dx%d %llx %lu %d %lu", menuPage, menu.selected, nav.up, nav.down, nav.left, nav.right, nav.accept,
                nav.back, outW, outH, (unsigned long long)canvas.BackdropSig(), (unsigned long)canvas.dsTop.size(), capturing, (unsigned long)menu.items.size());
            const bool timeOk = SDL_GetTicks() - menuDrawnTicks < 500;
            menuKeep = menuDrawnKey == mk && menuDrawnEvents == menuEvents && timeOk && canvas.w == outW && canvas.h == outH &&
                canvas.Dirty() && frame >= toastUntil;
#endif
            if (!menuKeep) { menuDrawnKey = mk; menuDrawnEvents = menuEvents; menuDrawnTicks = SDL_GetTicks(); }
        }
        else menuDrawnKey.clear();
        // The top right corner, below the on-screen R button when those controls are shown
        // (their top row ends at 12% of the height).
        int cornerY = touchPadUsed && touchPad.visible ? outH * 13 / 100 : 0;
        int cornerInset = 0;
#ifdef __ANDROID__
        // Full-screen phones may have rounded corners or a camera cutout on either side.
        cornerInset = std::max(4, outW / 20);
        cornerY = std::max(cornerY, outH / 20);
#endif
        if (cfg.showFps && !opt.headless && renderer)
        {
            const int sc = outH / 240 < 1 ? 1 : outH / 240;
            const int th = 13 * sc;
            if (!fpsTex || shownFps != fpsDrawnVal || outW != fpsDrawnOutW || outH != fpsDrawnOutH || cornerY != fpsDrawnCornerY)
            {
                const std::string text = std::to_string(shownFps) + " FPS";
                const int tw = Canvas::TextWidth(text, sc) + 8 * sc;
                fpsCanvas.Resize(tw, th);
                fpsCanvas.Clear();
                fpsCanvas.Fill(0, 0, tw, th, 0xC0000000);
                fpsCanvas.Text(4 * sc, 3 * sc, text, sc, 0xFFFFFFFF);
                if (!fpsTex || fpsTexW != tw || fpsTexH != th)
                {
                    if (fpsTex) SDL_DestroyTexture(fpsTex);
                    fpsTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, tw, th);
                    if (fpsTex) SDL_SetTextureBlendMode(fpsTex, SDL_BLENDMODE_BLEND);
                    fpsTexW = tw;
                    fpsTexH = th;
                }
                if (fpsTex) SDL_UpdateTexture(fpsTex, nullptr, fpsCanvas.px.data(), tw * 4);
                fpsDst = { outW - cornerInset - tw, cornerY, tw, th };
                fpsDrawnVal = shownFps;
                fpsDrawnOutW = outW;
                fpsDrawnOutH = outH;
                fpsDrawnCornerY = cornerY;
            }
            cornerY += th;
            fpsBadgeActive = (fpsTex != nullptr);
        }
        else
        {
            fpsBadgeActive = false;
        }
        const double menuT0 = perfNow();
        shoesRect[2] = 0;
        shoesBadgeActive = false;
        if (menuKeep) overlayUsed = true; // (the canvas as it is, and its texture as it was filled)
        else
        {
        const SDL_Rect cursorRect = merged
            ? SDL_Rect { (int)view.originX, (int)view.originY, (int)(256 * view.unit), (int)(192 * view.unit) }
            : rects[1];
        const bool cursorOn = (frame < cursorShownUntil && cursorRect.w > 0 && !paused);
        const bool shoesMenuOn = (merged && shoesSeen && !paused && !strcmp(scene.name, "start-menu") && scene.items.size() >= 2);
        const bool shoesUseTex = (shoesMenuOn && !opt.headless && renderer != nullptr);
        const bool ptDexOn = (merged && !paused && g_ptDexBtns && !pads.Empty() && !(touchPadUsed && touchPad.visible));
        const bool toastOn = (frame < toastUntil);
        const bool needMainCanvas = menu.open || cursorOn || (speed > 1) || (shoesMenuOn && !shoesUseTex) || ptDexOn || toastOn;
        if (needMainCanvas)
        {
            canvasStale = true;
            canvas.Resize(outW, outH);
            if (!menu.open) canvas.Clear(); // (an open menu covers the whole canvas: its backdrop first)
        }
        if (cursorOn)
        {
            int cx = cursorRect.x + (int)(cursorX * cursorRect.w / 256);
            int cy = cursorRect.y + (int)(cursorY * cursorRect.h / 192);
            int arm = cursorRect.w / 40 + 3;
            int t = outH / 360 + 1;
            canvas.Fill(cx - arm - 1, cy - t - 1, arm * 2 + 3, t * 2 + 3, 0xFF000000);
            canvas.Fill(cx - t - 1, cy - arm - 1, t * 2 + 3, arm * 2 + 3, 0xFF000000);
            canvas.Fill(cx - arm, cy - t, arm * 2 + 1, t * 2 + 1, curPress ? 0xFFFFD75E : 0xFFFFFFFF);
            canvas.Fill(cx - t, cy - arm, t * 2 + 1, arm * 2 + 1, curPress ? 0xFFFFD75E : 0xFFFFFFFF);
            overlayUsed = true;
        }
        if (speed > 1)
        {
            int sc = outH / 240 < 1 ? 1 : outH / 240;
            canvas.Text(outW - cornerInset - Canvas::TextWidth(">>", sc) - 4 * sc, cornerY + 4 * sc, ">>", sc, 0xFFFFFFFF);
            overlayUsed = true;
        }
#if defined(__ANDROID__) && !defined(SSR_PC_LAUNCHER)
        if (!updateSaid && UpdateCheck::g_done)
        {
            updateSaid = true;
            if (!UpdateCheck::g_newer.empty())
            {
                say("VERSION " + UpdateCheck::g_newer + " IS OUT - REBUILD THE APP ON YOUR PC");
                toastUntil = frame + 600;
            }
        }
#endif
        // SoulSilver and HeartGold: the Running Shoes button beside the X menu (see shoesPix),
        // left of the menu's panel at its foot, its button named under it.
        if (shoesMenuOn)
        {
            const Element& panel = scene.items.back();
            const float sc = panel.scale;
            const float w = SHOES_W * sc, h = SHOES_H * sc;
            const float x = panel.dx - w - 6, y = panel.dy + 192 * sc - h - 14;
            shoesRect[0] = x; shoesRect[1] = y; shoesRect[2] = w; shoesRect[3] = h;
            const int ox = (int)(view.originX + x * view.unit), oy = (int)(view.originY + y * view.unit);
            const int ow = (int)(w * view.unit), oh = (int)(h * view.unit);
            const int tsc = std::max(1, outH / 360);
            const std::string label = std::string(pads.Empty() ? Controls::KeyName(cfg.controls.Key(Controls::Y))
                : Controls::InputName(cfg.controls.Pad(Controls::Y, cfg.byLabel), Controls::StyleOf(pads.Current())))
                + ": RUN " + (shoesOn ? "ON" : "OFF");
            const int tw = Canvas::TextWidth(label, tsc);
            if (shoesUseTex)
            {
                const int lx = ox + (ow - tw) / 2;
                const int boxX0 = std::min(ox, lx - 3 * tsc);
                const int boxX1 = std::max(ox + ow, lx + tw + 3 * tsc);
                const int bw = std::max(1, boxX1 - boxX0);
                const int bh = std::max(1, oh + 13 * tsc);
                if (!shoesTex || ox != shoesDrawnX || oy != shoesDrawnY || ow != shoesDrawnW || oh != shoesDrawnH ||
                    tsc != shoesDrawnTsc || shoesPixVer != shoesDrawnPixVer || label != shoesDrawnLabel)
                {
                    shoesCanvas.Resize(bw, bh);
                    shoesCanvas.Clear();
                    const int iox = ox - boxX0;
                    for (int py = 0; py < oh; py++)
                    {
                        const int sy = std::min(SHOES_H - 1, py * SHOES_H / std::max(1, oh));
                        for (int px = 0; px < ow; px++)
                        {
                            const int sx = std::min(SHOES_W - 1, px * SHOES_W / std::max(1, ow));
                            shoesCanvas.Fill(iox + px, py, 1, 1, shoesPix[sy * SHOES_W + sx]);
                        }
                    }
                    shoesCanvas.Fill(lx - 3 * tsc - boxX0, oh + 2 * tsc, tw + 6 * tsc, 11 * tsc, 0xC0000000);
                    shoesCanvas.Text(lx - boxX0, oh + 4 * tsc, label, tsc, 0xFFFFFFFF);
                    if (!shoesTex || shoesTexW != bw || shoesTexH != bh)
                    {
                        if (shoesTex) SDL_DestroyTexture(shoesTex);
                        shoesTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, bw, bh);
                        if (shoesTex) SDL_SetTextureBlendMode(shoesTex, SDL_BLENDMODE_BLEND);
                        shoesTexW = bw;
                        shoesTexH = bh;
                    }
                    if (shoesTex) SDL_UpdateTexture(shoesTex, nullptr, shoesCanvas.px.data(), bw * 4);
                    shoesDst = { boxX0, oy, bw, bh };
                    shoesDrawnX = ox; shoesDrawnY = oy; shoesDrawnW = ow; shoesDrawnH = oh;
                    shoesDrawnTsc = tsc; shoesDrawnPixVer = shoesPixVer; shoesDrawnLabel = label;
                }
                shoesBadgeActive = (shoesTex != nullptr);
            }
            else
            {
                for (int py = 0; py < oh; py++)
                {
                    const int sy = std::min(SHOES_H - 1, py * SHOES_H / std::max(1, oh));
                    for (int px = 0; px < ow; px++)
                    {
                        const int sx = std::min(SHOES_W - 1, px * SHOES_W / std::max(1, ow));
                        canvas.Fill(ox + px, oy + py, 1, 1, shoesPix[sy * SHOES_W + sx]);
                    }
                }
                canvas.Fill(ox + (ow - tw) / 2 - 3 * tsc, oy + oh + 2 * tsc, tw + 6 * tsc, 11 * tsc, 0xC0000000);
                canvas.Text(ox + (ow - tw) / 2, oy + oh + 4 * tsc, label, tsc, 0xFFFFFFFF);
                overlayUsed = true;
            }
        }
        // Platinum's Pokedex list: name the face buttons on SEARCH, SWITCH and CHECK, as the
        // connected pad prints them (Xbox, PlayStation or Nintendo). Hidden with no pad, and
        // on a phone while the on-screen buttons are up (Android's own keys look like a pad).
        if (merged && !paused && g_ptDexBtns && !pads.Empty() && !(touchPadUsed && touchPad.visible))
        {
            const Element* body = nullptr;
            for (const Element& e : scene.items)
                if (e.screen == 1 && e.sy > 0 && e.sw >= 120) { body = &e; break; }
            const int style = Controls::StyleOf(pads.Current());
            auto btn = [&](int a) {
                return std::string(Controls::InputName(cfg.controls.Pad(a, cfg.byLabel), style));
            };
            const int sc = std::max(2, outH / 240);
            if (body)
            {
                static const int act[] = { Controls::Y, Controls::X, Controls::A };
                static const int srcY[] = { 42, 88, 160 };
                for (int i = 0; i < 3; i++)
                {
                    const std::string n = btn(act[i]);
                    const int tw = Canvas::TextWidth(n, sc), pad = 4 * sc;
                    const int cw = tw + 2 * pad, ch = 11 * sc;
                    const float lx = body->dx + 108 * body->scale;
                    const float ly = body->dy + (srcY[i] - body->sy) * body->scale;
                    const int ox = (int)(view.originX + lx * view.unit);
                    const int oy = (int)(view.originY + ly * view.unit) - ch / 2;
                    canvas.Fill(ox - 1, oy - 1, cw + 2, ch + 2, 0xFF000000);
                    canvas.Fill(ox, oy, cw, ch, 0xE0181818);
                    canvas.Text(ox + pad, oy + 2 * sc, n, sc, 0xFFFFD75E);
                }
            }
            const std::string hint = btn(Controls::Y) + " SEARCH   " + btn(Controls::X) + " SWITCH   " +
                                     btn(Controls::A) + " CHECK";
            const int tw = Canvas::TextWidth(hint, sc) + 8 * sc;
            const int ty = outH - 15 * sc;
            canvas.Fill((outW - tw) / 2, ty, tw, 13 * sc, 0xC0000000);
            canvas.Text((outW - tw) / 2 + 4 * sc, ty + 3 * sc, hint, sc, 0xFFFFFFFF);
            overlayUsed = true;
        }
            const bool toastActive = frame < toastUntil;
            static bool prevToastActive = false;
            if (toastActive || prevToastActive)
            {
                // Disable partial tile sub-upload when a toast is visible or just expired so
                // (0, 0) toast regions are always uploaded and cleanly cleared.
                menu.tilesLastSelected = -1;
            }
            prevToastActive = toastActive;
            if (toastActive)
            {
                int sc = outH / 240 < 1 ? 1 : outH / 240;
                const int tw = Canvas::TextWidth(toast, sc) + 8 * sc;
                // With on-screen controls, centred below their top row (L, MENU and R end at
                // 12% of the height) instead of under the L button.
                const bool controls = touchPadUsed && touchPad.visible;
                const int tx = controls ? (outW - tw) / 2 : 0, ty = controls ? outH * 13 / 100 : 0;
                // Fading out over its last second (on Vita while paused, keep solid so menuKeep avoids 60-frame redraw storms).
                const uint32_t left = toastUntil - frame;
#ifdef __vita__
                const uint32_t fade = (menu.open || left >= 60) ? 255 : left * 255 / 60;
#else
                const uint32_t fade = left >= 60 ? 255 : left * 255 / 60;
#endif
                canvas.Fill(tx, ty, tw, 13 * sc, ((0xC0 * fade / 255) << 24));
                canvas.Text(tx + 4 * sc, ty + 3 * sc, toast, sc, (fade << 24) | 0xFFFFFF);
                canvas.ClearUploadRect();
                overlayUsed = true;
            }
        // The live companion: COMPANION WINDOW (beside the game), else HUD; STATUS BAR (ui_settings.h),
        // in its own layer (liveCanvas), drawn again only when what it shows changes.
        if (!menu.open && (cfg.companionOverlay || cfg.partyHud || cfg.statusBar) && companionSnapshot.ready && !opt.headless)
        {
            // (FULLDEX_PERF_LOG: what each part of the overlay costs when it is drawn, and how often.)
            static const bool hudPerf = getenv("FULLDEX_PERF_LOG") != nullptr;
            static double hudMs[5] = {};
            static int hudN = 0, hudFrames = 0, hudFrost = 0;
            double hudT = hudPerf ? perfNow() : 0;
            auto hudMark = [&](int part) {
                if (!hudPerf) return;
                const double t = perfNow();
                hudMs[part] += t - hudT;
                hudT = t;
            };
            if (liveViewVersion != companionVersion) { fillCompanionView(liveView); liveViewVersion = companionVersion; }
            hudMark(0);
            std::lock_guard<std::mutex> holdGlass(Glass::Live().lock);
            // (Battle while a battle runs, then the tab that was open.)
            const bool inBattle = !liveView.battle.empty();
            CompanionTabs::Battle(inBattle, liveWasInBattle, liveTab, liveTabBeforeBattle);
            static int battery = -1;
            static uint32_t batteryAt = 0;
            char clock[8] = "";
            if (cfg.statusBar && !cfg.companionOverlay)
            {
                if (frame >= batteryAt) { int pct = -1; battery = SDL_GetPowerInfo(nullptr, &pct) == SDL_POWERSTATE_ON_BATTERY ? pct : -1; batteryAt = frame + 600; }
                const time_t now = time(nullptr);
                if (const tm* t = localtime(&now)) snprintf(clock, sizeof(clock), "%02d:%02d", t->tm_hour, t->tm_min);
            }
            // (The layer as a whole depends on the settings, the size and whether there is glass to
            // frost yet; each part on what it shows. Not on the glass itself: its frost is the
            // layer under it, below.)
            Glass::LiveGlass& lg = Glass::Live();
            // (The phone's on-screen controls, kept clear of: LiveAvoid, ui_settings.h.)
            auto& avoid = LiveAvoid();
            avoid.clear();
            if (touchPadUsed && touchPad.visible && touchPad.w == outW && touchPad.h == outH)
            {
                if (!touchPad.dpadHidden) avoid.push_back({ (int)(touchPad.dpadX - touchPad.dpadR), (int)(touchPad.dpadY - touchPad.dpadR), (int)(touchPad.dpadX + touchPad.dpadR), (int)(touchPad.dpadY + touchPad.dpadR) });
                for (const TouchPad::Button& b : touchPad.buttons)
                {
                    if (b.hidden) continue; // (a hidden control leaves the picture alone)
                    const float rx = b.w > 0 ? b.w / 2 : b.r, ry = b.w > 0 ? b.h / 2 : b.r;
                    avoid.push_back({ (int)(b.x - rx), (int)(b.y - ry), (int)(b.x + rx), (int)(b.y + ry) });
                }
            }
            long long avoidSum = 0;
            for (const auto& r : avoid) avoidSum = avoidSum * 31 + r[0] + r[1] * 7 + r[2] * 13 + r[3] * 17;
            char key[256];
            snprintf(key, sizeof(key), "%d%d%d %dx%d %d %lld", (int)cfg.companionOverlay, (int)cfg.partyHud, (int)cfg.statusBar, outW, outH, (int)lg.Ready(canvas), avoidSum);
            bool panelsNew = false;
            if (liveKey != key || liveCanvas.w != outW || liveCanvas.h != outH)
            {
                liveKey = key;
                liveCanvas.Resize(outW, outH);
                liveCanvas.Clear();
                for (LivePart& part : liveParts) part = LivePart();
                liveTexStale = true;
                liveStale.clear();
                panelsNew = true;
            }
            float hk = std::max(0.42f, std::min(outW, outH) / 720.0f);
            // (The HUD's column: below the phone's L button and above its D-pad, the cards and the
            // minimap made smaller to fit there, the minimap left out if they would be too small.)
            int hudTop = (int)std::lround(16 * hk);
            bool hudMap = true;
            if (cfg.partyHud && !cfg.companionOverlay && !avoid.empty())
            {
                int bottom = outH - (int)std::lround(16 * hk);
                LiveBand(0, (int)std::lround(160 * hk), outH, (int)std::lround(10 * hk), hudTop, bottom);
                const int n = (int)liveView.party.size();
                const float unit = n * 52.0f + 4 + (liveView.map.empty() ? 0 : 132);
                const float room = (float)std::max(0, bottom - hudTop);
                if (room / unit < hk)
                {
                    hk = room / unit;
                    if (hk < 0.42f && !liveView.map.empty()) { hudMap = false; hk = std::min(std::max(0.42f, std::min(outW, outH) / 720.0f), room / (n * 52.0f + 4)); }
                    hk = std::max(hk, 0.3f);
                }
            }
            // (A part drawn again: where it was cleared, drawn, its glass noted.)
            auto drawPart = [&](int i, const std::string& partKey, const std::function<void()>& draw) {
                LivePart& part = liveParts[i];
                if (part.key == partKey) return;
                part.key = partKey;
                const int ox0 = liveCanvas.x0d, oy0 = liveCanvas.y0d, ox1 = liveCanvas.x1d, oy1 = liveCanvas.y1d;
                for (int y = std::max(0, part.y0); y < std::min(outH, part.y1); y++)
                    std::fill(liveCanvas.px.begin() + (size_t)y * outW + std::max(0, part.x0), liveCanvas.px.begin() + (size_t)y * outW + std::min(outW, part.x1), 0u);
                if (part.x1 > part.x0) liveStale.push_back({ part.x0, part.y0, part.x1 - part.x0, part.y1 - part.y0 });
                liveCanvas.x0d = outW; liveCanvas.y0d = outH; liveCanvas.x1d = liveCanvas.y1d = 0;
                lg.want.clear();
                lg.panels.clear();
#ifndef __vita__
                lg.contentOnly = true;
                draw();
                lg.contentOnly = false;
#else
                // PS Vita has no LiveGlass readback: draw dark translucent cards directly into
                // liveCanvas in a single layer (eliminates 2.1 MB frostCanvas/frostTex + 2nd GPU pass).
                lg.contentOnly = false;
                draw();
#endif
                if (!part.panels.empty() || !lg.panels.empty()) panelsNew = true;
                part.want = lg.want;
                part.panels = lg.panels;
                if (liveCanvas.Dirty())
                {
                    part.x0 = liveCanvas.x0d; part.y0 = liveCanvas.y0d; part.x1 = liveCanvas.x1d; part.y1 = liveCanvas.y1d;
                    liveStale.push_back({ part.x0, part.y0, part.x1 - part.x0, part.y1 - part.y0 });
                }
                else part.x0 = part.y0 = part.x1 = part.y1 = 0;
                // (The layer's drawn rectangle: everything drawn in it, before and now.)
                if (ox1 > ox0 && oy1 > oy0)
                {
                    liveCanvas.x0d = std::min(liveCanvas.x0d, ox0); liveCanvas.y0d = std::min(liveCanvas.y0d, oy0);
                    liveCanvas.x1d = std::max(liveCanvas.x1d, ox1); liveCanvas.y1d = std::max(liveCanvas.y1d, oy1);
                }
                hudN++;
            };
            if (cfg.companionOverlay)
            {
                // (What the window shows, as a number: the companion is read twice a second and
                // most reads change nothing on it.)
                static unsigned viewHashOf = ~0u;
                static uint64_t viewHash = 0;
                if (viewHashOf != liveViewVersion)
                {
                    viewHashOf = liveViewVersion;
                    uint64_t h = 1469598103934665603ull;
                    auto mix = [&](const void* p, size_t n) { for (size_t i = 0; i < n; i++) { h ^= ((const uint8_t*)p)[i]; h *= 1099511628211ull; } };
                    auto str = [&](const std::string& t) { mix(t.data(), t.size()); mix("|", 1); };
                    auto num = [&](long long v) { mix(&v, sizeof v); };
                    const auto& v = liveView;
                    auto mon = [&](const Menu::CompanionView::Mon& m) {
                        str(m.name); str(m.item); num(m.level); num(m.hp); num(m.maxHp); num(m.status); num(m.egg); num((long long)m.icon.size());
                        for (const auto& mv : m.moves) { str(mv.name); num(mv.pp); }
                    };
                    for (const auto& m : v.party) mon(m);
                    for (const auto& pk : v.pockets) { str(pk.name); num(pk.total); }
                    for (const auto& it : v.bag) { str(it.name); num(it.quantity); }
                    num(v.seen); num(v.caught); num(v.dexTotal); num(v.badges); num((long long)v.dex.size());
                    str(v.place); str(v.area); num(v.mapW); num(v.mapH); num(v.balls); num(v.money);
#ifdef __vita__
                    num((long long)std::floor(v.markerX * v.mapW)); num((long long)std::floor(v.markerY * v.mapH));
#else
                    num((long long)std::floor(v.markerX * v.mapW * 4)); num((long long)std::floor(v.markerY * v.mapH * 4));
#endif
                    for (const auto& m : v.battle) mon(m);
                    for (const auto& l : v.battleLines) str(l);
                    mon(v.foe); str(v.mine);
                    for (const auto& mv : v.moves) { str(mv.name); str(mv.note); num(mv.pp); num(mv.percent); }
                    for (const auto& c : v.coverage) { num(c.party); num(c.out); num(c.in); }
                    for (const auto& g : v.guide) { str(g.text); num(g.shown); }
                    viewHash = h;
                }
                char k[64];
                snprintf(k, sizeof(k), "%llx %d", (unsigned long long)viewHash, liveTab);
                drawPart(0, k, [&] { CompanionWindow(liveCanvas, liveView, liveTab, liveTabRects, livePanel); });
                hudMark(1);
            }
            else if (cfg.partyHud)
            {
                // (The cards: each one's icon, level and HP.)
                std::string k;
                for (const auto& m : liveView.party)
                    k += m.name + ' ' + std::to_string(m.level) + ' ' + std::to_string(m.hp) + '/' + std::to_string(m.maxHp) + (m.egg ? "e" : "") +
                        std::to_string(m.iconW) + ' ' + std::to_string(m.icon.empty() ? 0u : m.icon[m.icon.size() / 2]) + ';';
                k += std::to_string(hudTop) + ' ' + std::to_string(hk);
                drawPart(0, k, [&] { PartyHud(liveCanvas, liveView, hudTop, hk); });
                hudMark(1);
                // (The minimap: which map, and where on it you are, to a quarter of its pixels.)
                const int top = hudTop + (int)liveView.party.size() * ((int)std::lround(46 * hk) + (int)std::lround(6 * hk)) + (int)std::lround(4 * hk);
                char mk[112];
#ifdef __vita__
                snprintf(mk, sizeof(mk), "%d %d %.3f %dx%d %u %d %d", top, (int)hudMap, hk, liveView.mapW, liveView.mapH, liveView.map.empty() ? 0u : liveView.map[liveView.map.size() / 3],
                    (int)std::floor(liveView.markerX * liveView.mapW), (int)std::floor(liveView.markerY * liveView.mapH));
#else
                snprintf(mk, sizeof(mk), "%d %d %.3f %dx%d %u %d %d", top, (int)hudMap, hk, liveView.mapW, liveView.mapH, liveView.map.empty() ? 0u : liveView.map[liveView.map.size() / 3],
                    (int)std::floor(liveView.markerX * liveView.mapW * 4), (int)std::floor(liveView.markerY * liveView.mapH * 4));
#endif
                drawPart(1, mk, [&] { if (hudMap) MiniMap(liveCanvas, liveView, (int)std::lround(16 * hk), top, (int)std::lround(132 * hk), hk); });
                hudMark(2);
            }
            else hudMark(1);
            if (cfg.statusBar && !cfg.companionOverlay)
            {
                const std::string k = liveView.place + '|' + std::to_string(liveView.balls) + '|' + std::to_string(liveView.money) + '|' + clock + '|' + std::to_string(battery);
                drawPart(2, k, [&] { StatusBar(liveCanvas, liveView.place, liveView.balls, clock, battery, liveView.money); });
                hudMark(3);
            }
            if (!cfg.companionOverlay) livePanel[2] = 0;
#ifndef __vita__
            // (The glass to read back, and to frost: every part's.)
            lg.want.clear();
            lg.panels.clear();
            for (const LivePart& part : liveParts)
            {
                lg.want.insert(lg.want.end(), part.want.begin(), part.want.end());
                lg.panels.insert(lg.panels.end(), part.panels.begin(), part.panels.end());
            }
            lg.wanted = lg.want;
            const bool contentNew = panelsNew;
            // The frost: all of it with what is on it, else the panels over the part read again.
            if (contentNew || frostGeneration != lg.generation || frostCanvas.w != outW || frostCanvas.h != outH)
            {
                const bool all = contentNew || frostCanvas.w != outW || frostCanvas.h != outH;
                if (all) { frostCanvas.Resize(outW, outH); frostCanvas.Clear(); frostAllStale = true; frostStale.clear(); }
                const auto& lr = lg.lastRead;
                for (const auto& p : lg.panels)
                {
                    if (!all && !(p.x < lr.x + lr.w && lr.x < p.x + p.w && p.y < lr.y + lr.h && lr.y < p.y + p.h)) continue;
                    Glass::FrostDraw(frostCanvas, p.x, p.y, p.w, p.h, p.r, true);
                    if (!all) frostStale.push_back({ p.x, p.y, p.w, p.h });
                }
                frostGeneration = lg.generation;
                hudMark(4);
                hudFrost++;
            }
            liveUsed = liveCanvas.Dirty() || frostCanvas.Dirty();
#else
            lg.want.clear();
            lg.panels.clear();
            lg.wanted.clear();
            liveUsed = liveCanvas.Dirty();
#endif
            if (hudPerf && ++hudFrames == 300)
            {
                fprintf(stderr, "[hud] in 300 frames: parts drawn %d times; in all: party or window %.2f, map %.2f, status bar %.2f ms a frame; "
                    "its frost drawn %d times, each %.2f ms; reading the companion %.2f ms a frame\n", hudN, hudMs[1] / 300, hudMs[2] / 300, hudMs[3] / 300,
                    hudFrost, hudMs[4] / std::max(1, hudFrost), hudMs[0] / 300);
                for (double& v : hudMs) v = 0;
                hudN = hudFrames = hudFrost = 0;
            }
        }
        else { livePanel[2] = 0; liveKey.clear(); std::lock_guard<std::mutex> holdGlass(Glass::Live().lock); Glass::Live().wanted.clear(); }
        // The DS's two screens as the menu opens (the game is paused): the settings pages' previews.
        if (menu.open && canvas.dsTop.empty() && nds)
        {
            resAtOpen = detailIndex();
            const int topIndex = singleView() ? 1 : 0;
            canvas.dsTop.assign(nds->GPU.Framebuffer[nds->GPU.FrontBuffer][topIndex].get(), nds->GPU.Framebuffer[nds->GPU.FrontBuffer][topIndex].get() + 256 * 192);
            canvas.dsBottom.assign(nds->GPU.Framebuffer[nds->GPU.FrontBuffer][1 - topIndex].get(), nds->GPU.Framebuffer[nds->GPU.FrontBuffer][1 - topIndex].get() + 256 * 192);
        }
        else if (!menu.open && !canvas.dsTop.empty())
        {
            canvas.dsTop.clear();
            canvas.dsBottom.clear();
        }
        if (menu.open)
        {
            // The buttons named as the controller in use has them (PlayStation's CROSS and CIRCLE,
            // ...), and as CONTROLS has them; with no controller, the keyboard's keys.
            const bool kbOnly = pads.Empty() && !(touchPadUsed && touchPad.visible);
            auto btn = [&](int a) {
                return kbOnly ? std::string(a == Controls::A ? "ENTER" : "ESC")
                              : std::string(Controls::InputName(cfg.controls.Pad(a, cfg.byLabel),
                                    Controls::StyleOf(pads.Current())));
            };
            std::string hint = touchPadUsed && touchPad.visible ? "TAP: CHOOSE   OUTSIDE: BACK"
                               : btn(Controls::A) + ": SELECT   " + btn(Controls::B) + ": BACK";
            const int selId = menu.selected >= 0 && menu.selected < (int)menuIds.size() ? menuIds[menu.selected] : -1;
            static const char* pageTitle[] = { "", "KEYS AND BUTTONS", "DISPLAY", "GRAPHICS", "CONTROLS", "CHEATS", "RETROACHIEVEMENTS", "SOUND", "ACHIEVEMENTS", "ACHIEVEMENT", "SEARCH CHEATS", "CHEAT DETAILS", "DATABASE INFO", "SAVE BACKUPS", "RESTORE SAVE", "LOAD STATE", "TYPE MATCHUPS", "COMPANION", "PARTY", "POKEMON", "BAG", "POKEDEX", "POKEDEX ENTRY", "LOCATION", "PLAYBACK", "STATE SLOTS", "STATE SLOT", "BATTLE INFO", "GUIDE", "GUIDE HINT", "NUZLOCKE TRACKER", "RESET TRACKER", "QUICK ACTIONS", "OPTIONAL FEATURES", "ITEM DETAILS", "SEARCH REFERENCE", "SEARCH REFERENCE", "REFERENCE ENTRY", "REFERENCE MAP", "ENCOUNTERS HERE" , "SAVE", "LOAD", "CHEATS", "SETTINGS", "QUIT GAME", "QUIT GAME", "REPLACE SLOT" };
            static_assert(sizeof(pageTitle)/sizeof(pageTitle[0])==PAGE_COUNT,"Every menu page needs a title");
            if (menuPage == PAGE_KEYS)
            {
                if (!(touchPadUsed && touchPad.visible)) hint = btn(Controls::A) + ": CHANGE   " + btn(Controls::B) + ": BACK";
                if (capturing >= 0) hint = ctlKeyboard ? "ESC: LEAVE IT AS IT WAS" : "OR WAIT 5 SECONDS: AS IT WAS";
                const int keySel = menu.selected >= 0 && menu.selected < (int)keyRole.size() ? keyRole[menu.selected] : -999;
                (void)keySel;
#ifdef __SWITCH__
                if (capturing < 0 && keySel == Controls::MENU && cfg.controls.pad[Controls::MENU] < 0)
                    hint = cfg.startMenu ? "+ OPENS IT (START BUTTON)" : "+ AND - OPEN IT";
#elif defined(__vita__)
                if (capturing < 0 && keySel == Controls::MENU && cfg.controls.pad[Controls::MENU] < 0)
                    hint = cfg.startMenu ? "START OPENS IT (START BUTTON)" : "START + SELECT OPEN IT";
#endif
                // (The preview's controller: the one connected, its buttons held now lit.)
                menu.padStyle = Controls::KindOf(pads.Current());
                menu.padLive = 0;
                for (int b = 0; b < PAD_COUNT && b < 15; b++) if (physPad.btn[b]) menu.padLive |= 1u << b;
                if (physPad.lt > 0.5f) menu.padLive |= 1u << Controls::IN_LT;
                if (physPad.rt > 0.5f) menu.padLive |= 1u << Controls::IN_RT;
                // (And where the sticks are and how far the triggers are pulled: the drawing's follow.)
                const float axes[6] = { physPad.lx, physPad.ly, physPad.rx, physPad.ry, physPad.lt, physPad.rt };
                std::copy(axes, axes + 6, menu.padAxes);
                menu.Draw(canvas, pageTitle[PAGE_KEYS], hint);
                if (capturing >= 0)
                {
                    // The prompt over the page: what is being chosen and what it is now, a warning
                    // when the one pressed is another action's, CANCEL and CLEAR BINDING.
                    const std::string now = ctlKeyboard ? Controls::KeyName(cfg.controls.Key(capturing))
                                                        : Controls::InputName(cfg.controls.Pad(capturing, cfg.byLabel), Controls::StyleOf(pads.Current()));
                    std::string warn;
                    if (capturePending >= 0)
                    {
                        const int other = ctlKeyboard ? cfg.controls.ActionOfKey(capturePending) : cfg.controls.ActionOfPad(capturePending, cfg.byLabel);
                        const std::string what = ctlKeyboard ? Controls::KeyName(capturePending) : Controls::InputName(capturePending, Controls::StyleOf(pads.Current()));
                        if (other >= 0)
                            warn = what + " already does " + CleanFont::Title(Controls::ActionName(other)) + ". Press it again to swap the two, or press another.";
                    }
                    const bool clearable = Controls::Bindings::Clearable(capturing);
                    SettingsArt::Prompt(canvas, ctlKeyboard ? Glass::I_GRID : Glass::I_PAD, ctlKeyboard ? "PRESS A KEY" : "PRESS A BUTTON",
                                        CleanFont::Title(Controls::ActionName(capturing)) + "  \xC2\xB7  now " + now, warn,
                                        ctlKeyboard ? (clearable ? "Esc: cancel    Backspace: clear" : "Esc: cancel")
                                                    : (touchPadUsed && touchPad.visible ? "Tap Cancel, or wait 5 seconds" : "Wait 5 seconds to cancel"),
                                        clearable);
                }
            }
            else
            {
#if !defined(__SWITCH__) && !defined(SSR_PHONE)
            // (What FAST FORWARD LOW RES is for, while it is the one chosen.)
            if (selId == M_FFLOWRES) hint = "ON: MORE FPS IN FAST FORWARD";
#endif
            if (selId == M_VOLUME) hint = "SOUND AND MUSIC: LEFT / RIGHT";
            if (selId == M_ASPECT) hint = "NARROWER THAN THE SCREEN: BARS AT THE SIDES";
            if (selId == M_MUSIC || selId == M_EFFECTS) hint = "LEFT / RIGHT";
            if (selId == M_FFMUTE) hint = "OFF: SILENT WHILE FAST FORWARDING";
            // (What START BUTTON does, while it is the one chosen.)
            if (selId == M_STARTBTN) hint = cfg.startMenu ? "START OPENS THIS MENU" : "START IS THE DS START";
            if (selId == M_CONTROLS) hint = "SAVE, LOAD, FAST FORWARD, SWAP";
            if (selId == M_BOTHVER) hint = "WILD POKEMON OF BOTH VERSIONS";
            if (selId == M_SECOND_SCREEN) hint = "SECOND DISPLAY: GAME OR COMPANION";
            if (selId == M_EXTRA0 && menuPage == PAGE_COMPANION) hint = "KEEPS THESE PAGES UP TO DATE AS YOU PLAY";
            if (selId == M_EXTRA0 + 1 && menuPage == PAGE_COMPANION) hint = "GAME ACTIONS HERE, FOR VERIFIED VERSIONS";
            if (selId == M_EXTRA0 + 2) hint = "A PICTURE OF THE GAME WITH EACH STATE";
            if (selId == M_CHEATS) hint = cheats.items.empty() ? "NONE FOUND: SEE THE README" : "ACTION REPLAY CODES";
            if (selId == M_NOTHING && menuPage == PAGE_CHEATS && cheats.items.empty()) hint = "DATABASE INFO EXPLAINS WHAT WAS FOUND";
            // RETROACHIEVEMENTS.
            // (Each at most about 30 letters: the width of the menu's box.)
            if (selId == M_RA) hint = "FROM RETROACHIEVEMENTS.ORG";
            if (selId == M_RA_ON) hint = "CASUAL MODE: NEEDS AN ACCOUNT";
            if (selId == M_RA_ACCOUNT || selId == M_RA_GAME)
                hint = !Achievements::Detail().empty() ? Achievements::Detail()
                     : selId == M_RA_GAME ? "FOUND FROM THE ROM ITSELF" : "YOUR RETROACHIEVEMENTS ACCOUNT";
            if (selId == M_RA_LOGIN) hint = Achievements::LoggedIn() ? "FORGETS THE ACCOUNT HERE" : "YOUR USER NAME AND PASSWORD";
            if (selId == M_RA_TYPED)
                hint = touchPadUsed ? "THEN TAP HERE OR DONE" : ctlHasKeyboard ? "ENTER: NEXT   ESC: CANCEL" : ("TYPE IT  THEN " + btn(Controls::A));
            if (selId >= M_CHEAT0 && selId < M_ACH0 && !(touchPadUsed && touchPad.visible)) hint = btn(Controls::A) + ": ON / OFF   " + btn(Controls::B) + ": BACK";
            if (selId == M_CHEAT_ON || (selId >= M_CFOLDER0 && selId < M_CFOLDER0 + (int)cheats.folders.size()))
                hint = (touchPadUsed && touchPad.visible) ? "TAP: OPEN   OUTSIDE: BACK"
                     : btn(Controls::A) + ": OPEN   " + btn(Controls::B) + ": BACK";
            if (selId == M_RA_LIST) hint = "WHAT EACH ASKS FOR";
            std::string note = selId >= M_CHEAT0 && selId < M_ACH0 && selId - M_CHEAT0 < (int)cheats.items.size() ? cheats.items[selId - M_CHEAT0].note : std::string();
            if (selId >= M_CHEAT0 && selId < M_ACH0 && selId - M_CHEAT0 < (int)cheats.items.size() && cheatWhere == -3)
            {
                // ON NOW mixes folders. The row already says "FOLDER: NAME" when that fits; otherwise
                // the folder starts the note, so two codes with the same name can be told apart.
                const Cheats::Cheat& c = cheats.items[selId - M_CHEAT0];
                if (!c.category.empty() && (c.category + ": " + c.name).size() > (size_t)Cheats::LabelChars)
                    note = note.empty() ? c.category : c.category + ": " + note;
            }
            if (selId >= M_CFOLDER0 && selId - M_CFOLDER0 < (int)cheats.folders.size())
                note = cheats.folders[selId - M_CFOLDER0].note;
            std::string title = pageTitle[menuPage];
            if (menuPage == PAGE_CHEATS && cheatWhere == -3) title = "ON NOW";
            else if (menuPage == PAGE_CHEATS && cheatWhere >= 0 && cheatWhere < (int)cheats.folders.size())
                title = Cheats::Fit(cheats.folders[cheatWhere].name, 36);
            else if (menuPage == PAGE_CHEATS && !cheatBrowse() && cheats.folders.size() == 1)
                title = Cheats::Fit(cheats.folders[0].name, 36);
            if (menuPage == PAGE_RA_DETAIL && achDetail >= 0 && achDetail < (int)achList.size())
            {
                // (The title in the box's top line, at most 30 letters; the whole of it, if longer,
                // starts the description.)
                const std::string full = Cheats::Shown(achList[achDetail].title, 200);
                title = full.size() > 30 ? full.substr(0, 28) + ".." : full;
                note = (full.size() > 30 ? full + ": " : std::string()) + achList[achDetail].description;
                hint = (touchPadUsed && touchPad.visible) ? "TAP OUTSIDE: BACK" : btn(Controls::B) + ": BACK";
            }
            if (menuPage == PAGE_RA_LIST)
            {
                hint = (touchPadUsed && touchPad.visible) ? "TAP: DETAILS" : btn(Controls::A) + ": DETAILS   " + btn(Controls::B) + ": BACK";
                if (selId >= M_ACH0 && selId - M_ACH0 < (int)achList.size())
                {
                    const Achievements::Row& r = achList[selId - M_ACH0];
                    note = r.description + " (" + std::to_string(r.points) + " POINTS" + (r.unlocked ? ", UNLOCKED)" : ")");
                    if (!r.unlocked && !r.progress.empty()) note += " SO FAR: " + r.progress;
                }
            }
            if(menuPage == PAGE_CHEATS)
            {
                if(cheatWhere == -4)title="SEARCH RESULTS";
                if(selId>=M_CHEAT0 && selId<M_ACH0)hint="SELECT: DETAILS   LEFT/RIGHT: ON/OFF";
            }
            if(menuPage == PAGE_CSEARCH || menuPage == PAGE_RSEARCH)
            {
                const auto& query=menuPage==PAGE_RSEARCH?companionQuery:cheatQuery;
                note="FIND: "+(query.empty() ? std::string("ALL ENTRIES") : query);
                hint=btn(Controls::A)+": TYPE THE KEY   "+btn(Controls::B)+": BACK";
            }
            if(menuPage == PAGE_CDETAIL || menuPage == PAGE_CINFO)note.clear();
            if(menuPage == PAGE_BACKUPS)note="NEWEST FIRST. CHOOSE A BACKUP TO REVIEW BEFORE RESTORING.";
            if(menuPage == PAGE_RESTORE_CONFIRM && restoreChoice>=0 && restoreChoice<(int)saveBackups.size())
            {
                title="RESTORE THIS BACKUP?";
                note="Your game's save goes back to the backup from "+saveBackups[restoreChoice].label+", and the game restarts. Your save now is kept as before-restore.sav.";
            }
            if(menuPage == PAGE_LOAD_CONFIRM)
            {
                title = loadFromSlot >= 0 ? "LOAD SLOT " + std::to_string(loadFromSlot + 1) + "?" : pendingState == undoLoadState ? "UNDO LAST LOAD?" : "LOAD STATE?";
                note = "Your cartridge save is kept. Saving in the game after loading an older state can still replace newer progress.";
            }
            if(menuPage == PAGE_SLOT_REPLACE)
            {
                title = "REPLACE SLOT " + std::to_string(stateSlot + 1) + "?";
                note = "The state in it now is saved over (" + StateSlots::Friendly(StateSlots::Path(quickState, stateSlot)) + ").";
            }
            if(menuPage == PAGE_MATCHUPS)
                note.clear();
            if(menuPage == PAGE_RUN_CONFIRM)
            {
                title = "RESET TRACKER?";
                note = "Everything the Nuzlocke tracker has noted is cleared. Your game and its save are not changed.";
            }
            if(menuPage == PAGE_QUIT_CONFIRM)
            {
                title = confirmReset ? "RESET GAME?" : "QUIT GAME?";
                note = "Progress since your last save in the game will be lost.";
            }
            // (The tiles: B goes back to the game, there being no RESUME tile.)
            if (menuPage == PAGE_MAIN)
                hint = touchPadUsed && touchPad.visible ? "TAP: CHOOSE   OUTSIDE: RESUME" : btn(Controls::A) + ": SELECT   " + btn(Controls::B) + ": RESUME";
            // (Settings pages explain the chosen row in their preview: the hint is the buttons only.)
            if (menu.style == 1)
                hint = touchPadUsed && touchPad.visible ? "TAP: CHOOSE   OUTSIDE: BACK" : btn(Controls::A) + ": SELECT   " + btn(Controls::B) + ": BACK";
            const bool wideMenu=menuPage==PAGE_CENCOUNTERS || menuPage==PAGE_REFERENCE || menuPage==PAGE_RSEARCH || menuPage==PAGE_RDETAIL || menuPage==PAGE_CITEM || menuPage==PAGE_EXTRAS || menuPage==PAGE_QUICK_ACTIONS || menuPage==PAGE_NUZLOCKE || menuPage==PAGE_RUN_CONFIRM || menuPage==PAGE_CGUIDE || menuPage==PAGE_CGUIDEENTRY || menuPage==PAGE_CBATTLE || menuPage==PAGE_STATES || menuPage==PAGE_SLOT || (menuPage>=PAGE_COMPANION&&menuPage<=PAGE_CLOCATION) || menuPage==PAGE_MATCHUPS || menuPage==PAGE_CHEATS || menuPage==PAGE_CDETAIL || menuPage==PAGE_CINFO || menuPage==PAGE_CSEARCH || menuPage==PAGE_BACKUPS || menuPage==PAGE_RESTORE_CONFIRM || menuPage==PAGE_LOAD_CONFIRM || menuPage==PAGE_QUIT_CONFIRM;
            if (menuPage == PAGE_CONTROLS) // (BUTTONS' preview: the controller connected)
            {
                menu.padStyle = Controls::KindOf(pads.Current());
                menu.padLive = 0;
            }
            menu.Draw(canvas, title, hint, note, wideMenu ? 260 : 0);
            menuDrawCount++;
            if(menuPage==PAGE_CMAP)
            {
                // The region map, large, on glass over the game: where you are on it.
                static Menu::CompanionView mapView;
                fillCompanionView(mapView);
                const bool solid = Glass::Backdrop(canvas);
                const float k = std::max(0.42f, std::min(canvas.w / 1400.0f, canvas.h / 788.0f));
                auto K = [&](float v) { return (int)std::lround(v * k); };
                const int headH = K(70), pad = K(24);
                int mw = mapView.mapW, mh = mapView.mapH;
                const int maxW = canvas.w - 2 * K(60) - 2 * pad, maxH = canvas.h - 2 * K(40) - 2 * pad - headH - K(40);
                float sc = mw > 0 && mh > 0 ? std::min((float)maxW / mw, (float)maxH / mh) : 0;
                if (sc >= 1) sc = std::floor(sc); // (whole pixels when it is enlarged: the map stays crisp)
                const int dw = (int)(mw * sc), dh = (int)(mh * sc);
                const int pw = std::max(dw, K(420)) + 2 * pad, ph = headH + dh + 2 * pad;
                const int px = (canvas.w - pw) / 2, py = (canvas.h - ph - K(40)) / 2;
                Menu::FrostBox(canvas, solid, px, py, pw, ph, 26 * k);
                Glass::Round(canvas, px, py, pw, ph, 26 * k, SettingsArt::Panel);
                SettingsArt::T(canvas, px + pad, py + K(46), mapView.place.empty() ? std::string("Map") : mapView.place, K(26), Menu::GlassText, true);
                if (dw > 0 && dh > 0)
                {
                    const int mx = px + (pw - dw) / 2, my = py + headH + pad;
                    for (int y = 0; y < dh; y++)
                        for (int x = 0; x < dw; x++)
                            canvas.px[(size_t)(my + y) * canvas.w + mx + x] = mapView.map[(size_t)std::min(mh - 1, (int)(y / sc)) * mw + std::min(mw - 1, (int)(x / sc))] | 0xFF000000u;
                    Glass::Mark(canvas, mx, my, mx + dw, my + dh);
                    if (mapView.markerX >= 0)
                    {
                        const float cx = mx + mapView.markerX * dw, cy = my + mapView.markerY * dh, r = std::max(5.0f, 7 * k);
                        Glass::Round(canvas, (int)(cx - r - 2), (int)(cy - r - 2), (int)(2 * r + 4), (int)(2 * r + 4), r + 2, 0xFFFFFFFF);
                        Glass::Round(canvas, (int)(cx - r), (int)(cy - r), (int)(2 * r), (int)(2 * r), r, 0xFFE5534B);
                    }
                }
                else SettingsArt::T(canvas, px + pad, py + headH + K(30), "No map for this game here yet.", K(18), SettingsArt::Desc, false, false);
                const std::string back = touchPadUsed && touchPad.visible ? "Tap: back" : btn(Controls::B) + ": Back";
                SettingsArt::TCentred(canvas, canvas.w / 2, py + ph + K(34), back, K(15), Menu::GlassHint);
                if (solid) Glass::Opaque(canvas);
            }

            }
            overlayUsed = true;
        }
        } // (!menuKeep)
        // (How often the pause menu was drawn while open, and how long each took: in the log
        // every 300 frames it is open.)
        if (menu.open)
        {
            static double menuMs = 0;
            if (!menuKeep) menuMs += perfNow() - menuT0;
            if (++menuOpenFrames == 300)
            {
                double* mp = MenuProf();
                const double sn = std::max(1.0, mp[6]);
                fprintf(stderr, "[menu] drawn %d times in 300 frames, %.1f ms each; settings pages %d of them: panel %.1f, header %.1f, rows %.1f, "
                    "preview %.1f, choices %.1f, rest %.1f ms\n", menuDrawCount, menuMs / std::max(1, menuDrawCount), (int)mp[6],
                    mp[0] / sn, mp[1] / sn, mp[2] / sn, mp[3] / sn, mp[4] / sn, mp[5] / sn);
                for (int i = 0; i < 8; i++) mp[i] = 0;
                menuOpenFrames = menuDrawCount = 0;
                menuMs = 0;
            }
        }

        bool wantShot = !opt.shotDir.empty() &&
            (opt.shotAt.count(frame) || g_sceneShots.count(frame) || (opt.shotEvery && frame % opt.shotEvery == 0));
        if (wantShot) timingShot = true;
        if (wantShot && opt.shotLayers)
        {
            // BG0 red, BG1 green, BG2 blue, BG3 yellow, backdrop black, 3D magenta, sprites white.
            auto& r2d = static_cast<GPU2D::SoftRenderer&>(nds->GPU.GetRenderer2D());
            int topUnit = topUnitOf();
            std::vector<uint32_t> img(256 * 384);
            for (int scr = 0; scr < 2; scr++)
            {
                const u8* flags = r2d.LayerFlags[scr == 0 ? topUnit : 1 - topUnit];
                const u8* prio = r2d.ObjPrio[scr == 0 ? topUnit : 1 - topUnit];
                for (int i = 0; i < 256 * 192; i++)
                {
                    u8 f = flags[i];
                    uint32_t c = 0x000000;
                    switch (LayerClass(f))
                    {
                    // (sprites: white at priority 0, darker greys at 1-3)
                    case LAYER_OBJ: c = prio[i] == 0 ? 0xFFFFFF : prio[i] == 1 ? 0xC0C0C0 : prio[i] == 2 ? 0x909090 : 0x606060; break;
                    case LAYER_3D: c = 0xFF00FF; break;
                    case LAYER_BG0: c = 0xFF0000; break;
                    case LAYER_BG1: c = 0x00C000; break;
                    case LAYER_BG2: c = 0x0000FF; break;
                    case LAYER_BG3: c = 0xFFFF00; break;
                    default: break;
                    }
                    img[scr * 256 * 192 + i] = c;
                }
            }
            for (int scr = 0; scr < 2; scr++)
            {
                const u8* flags = r2d.LayerFlags[scr == 0 ? topUnit : 1 - topUnit];
                int hist[256] = {};
                for (int i = 0; i < 256 * 192; i++) hist[flags[i]]++;
                fprintf(stderr, "[layers] frame %u %s:", frame, scr == 0 ? "top" : "bottom");
                for (int v = 0; v < 256; v++)
                    if (hist[v]) fprintf(stderr, " %02x=%d", v, hist[v]);
                fprintf(stderr, "\n");
            }
            char lname[64];
            snprintf(lname, sizeof(lname), "/layers_%06u.png", frame);
            WritePNG(opt.shotDir + lname, img.data(), 256, 384);
        }
        if (wantShot && top && bot)
        {
            char name[64];
            snprintf(name, sizeof(name), "/frame_%06u.png", frame);
            if (opt.composeW > 0 && opt.composeH > 0)
            {
                if (opt.rawShots)
                {
                    std::vector<uint32_t> raw(256 * 384);
                    memcpy(raw.data(), top, 256 * 192 * 4);
                    memcpy(raw.data() + 256 * 192, bot, 256 * 192 * 4);
                    char rawName[64];
                    snprintf(rawName, sizeof(rawName), "/raw_%06u.png", frame);
                    WritePNG(opt.shotDir + rawName, raw.data(), 256, 384);
                }

                if (merged)
                {
                    takeWideImage();
                    // (A widened battle picture to be made beside the next frame: made now, for
                    // the picture; the drawing job then shows the same.)
                    if (battleRenderLater && BattleRender(battleWide, wideImage, 0)) battleRenderLater = false;
                    MergedCompose(scene, screenImages, opt.composeW, opt.composeH, shot, cfg.smooth, &wideImage);
                    MergedBlackBars(shot, opt.composeW, opt.composeH);
                }
                else Compose(layout, opt.composeW, opt.composeH, top, bot, shot);
                if (liveUsed && frostCanvas.w == opt.composeW && frostCanvas.h == opt.composeH) BlendCanvas(frostCanvas, shot, opt.composeW, opt.composeH);
                if (liveUsed && liveCanvas.w == opt.composeW && liveCanvas.h == opt.composeH) BlendCanvas(liveCanvas, shot, opt.composeW, opt.composeH);
                BlendCanvas(canvas, shot, opt.composeW, opt.composeH);
                WritePNG(opt.shotDir + name, shot.data(), opt.composeW, opt.composeH);
            }
            else
            {
                shot.resize(256 * 384);
                memcpy(shot.data(), top, 256 * 192 * 4);
                memcpy(shot.data() + 256 * 192, bot, 256 * 192 * 4);
                WritePNG(opt.shotDir + name, shot.data(), 256, 384);
            }
        }

        perfMark(2);
        if (opt.headless && opt.benchCompose && merged && top && bot && opt.composeW)
        {
            takeWideImage();
            MergedCompose(scene, screenImages, opt.composeW, opt.composeH, mergedImage, cfg.smooth, &wideImage);
            perfMark(3);
        }

        if (!opt.headless && top && bot)
        {
            // What the picture needs; drawn now, or with the pipeline while the next frame is
            // emulated (from copies of what that emulation overwrites).
            sceneMark(3);
            if (merged) takeWideImage();
            // (--log-sections: how much of the view's sides the widescreen picture leaves empty,
            // rows with nothing drawn at its left and right edges, in tenths, as it changes.)
            if (opt.logSections && merged && wideImage.pixels && wideImage.w > 0 && wideImage.h > 0)
            {
                static int lastEmpty = -1, lastFlat = -1;
                int empty = 0, flat = 0;
                const int side = std::max(4, wideImage.w / 10);
                for (int y = 0; y < wideImage.h; y++)
                {
                    const uint32_t* row = wideImage.pixels + (size_t)y * wideImage.w;
                    empty += !(row[0] >> 24) + !(row[wideImage.w - 1] >> 24);
                    // (A row whose outer tenth is one colour: drawn out, not the world.)
                    bool same = true;
                    for (int x = 1; x < side && same; x++) same = (row[x] & 0xFFFFFF) == (row[0] & 0xFFFFFF);
                    flat += same;
                }
                const int tenths = empty * 10 / (2 * wideImage.h), flatTenths = flat * 10 / wideImage.h;
                if (tenths != lastEmpty || flatTenths != lastFlat)
                    fprintf(stderr, "[wide] frame %u: sides %d/10 empty, left %d/10 one colour (scene %s)\n", frame, tenths, flatTenths, scene.name);
                lastEmpty = tenths;
                lastFlat = flatTenths;
            }
            sceneMark(4);
            job.merged = merged;
            job.overlayUsed = overlayUsed;
            job.liveUsed = liveUsed;
            job.shoesBadgeActive = shoesBadgeActive;
            job.wantShot = wantShot && opt.windowShots;
            job.frameNo = frame;
#ifdef __vita__
            job.inputPollTick = inputPollTick;
#endif
            job.outW = outW;
            job.outH = outH;
            job.rects[0] = rects[0];
            job.rects[1] = rects[1];
            job.top = top;
            job.bot = bot;
            for (int s = 0; s < 6; s++) job.screens[s] = screenImages[s];
            job.scene = scene;
            job.wide = wideImage;
            job.battleRender = battleRenderLater;
            if (ahead)
            {
                job.Keep(false); // (the layer flags and edges: drawn over line by line)
                job.keepLater = true;
                job.valid = true;
                aheadCount++;
                perfMark(2);
            }
            else if (pipelined)
            {
                job.Keep(speed > 1);
                job.valid = true;
                perfMark(2);
            }
            else
                drawFrame(job);
        }
        }

        if (!opt.stateSave.empty() && scriptClock == opt.stateSaveAt && !holdScript)
        {
            if (!WriteSnapshot(*nds, opt.stateSave, scriptClock)) fprintf(stderr, "snapshot failed\n");
        }

#ifdef __vita__
        if (!opt.noSave && !PeriodicSave(opt.save, frame % 120 == 0))
            say("SAVE FAILED - CHECK DISK SPACE AND SAVE FOLDER");
#else
        const bool cloudDirty = !opt.noSave && frame % 120 == 0 && Host::SaveIsDirty;
        if (!opt.noSave && frame % 120 == 0 && !FlushSave(opt.save))
            say("SAVE FAILED - CHECK DISK SPACE AND SAVE FOLDER");
        // (Cloud saves: the save just written goes up a little later; what happened at the start is said.)
        if (cloudDirty && !Host::SaveIsDirty) CloudAuto::Saved();
#endif
        CloudAuto::Tick();
#ifndef __vita__
        if (countPlay && frame && frame % 18000 == 0) PlayTime::Add(playDir, 300); // (every five minutes)
#endif
        if (frame == 240 && !cloudNote.empty()) { say(cloudNote); cloudNote.clear(); }
        if (!opt.noSave && frame && frame % (60 * 60 * 30) == 0) BackupSave(opt.save); // (about every half hour)
        if (opt.frames && scriptClock >= opt.frames) running = false;
        if (opt.stopAt && frame >= opt.stopAt)
        {
            if (!opt.stateSave.empty() && !WriteSnapshot(*nds, opt.stateSave, frame)) fprintf(stderr, "snapshot failed\n");
            running = false;
        }
    }

    // (The emulation thread is idle between frames: ended before anything else.)
    emuThread.Stop();
    if (timingFile) fclose(timingFile);

    // Shutting down. The save and the settings are written first, before anything that could
    // go wrong; each step is logged, so that a log shows how far it got if it ever stops.
    auto exitStep = [](const char* what) {
        fprintf(stderr, "[exit] %s\n", what);
        fflush(stderr);
    };
    exitStep("saving");
    if (!opt.noSave && !FlushSave(opt.save) && !opt.headless)
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "FullDex save failed",
            "Your latest progress could not be written reliably. Check disk space and save-folder permissions. Keep the save and .tmp files for recovery.", window);
    exitStep("cloud");
    CloudAuto::Finish();
#ifndef __vita__
    if (countPlay) PlayTime::Add(playDir, (long long)((frame % 18000) / 60));
#endif
#if defined(__SWITCH__) || defined(__vita__)
    // Closing the sound has now and then never returned on the Switch (the game hung at
    // "[exit] audio", in a test run with nothing else going on), QUIT after a save has frozen
    // the console with the log ending in a clean "[exit] done", and test runs have stopped
    // for good just after "[exit] saving". The save is written by now, so from here the
    // closing down is watched: if it has not finished within five seconds the program ends
    // without the rest (back to the HOME Menu rather than the Homebrew Menu; a test run's
    // next run still starts).
    exitDeadline = perfNow() + 5000;
#endif
    exitStep("achievements");
    Achievements::Stop();
    if (!opt.headless)
    {
        exitStep("pictures");
        secondDisplay.Stop();
        screenEffect.Clear();
        statePreview.Clear();
        if(companionTexture){SDL_DestroyTexture(companionTexture);companionTexture=nullptr;}
        if (overlayTex) { SDL_DestroyTexture(overlayTex); overlayTex = nullptr; }
        if (fpsTex) { SDL_DestroyTexture(fpsTex); fpsTex = nullptr; }
        if (shoesTex) { SDL_DestroyTexture(shoesTex); shoesTex = nullptr; }
        if (liveTex) { SDL_DestroyTexture(liveTex); liveTex = nullptr; }
        if (frostTex) { SDL_DestroyTexture(frostTex); frostTex = nullptr; }
        exitStep("settings");
        if (!singleScreenRom) cfg.layout = LayoutName(layout.mode); // the automatic choice is not the player's setting
        cfg.focusMode = focus.mode;
        cfg.Save(opt.config);
    }
    Sampler::Stop();
    // (The song-playing watcher's thread, Windows and Android: left running, the program's end
    // stopped it as a crash, "terminate called without an active exception", exit code 3.)
    exitStep("now playing");
    NowPlaying::Stop();
    // The 3D render thread must be finished before anything it draws from is torn down.
    exitStep("3D render thread");
    if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds->GPU.GetRenderer3D()))
        soft->SetThreaded(false, nds->GPU);
    // The widescreen picture may still be being drawn in the background: its threads read
    // data that is destroyed when the program ends (this crashed on exit now and then). Its
    // threads are ended here too, rather than by the program's own clean-up at the very end.
    exitStep("widescreen threads");
    ApplyDSGpu(*nds, false);
    melonDS::WideWait();
    melonDS::WideShutdown();
    melonDS::WideGpuStop();
#ifdef __vita__
    melonDS::VitaGLWide::ShutdownGL();
#endif
    if (!WideGpuMarker.empty()) remove(WideGpuMarker.c_str());
    melonDS::Wide.Owner = nullptr;
#ifdef SSR_GPU3D
    // The graphics chip's renderer ends its thread and its OpenGL objects while EGL is still
    // up (SDL_Quit below can take it down).
    if (UseGpu3D)
    {
        exitStep("3D on the graphics chip");
        if (!Gpu3DMarker.empty()) remove(Gpu3DMarker.c_str());
        nds->GPU.GPU3D.SetCurrentRenderer(std::make_unique<melonDS::SoftRenderer>());
        UseGpu3D = false;
    }
#endif
    if (nds->GPU.GPU3D.InterpolationEnabled)
        fprintf(stderr, "[60fps] %u in-between frames drawn in %u frames\n", nds->GPU.GPU3D.InterpolatedFrames, frame);
    if (opt.countChanges) fprintf(stderr, "[changes] top screen changed on %u of %u frames\n", TopChanges, frame);
    if (opt.audioStats && AudioSamples)
        fprintf(stderr, "[audio] %llu samples, peak %d, rms %.1f\n", (unsigned long long)AudioSamples, AudioPeak,
            sqrt(AudioSumSq / AudioSamples));
    if (nds->ARM9.RecompEnable) rc_print_stats();
    if (!opt.headless)
    {
        if (audio)
        {
            exitStep("audio");
            SDL_PauseAudioDevice(audio, 1);
            clearAudio();
            SDL_CloseAudioDevice(audio);
        }
        exitStep("SDL");
        SDL_Quit();
    }
#if defined(__SWITCH__) || defined(__vita__)
    exitStep("console");
#ifdef __vita__
    VitaPlatform::StopRomStream();
#endif
    nds.reset();
    exitFinished = true;
    exitWatch.join();
#endif
#ifdef __SWITCH__
    exitStep("finish");
    SwitchPlatform::Finish();
#elif defined(__vita__)
    exitStep("finish");
    VitaPlatform::Finish();
#endif
    exitStep("done");
#ifdef SSR_PC_LAUNCHER
    PcLauncher::Finish();
#endif
    if (opt.lockstep)
    {
        if (TraceFailed) return 1;
        fprintf(stderr, "[lockstep] PASS: %u frames, every ARM9 instruction matched the interpreter\n", frame);
    }
    return 0;
}
