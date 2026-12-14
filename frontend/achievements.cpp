// Modified 2026 for PS Vita port (off-core Worker/EvalWorker, semaphore wakeup, fast ReadMemory).
// RetroAchievements: see achievements.h.
#include "achievements.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif
#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include "vita_platform.h"
#include "net_http.h"
#endif

#include "NDS.h"
#include "thirdparty/rcheevos/include/rc_client.h"
#include "thirdparty/rcheevos/include/rc_consoles.h"
#include "thirdparty/rcheevos/include/rc_hash.h"
#include "thirdparty/rcheevos/include/rc_api_user.h"
// (The badges' PNGs: stb_image's own copy here, its functions this file's alone (static), PNG only.)
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#include "thirdparty/stb_image.h"
#undef STB_IMAGE_IMPLEMENTATION

namespace Achievements
{
// The internet request, made by each platform its own way (achievements_http.cpp): a POST when
// `post` is not empty, otherwise a GET. False when it could not be made at all (no connection).
bool HttpPost(const std::string& url, const std::string& post, const std::string& contentType,
              const std::string& userAgent, int& status, std::string& body, std::string& error);
// The system's name for the user agent ("Windows", "Linux", ...).
const char* SystemName();

namespace
{
rc_client_t* g_client = nullptr;
std::recursive_mutex g_clientMutex;
Account* g_account = nullptr;
std::function<void()> g_save;
std::string g_userAgent;
std::atomic<melonDS::NDS*> g_nds{nullptr};
std::atomic<MemoryRead> g_read{nullptr}; // a GBA game's memory, in place of g_nds
std::atomic<void*> g_readUd{nullptr};
bool g_closeOnEnd = false;       // this client was started for a GBA game (EndSession closes it)
std::string g_hash;              // the game's fingerprint (empty: none, or not a game RetroAchievements knows)
std::atomic<bool> g_loaded{false};  // the game's set is loaded (and followed when not paused)
std::atomic<bool> g_raOn{false};    // atomic mirror of g_account->on for lock-free cross-thread checks
std::atomic<bool> g_cheats{false};
std::atomic<bool> g_loggingIn{false}, g_loading{false}, g_hashing{false};
std::atomic<bool> g_needSave{false};
#ifdef __vita__
// Staged account updates written by Worker() under g_clientMutex and applied to g_account
// strictly on the UI thread in Pump() so cfg.ra is never mutated off the UI thread.
int g_pendingAccountState = 0; // 0 = none, 1 = set user/token, 2 = clear token
std::string g_pendingUser;
std::string g_pendingToken;
#endif
std::atomic<unsigned> g_stateVersion{0};
std::string g_gameTitle;         // identified game title (guarded by g_clientMutex)
std::string g_gameLine;          // what GameLine says (guarded by g_clientMutex)
std::string g_detail;            // what went wrong last (guarded by g_clientMutex)
std::string g_loginError;
bool g_loginClock = false; // (the login failed on the server's certificate or the clock: see LoggedIn)

#ifdef __vita__
SceUID g_evalSema = -1;
std::thread g_evalThread;
std::atomic<bool> g_evalQuit{false};
#endif

std::mutex g_msgMutex;
std::deque<std::string> g_messages;

// In the menus' font: capitals, digits and : - + . / < > ! ( ), others as spaces.
std::string Shown(const char* s, size_t max = 60)
{
    std::string o;
    bool space = false;
    for (const char* p = s ? s : ""; *p; p++)
    {
        unsigned char c = (unsigned char)*p;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr(":-+./<>!()", c);
        if (!ok || c == ' ')
        {
            if (!o.empty() && !space) o += ' ';
            space = true;
            continue;
        }
        o += (char)c;
        space = false;
    }
    while (!o.empty() && o.back() == ' ') o.pop_back();
    if (o.size() > max) o = o.substr(0, max - 3) + "...";
    return o;
}

void Say(const std::string& m)
{
    fprintf(stderr, "[achievements] %s\n", m.c_str());
    fflush(stderr);
    std::lock_guard<std::mutex> lock(g_msgMutex);
    g_messages.push_back(m);
}

// ---------------------------------------------------------------- the badges
std::string g_badgeDir;
struct BadgePixels
{
    int state = 0; // 0 not asked for, 1 on its way, 2 here, 3 could not be had
    int w = 0, h = 0;
    std::vector<uint32_t> px, grey;
};
std::mutex g_badgeMutex;
std::map<std::string, BadgePixels> g_badges;
std::atomic<unsigned> g_badgeVersion{0};

bool DecodeBadge(const std::string& bytes, BadgePixels& b)
{
    int w = 0, h = 0, n = 0;
    unsigned char* p = stbi_load_from_memory((const unsigned char*)bytes.data(), (int)bytes.size(), &w, &h, &n, 4);
    if (!p) return false;
    if (w <= 0 || h <= 0 || w > 512 || h > 512) { stbi_image_free(p); return false; }
    b.w = w; b.h = h;
    b.px.resize((size_t)w * h);
    b.grey.resize((size_t)w * h);
    for (size_t i = 0; i < b.px.size(); i++)
    {
        const uint32_t r = p[i * 4], g = p[i * 4 + 1], bl = p[i * 4 + 2], a = p[i * 4 + 3];
        b.px[i] = a << 24 | r << 16 | g << 8 | bl;
        const uint32_t y = 24 + ((r * 77 + g * 150 + bl * 29) >> 8) * 5 / 10; // (dimmed grey: not yet earned)
        b.grey[i] = a << 24 | y << 16 | y << 8 | y;
    }
    stbi_image_free(p);
    b.state = 2;
    return true;
}

// (Only a plain name, as the server's are: digits, letters, _ and -.)
bool BadgeNameOk(const std::string& name)
{
    if (name.empty() || name.size() > 32) return false;
    for (char c : name)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-')) return false;
    return true;
}

bool ReadBadgeFile(const std::string& path, std::string& out)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[8192];
    size_t n;
    out.clear();
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && out.size() < (1u << 20)) out.append(buf, n);
    fclose(f);
    return !out.empty();
}

// ---------------------------------------------------------------- the server's requests
// rc_client asks for them from any thread (the emulation's, during a frame, for an unlock); one
// thread of their own makes them, and their answers go back to rc_client from the main thread
// (Pump), so a slow connection never holds the game up.
struct Request
{
    std::string url, post, contentType;
    rc_client_server_callback_t callback;
    void* data;
    bool isHash = false;
};
struct Response
{
    int status;
    std::string body;
    rc_client_server_callback_t callback;
    void* data;
    bool isHash = false;
};
std::mutex g_queueMutex;
std::condition_variable g_queueWake;
std::deque<Request> g_requests;
std::deque<Response> g_responses;
std::thread g_worker;
std::atomic<bool> g_busy{false}; // the worker is in a request (the queue is empty meanwhile)
bool g_quit = false;

void LoadGame();

void HandleResponse(Response&& a)
{
    if (a.isHash)
    {
        {
            std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
            g_hashing = false;
            g_hash = std::move(a.body);
            fprintf(stderr, "[achievements] ROM fingerprint (async) %s\n", g_hash.empty() ? "(none)" : g_hash.c_str());
            fflush(stderr);
            if (!g_hash.empty()) LoadGame();
            else
            {
                g_gameLine = "COULD NOT HASH ROM";
                g_detail = "COULD NOT READ ROM FILE";
            }
        }
        g_stateVersion++;
        return;
    }
    if (!a.callback)
    {
        std::string* name = (std::string*)a.data;
        BadgePixels decoded;
        const bool ok = (a.status == 200) && DecodeBadge(a.body, decoded);
        if (ok && !g_badgeDir.empty())
        {
#ifdef _WIN32
            _mkdir(g_badgeDir.c_str());
#else
            mkdir(g_badgeDir.c_str(), 0777);
#endif
            if (FILE* f = fopen((g_badgeDir + "/" + *name + ".png").c_str(), "wb"))
            {
                fwrite(a.body.data(), 1, a.body.size(), f);
                fclose(f);
            }
        }
        {
            std::lock_guard<std::mutex> bLock(g_badgeMutex);
            BadgePixels& b = g_badges[*name];
            if (ok) b = std::move(decoded);
            else
            {
                b.state = 3;
                fprintf(stderr, "[achievements] badge %s: not had (%d)\n", name->c_str(), a.status);
            }
        }
        delete name;
        g_badgeVersion++;
        return;
    }
    rc_api_server_response_t resp;
    memset(&resp, 0, sizeof resp);
    resp.body = a.body.c_str();
    resp.body_length = a.body.size();
    resp.http_status_code = a.status;
    {
        std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
        if (g_client)
            a.callback(&resp, a.data);
    }
}

void DrainPendingRequestsLocked()
{
    for (Request& req : g_requests)
    {
        if (!req.callback && !req.isHash && req.data)
            delete (std::string*)req.data;
    }
    g_requests.clear();
}

void Worker()
{
#ifdef __vita__
    // Pin RetroAchievements worker strictly off Core 0 (ARM9) AND Core 2 (UI) so UI rendering
    // can never starve network I/O on Core 2 while keeping Core 0 untouched for 60 FPS gameplay.
    const int mask = SCE_KERNEL_CPU_MASK_USER_1 |
        (VitaPlatform::HasCore3() ? SCE_KERNEL_CPU_MASK_SYSTEM : 0);
    const SceUID tid = sceKernelGetThreadId();
    sceKernelChangeThreadCpuAffinityMask(tid, mask);
    sceKernelChangeThreadPriority(tid, 110);
#endif
    for (;;)
    {
        Request r;
        {
            std::unique_lock<std::mutex> lock(g_queueMutex);
            g_queueWake.wait(lock, [] { return g_quit || !g_requests.empty(); });
            if (g_requests.empty()) return; // (quit, and nothing left to send)
            r = std::move(g_requests.front());
            g_requests.pop_front();
            g_busy = true;
        }
        Response a{0, {}, r.callback, r.data, r.isHash};
        if (r.isHash)
        {
            char hash[33] = {};
            if (!r.url.empty() && rc_hash_generate_from_file(hash, RC_CONSOLE_NINTENDO_DS, r.url.c_str()))
                a.body = hash;
            a.status = a.body.empty() ? 0 : 200;
        }
        else
        {
            std::string error;
            if (!HttpPost(r.url, r.post, r.contentType, g_userAgent, a.status, a.body, error))
            {
                // (A connection that failed: rc_client tries an unlock again later.)
                a.status = RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
                a.body = error;
                fprintf(stderr, "[achievements] request failed: %s\n", error.c_str());
                fflush(stderr);
            }
        }
#ifdef __vita__
        // On PS Vita, parse JSON/achievement sets and decode/cache badge PNGs right here on the
        // background worker (Core 1/3, prio 110) so the UI thread (Core 2) and ARM9 (Core 0)
        // experience ZERO freeze during login, game-set load, or badge downloads.
        HandleResponse(std::move(a));
        {
            std::lock_guard<std::mutex> lock(g_queueMutex);
            g_busy = false;
        }
        g_queueWake.notify_one();
#else
        {
            std::lock_guard<std::mutex> lock(g_queueMutex);
            g_responses.push_back(std::move(a));
            g_busy = false;
        }
        g_queueWake.notify_one();
#endif
    }
}

#ifdef __vita__
void EvalWorker()
{
    // Strictly lower priority than SPU(86), 3D geom(87), 3D(89), 2D(90), wide(91), battle(93),
    // ARM9(96), UI(100), and HTTP Worker(110), pinned strictly off Core 0 and Core 2.
    // Uses a maxCount=1 kernel semaphore so DoFrame() is lock-free with zero lost wakeups.
    const int mask = SCE_KERNEL_CPU_MASK_USER_1 |
        (VitaPlatform::HasCore3() ? SCE_KERNEL_CPU_MASK_SYSTEM : 0);
    const SceUID tid = sceKernelGetThreadId();
    sceKernelChangeThreadCpuAffinityMask(tid, mask);
    sceKernelChangeThreadPriority(tid, 112);

    for (;;)
    {
        if (g_evalSema < 0 || sceKernelWaitSema(g_evalSema, 1, nullptr) < 0)
            return;
        if (g_evalQuit.load(std::memory_order_acquire))
            return;
        if (!g_raOn.load(std::memory_order_relaxed) || !g_loaded.load(std::memory_order_relaxed) ||
            g_cheats.load(std::memory_order_relaxed))
            continue;
        std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
        if (g_client && g_raOn.load(std::memory_order_relaxed) &&
            g_loaded.load(std::memory_order_relaxed) && !g_cheats.load(std::memory_order_relaxed))
        {
            rc_client_do_frame(g_client);
        }
    }
}

void StopEvalWorker()
{
    g_evalQuit.store(true, std::memory_order_release);
    if (g_evalSema >= 0) sceKernelSignalSema(g_evalSema, 1);
    if (g_evalThread.joinable()) g_evalThread.join();
    if (g_evalSema >= 0) { sceKernelDeleteSema(g_evalSema); g_evalSema = -1; }
}
#endif

void RC_CCONV ServerCall(const rc_api_request_t* request, rc_client_server_callback_t callback, void* data, rc_client_t*)
{
    Request r{request->url ? request->url : "", request->post_data ? request->post_data : "",
              request->content_type ? request->content_type : "application/x-www-form-urlencoded", callback, data};
    std::lock_guard<std::mutex> lock(g_queueMutex);
    g_requests.push_back(std::move(r));
    g_queueWake.notify_one();
}

// ---------------------------------------------------------------- the DS's memory
// RetroAchievements' map of a DS: its 4 MB of main RAM from 0, and the ARM9's data TCM (where the
// games keep their stack and some of their state) at 0x1000000.
uint32_t RC_CCONV ReadMemory(uint32_t address, uint8_t* buffer, uint32_t bytes, rc_client_t*)
{
    if (MemoryRead read = g_read.load(std::memory_order_relaxed))
        return read(g_readUd.load(std::memory_order_relaxed), address, buffer, bytes);
    melonDS::NDS* nds = g_nds.load(std::memory_order_relaxed);
    if (__builtin_expect(!nds, 0)) return 0;
    // Fast direct path for MainRAM (99.9%+ of DS RetroAchievements reads): zero dmb/byte-loop.
    if (__builtin_expect(address < 0x400000u && bytes <= 0x400000u - address, 1))
    {
        const uint8_t* src = nds->MainRAM + (address & nds->MainRAMMask);
        if (bytes == 4u) { memcpy(buffer, src, 4); return 4u; }
        if (bytes == 1u) { buffer[0] = src[0]; return 1u; }
        if (bytes == 2u) { memcpy(buffer, src, 2); return 2u; }
        memcpy(buffer, src, bytes);
        return bytes;
    }
    if (address >= 0x1000000u && address < 0x1004000u && bytes <= 0x1004000u - address)
    {
        memcpy(buffer, nds->ARM9.DTCM + (address - 0x1000000u), bytes);
        return bytes;
    }
    uint32_t done = 0;
    for (; done < bytes; done++)
    {
        const uint32_t a = address + done;
        if (a < 0x400000u) buffer[done] = nds->MainRAM[a & nds->MainRAMMask];
        else if (a >= 0x1000000u && a < 0x1004000u) buffer[done] = nds->ARM9.DTCM[a - 0x1000000u];
        else break;
    }
    return done;
}

// ---------------------------------------------------------------- what happens
void RC_CCONV Event(const rc_client_event_t* e, rc_client_t*)
{
    switch (e->type)
    {
    case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED:
        if (e->achievement)
            Say("ACHIEVEMENT: " + Shown(e->achievement->title, 40) + " (" + std::to_string(e->achievement->points) + ")");
        break;
    case RC_CLIENT_EVENT_GAME_COMPLETED:
        Say("EVERY ACHIEVEMENT UNLOCKED!");
        break;
    case RC_CLIENT_EVENT_SERVER_ERROR:
        if (e->server_error) Say("RETROACHIEVEMENTS: " + Shown(e->server_error->error_message, 50));
        break;
    case RC_CLIENT_EVENT_DISCONNECTED:
        Say("RETROACHIEVEMENTS: OFFLINE. UNLOCKS ARE SENT WHEN BACK ONLINE");
        break;
    case RC_CLIENT_EVENT_RECONNECTED:
        Say("RETROACHIEVEMENTS: BACK ONLINE");
        break;
    default:
        break;
    }
}

void RC_CCONV Log(const char* message, const rc_client_t*)
{
    fprintf(stderr, "[rcheevos] %s\n", message);
    fflush(stderr);
}

// (Short: beside THIS GAME in the pause menu's box. What went wrong, if anything, is g_detail.)
void UpdateGameLine()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (!g_account || !g_raOn.load(std::memory_order_relaxed)) { g_gameLine = "-"; return; }
    if (g_hashing || g_loading) { g_gameLine = "LOADING..."; return; }
    if (!g_loaded)
    {
        if (g_gameLine.empty()) g_gameLine = "-";
        return;
    }
    if (g_cheats) { g_gameLine = "PAUSED (CHEATS ON)"; return; }
    rc_client_user_game_summary_t s;
    rc_client_get_user_game_summary(g_client, &s);
    g_gameLine = s.num_core_achievements == 0 ? "NONE YET"
               : std::to_string(s.num_unlocked_achievements) + " OF " + std::to_string(s.num_core_achievements) + " UNLOCKED";
}

void RC_CCONV GameLoaded(int result, const char* error, rc_client_t*, void*)
{
    g_loading = false;
    if (result == RC_OK)
    {
        g_loaded = true;
        const rc_client_game_t* game = rc_client_get_game_info(g_client);
        g_gameTitle = (game && game->title && *game->title) ? Shown(game->title, 36) : std::string();
        rc_client_user_game_summary_t s;
        rc_client_get_user_game_summary(g_client, &s);
        if (s.num_core_achievements == 0)
        {
            g_gameLine = "NONE YET";
            Say("RETROACHIEVEMENTS: " + Shown(game ? game->title : "", 30) + ": NO ACHIEVEMENTS YET");
        }
        else
        {
            UpdateGameLine();
            Say("RETROACHIEVEMENTS: " + Shown(game ? game->title : "", 30) + " (" +
                std::to_string(s.num_unlocked_achievements) + " OF " +
                std::to_string(s.num_core_achievements) + " UNLOCKED)");
        }
        g_stateVersion++;
        return;
    }
    g_gameTitle.clear();
    if (result == RC_NO_GAME_LOADED || result == RC_NOT_FOUND)
    {
        // (A ROM RetroAchievements does not know: another version, a hack without a set, or one changed.)
        g_gameLine = "NONE FOR THIS ROM";
        g_detail = "NOT A ROM IT KNOWS";
        Say("RETROACHIEVEMENTS: NO ACHIEVEMENTS FOR THIS ROM");
        g_stateVersion++;
        return;
    }
    g_gameLine = "COULD NOT LOAD";
    g_detail = Shown(error, 30);
    Say("RETROACHIEVEMENTS: COULD NOT LOAD: " + g_detail);
    g_stateVersion++;
}

void LoadGame()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (!g_client || !g_account || !g_raOn.load(std::memory_order_relaxed) || g_loaded || g_loading || g_hash.empty()) return;
    if (!rc_client_get_user_info(g_client)) return; // (after the login)
    g_loading = true;
    g_gameLine = "LOADING...";
    g_stateVersion++;
    rc_client_begin_load_game(g_client, g_hash.c_str(), GameLoaded, nullptr);
}

// The device's clock is plainly wrong (a year before this program or far after it).
static bool ClockLooksWrong()
{
    const time_t now = time(nullptr);
    const struct tm* t = gmtime(&now);
    const int year = t ? t->tm_year + 1900 : 0;
    return year < 2026 || year > 2040;
}

void RC_CCONV LoggedIn(int result, const char* error, rc_client_t*, void*)
{
    g_loggingIn = false;
    if (result == RC_OK)
    {
        const rc_client_user_t* u = rc_client_get_user_info(g_client);
        if (u && g_account)
        {
#ifdef __vita__
            g_pendingUser = u->username ? u->username : "";
            g_pendingToken = u->token ? u->token : "";
            g_pendingAccountState = 1;
            g_loginError.clear();
            g_needSave.store(true, std::memory_order_release);
#else
            g_account->user = u->username ? u->username : g_account->user;
            g_account->token = u->token ? u->token : "";
            g_loginError.clear();
            if (g_save) g_save();
#endif
            Say("RETROACHIEVEMENTS: LOGGED IN AS " + Shown(u->display_name ? u->display_name : u->username, 30));
        }
        LoadGame();
        g_stateVersion++;
        return;
    }
    // The server's certificate not taken, or the secure connection refused: most often the
    // device's clock is wrong (a Switch set years ahead makes every certificate look out of
    // date). Also any failed connection while the clock is plainly wrong.
    const bool credentials = result == RC_INVALID_CREDENTIALS || result == RC_EXPIRED_TOKEN;
    g_loginClock = !credentials && ((error && (strstr(error, "certificate") || strstr(error, "SSL"))) || ClockLooksWrong());
    g_loginError = result == RC_INVALID_CREDENTIALS ? "WRONG USER NAME OR PASSWORD"
                 : result == RC_EXPIRED_TOKEN ? "LOGIN EXPIRED: LOG IN AGAIN"
                 : g_loginClock ? "COULD NOT CHECK THE SERVER: IS THIS DEVICE'S DATE AND TIME RIGHT?"
                 : Shown(error, 30);
    if (g_loginClock) fprintf(stderr, "[achievements] login failed, the clock may be wrong: %s\n", error ? error : "");
    if (g_loginError.empty()) g_loginError = "ERROR " + std::to_string(result);
    // (A token the server no longer takes: logged out, to log in again with the password.)
    if ((result == RC_INVALID_CREDENTIALS || result == RC_EXPIRED_TOKEN) && g_account)
    {
#ifdef __vita__
        g_pendingUser.clear();
        g_pendingToken.clear();
        g_pendingAccountState = 2;
        g_needSave.store(true, std::memory_order_release);
#else
        g_account->token.clear();
        if (g_save) g_save();
#endif
    }
    Say("RETROACHIEVEMENTS: LOGIN FAILED: " + g_loginError);
    g_stateVersion++;
}

void LoginWithToken()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (!g_client || !g_account || !g_account->on || g_account->token.empty() || g_loggingIn) return;
    if (rc_client_get_user_info(g_client)) return;
    g_loggingIn = true;
    g_stateVersion++;
    rc_client_begin_login_with_token(g_client, g_account->user.c_str(), g_account->token.c_str(), LoggedIn, nullptr);
}
}

// ---------------------------------------------------------------- the interface

void Start(Account* account, const std::string& product, std::function<void()> save)
{
    if (g_client) return;
    g_account = account;
    g_raOn.store(account && account->on, std::memory_order_release);
    g_save = std::move(save);
    g_client = rc_client_create(ReadMemory, ServerCall);
    if (!g_client) return;
    // Casual only (achievements.h).
    rc_client_set_hardcore_enabled(g_client, 0);
#ifdef __vita__
    // Allow immediate activation on the background worker so toggling RA ON activates
    // even if the user already closed the pause menu.
    rc_client_set_allow_background_memory_reads(g_client, 1);
#else
    rc_client_set_allow_background_memory_reads(g_client, 0);
#endif
    rc_client_set_event_handler(g_client, Event);
#ifdef __vita__
    rc_client_set_get_time_millisecs_function(g_client, [](const rc_client_t*) -> rc_clock_t {
        return (rc_clock_t)(sceKernelGetProcessTimeWide() / 1000ULL);
    });
    rc_client_enable_logging(g_client, RC_CLIENT_LOG_LEVEL_INFO, Log);
#else
    rc_client_enable_logging(g_client, RC_CLIENT_LOG_LEVEL_WARN, Log);
#endif
    // "PokemonDSWidescreen/0.4.2 (Windows) rcheevos/12.5.0": the program as RetroAchievements
    // asks for it (its own name and version, never another emulator's).
    char clause[64] = {};
    rc_client_get_user_agent_clause(g_client, clause, sizeof clause);
    g_userAgent = product + " (" + SystemName() + ") " + clause;
    g_quit = false;
    g_worker = std::thread(Worker);
#ifdef __vita__
    g_evalQuit.store(false, std::memory_order_release);
    g_evalSema = sceKernelCreateSema("ra_eval", 0, 0, 1, nullptr);
    if (g_evalSema >= 0)
        g_evalThread = std::thread(EvalWorker);
#endif
    LoginWithToken();
}

std::string Fingerprint(const uint8_t* data, size_t size)
{
    char hash[33] = {};
    if (!data || !size || !rc_hash_generate_from_buffer(hash, RC_CONSOLE_NINTENDO_DS, data, size)) return std::string();
    return hash;
}

std::string Fingerprint(const std::vector<uint8_t>& rom)
{
    return Fingerprint(rom.data(), rom.size());
}

std::string FingerprintFile(const std::string& path)
{
    char hash[33] = {};
    if (path.empty() || !rc_hash_generate_from_file(hash, RC_CONSOLE_NINTENDO_DS, path.c_str())) return std::string();
    return hash;
}

std::string FingerprintGba(const std::vector<uint8_t>& rom)
{
    char hash[33] = {};
    if (rom.empty() || !rc_hash_generate_from_buffer(hash, RC_CONSOLE_GAMEBOY_ADVANCE, rom.data(), rom.size())) return std::string();
    return hash;
}

// Drops the game that was being followed, so another (a GBA game after a DS one, or the reverse)
// can take its place. The reader stays as the caller left it.
void UnloadGame()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (g_client && (g_loaded || g_loading))
    {
        rc_client_unload_game(g_client);
        g_loaded = g_loading = false;
    }
    g_hashing = false;
    g_hash.clear();
    g_gameTitle.clear();
    g_gameLine.clear();
    g_detail.clear();
    g_stateVersion++;
}

void SetGame(melonDS::NDS* nds, const std::string& fingerprint)
{
    g_read.store(nullptr);
    g_readUd.store(nullptr);
    g_nds = nds;
    UnloadGame();
    g_hash = fingerprint;
    fprintf(stderr, "[achievements] ROM fingerprint %s\n", g_hash.empty() ? "(none)" : g_hash.c_str());
    fflush(stderr);
    LoadGame();
}

void SetGameFileAsync(melonDS::NDS* nds, const std::string& romPath)
{
    g_read.store(nullptr);
    g_readUd.store(nullptr);
    g_nds = nds;
    if (romPath.empty()) return;
    {
        std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
        if (!g_hash.empty() || g_hashing.load())
        {
            LoadGame();
            return;
        }
        if (!g_client) return;
        g_hashing = true;
        g_gameLine = "LOADING...";
    }
    g_stateVersion++;
    Request r{romPath, "", "", nullptr, nullptr, true};
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        g_requests.push_back(std::move(r));
    }
    g_queueWake.notify_one();
}

void SetGameMemory(MemoryRead read, void* userdata, const std::string& fingerprint)
{
    g_nds = nullptr;
    g_readUd.store(userdata);
    g_read.store(read);
    UnloadGame();
    g_hash = fingerprint;
    fprintf(stderr, "[achievements] ROM fingerprint %s\n", g_hash.empty() ? "(none)" : g_hash.c_str());
    LoadGame();
}

void ClearGame()
{
    UnloadGame();
    g_nds = nullptr;
    g_read.store(nullptr);
    g_readUd.store(nullptr);
}

void Pump(bool paused);

void BeginSession(Account* account, const std::string& product, std::function<void()> save)
{
    if (g_client) return;
    Start(account, std::move(product), std::move(save));
    g_closeOnEnd = g_client != nullptr;
}

void EndSession()
{
    if (!g_client)
    {
        g_read.store(nullptr);
        g_readUd.store(nullptr);
        return;
    }
    const bool close = g_closeOnEnd;
    ClearGame();
    if (!close) return;
    // (An unlock that has not gone yet is sent before the client is closed. A connection that
    // never answers is given up after the request's own wait.)
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
    for (;;)
    {
        Pump(true);
        std::unique_lock<std::mutex> lock(g_queueMutex);
        if (g_requests.empty() && !g_busy.load()) break;
        if (std::chrono::steady_clock::now() >= deadline) break;
        g_queueWake.wait_for(lock, std::chrono::milliseconds(50));
    }
#ifdef __vita__
    StopEvalWorker();
#endif
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        g_quit = true;
    }
    g_queueWake.notify_all();
    if (g_worker.joinable()) g_worker.join();
    Pump(true);
    {
        // (Anything still queued belongs to this client, which is about to go.)
        std::lock_guard<std::mutex> lock(g_queueMutex);
        DrainPendingRequestsLocked();
        g_responses.clear();
    }
    {
        std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
        rc_client_destroy(g_client);
        g_client = nullptr;
        g_account = nullptr;
        g_raOn.store(false, std::memory_order_release);
#ifdef __vita__
        g_pendingAccountState = 0;
        g_pendingUser.clear();
        g_pendingToken.clear();
        g_needSave.store(false, std::memory_order_relaxed);
#endif
    }
    g_save = nullptr;
    g_closeOnEnd = false;
    g_loaded = g_loading = false;
}

bool Active()
{
    return g_raOn.load(std::memory_order_relaxed) &&
           g_loaded.load(std::memory_order_relaxed) &&
           !g_cheats.load(std::memory_order_relaxed);
}

bool Loaded()
{
    return g_raOn.load(std::memory_order_relaxed) &&
           g_loaded.load(std::memory_order_relaxed);
}

void DoFrame()
{
    if (!Active()) return;
#ifdef __vita__
    // Lock-free 60 Hz signal to the lowest-priority Core 1/3 EvalWorker (maxCount=1 semaphore
    // coalesces naturally if a previous eval is still running, with zero lost wakeups).
    if (g_evalSema >= 0) sceKernelSignalSema(g_evalSema, 1);
#else
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (g_client && Active()) rc_client_do_frame(g_client);
#endif
}

void Pump(bool paused)
{
    if (!g_client) return;
#ifdef __vita__
    if (g_needSave.exchange(false, std::memory_order_acquire))
    {
        bool shouldSave = false;
        {
            std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
            if (g_account)
            {
                if (g_pendingAccountState == 1)
                {
                    if (!g_pendingUser.empty()) g_account->user = g_pendingUser;
                    g_account->token = g_pendingToken;
                    shouldSave = true;
                }
                else if (g_pendingAccountState == 2)
                {
                    g_account->token.clear();
                    shouldSave = true;
                }
            }
            g_pendingAccountState = 0;
            g_pendingUser.clear();
            g_pendingToken.clear();
        }
        if (shouldSave && g_save) g_save();
    }
    // Periodically run rc_client_idle (at ~2 Hz when paused/cheats/unloaded) without taking
    // g_clientMutex every single frame on the UI thread (prevents lock contention with Worker/EvalWorker).
    static uint32_t idleTick = 0;
    if ((++idleTick & 31u) == 0u)
    {
        std::unique_lock<std::recursive_mutex> clientLock(g_clientMutex, std::try_to_lock);
        if (clientLock.owns_lock() && g_client)
        {
            if ((paused || g_cheats || !g_loaded) && g_raOn.load(std::memory_order_relaxed) && rc_client_get_user_info(g_client))
                rc_client_idle(g_client);
            UpdateGameLine();
        }
    }
#else
    for (;;)
    {
        Response r;
        {
            std::lock_guard<std::mutex> lock(g_queueMutex);
            if (g_responses.empty()) break;
            r = std::move(g_responses.front());
            g_responses.pop_front();
        }
        HandleResponse(std::move(r));
    }
    // (Without frames, rc_client's timed work: pings for rich presence, unlocks sent again.)
    {
        std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
        if (g_client && (paused || g_cheats || !g_loaded) && g_raOn.load(std::memory_order_relaxed) && rc_client_get_user_info(g_client))
            rc_client_idle(g_client);
    }
    UpdateGameLine();
#endif
}

void Reset()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (g_client && g_loaded) rc_client_reset(g_client);
}

void SetCheats(bool anyOn)
{
    if (anyOn == g_cheats) return;
    g_cheats = anyOn;
    if (g_loaded && g_account && g_account->on)
    {
        Say(anyOn ? "ACHIEVEMENTS PAUSED WHILE CHEATS ARE ON" : "ACHIEVEMENTS ON AGAIN");
        // (What was in progress while cheats were on does not count.)
        std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
        if (!anyOn) rc_client_reset(g_client);
    }
    UpdateGameLine();
    g_stateVersion++;
}

void SetOn(bool on)
{
    if (!g_account) return;
    {
        std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
        g_account->on = on;
        g_raOn.store(on, std::memory_order_release);
        if (g_save) g_save();
    }
    if (!g_client) return;
    if (on)
    {
        LoginWithToken();
        LoadGame();
    }
    else if (g_loaded || g_loading)
    {
        std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
        rc_client_unload_game(g_client);
        g_loaded = g_loading = false;
        g_gameTitle.clear();
        g_gameLine.clear();
    }
    UpdateGameLine();
    g_stateVersion++;
}

void Login(const std::string& user, const std::string& password)
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (!g_client || g_loggingIn || user.empty() || password.empty()) return;
    if (rc_client_get_user_info(g_client)) Logout();
    // (The user name is kept only once the login works: LoggedIn.)
    g_loggingIn = true;
    g_loginError.clear();
    g_detail.clear();
    g_stateVersion++;
    rc_client_begin_login_with_password(g_client, user.c_str(), password.c_str(), LoggedIn, nullptr);
}

void Logout()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (!g_client) return;
    if (g_loaded || g_loading) rc_client_unload_game(g_client);
    g_loaded = g_loading = false;
    rc_client_logout(g_client);
#ifdef __vita__
    g_pendingAccountState = 0;
    g_pendingUser.clear();
    g_pendingToken.clear();
    g_needSave.store(false, std::memory_order_relaxed);
#endif
    if (g_account)
    {
        g_account->token.clear();
        if (g_save) g_save();
    }
    g_gameTitle.clear();
    g_gameLine.clear();
    g_stateVersion++;
}

std::string AccountLine()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (!g_client) return "-";
    if (g_loggingIn) return "LOGGING IN...";
    if (const rc_client_user_t* u = rc_client_get_user_info(g_client))
        return Shown(u->display_name ? u->display_name : u->username, 18);
    if (!g_loginError.empty()) return g_loginClock ? "CHECK THE CLOCK" : "LOGIN FAILED";
#ifdef __vita__
    if (g_pendingAccountState == 1 && !g_pendingToken.empty())
        return Shown(!g_pendingUser.empty() ? g_pendingUser.c_str() : (g_account ? g_account->user.c_str() : ""), 18);
    if (g_pendingAccountState == 2)
        return "NOT LOGGED IN";
#endif
    if (g_account && !g_account->token.empty()) return Shown(g_account->user.c_str(), 18);
    return "NOT LOGGED IN";
}

std::string Detail()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    if (!g_loginError.empty() && !(g_client && rc_client_get_user_info(g_client))) return g_loginError;
    return g_detail;
}

bool LoggedIn()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
#ifdef __vita__
    if (g_pendingAccountState == 1) return !g_pendingToken.empty();
    if (g_pendingAccountState == 2) return false;
#endif
    return g_account && !g_account->token.empty();
}

std::string GameTitle()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    return g_gameTitle;
}

std::string GameLine()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    return g_gameLine.empty() ? "-" : g_gameLine;
}

unsigned StateVersion()
{
    return g_stateVersion.load();
}

bool Busy()
{
    return g_loggingIn || g_loading || g_hashing;
}

bool PopMessage(std::string& message)
{
    std::lock_guard<std::mutex> lock(g_msgMutex);
    if (g_messages.empty()) return false;
    message = std::move(g_messages.front());
    g_messages.pop_front();
    return true;
}

std::vector<Row> List()
{
    std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
    std::vector<Row> unlocked, locked;
    if (!g_client || !g_loaded) return unlocked;
    rc_client_achievement_list_t* list =
        rc_client_create_achievement_list(g_client, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
    if (!list) return unlocked;
    for (uint32_t b = 0; b < list->num_buckets; b++)
        for (uint32_t i = 0; i < list->buckets[b].num_achievements; i++)
        {
            const rc_client_achievement_t* a = list->buckets[b].achievements[i];
            if (!a) continue;
            Row r;
            r.title = a->title ? a->title : "";
            r.description = a->description ? a->description : "";
            r.progress = a->measured_progress;
            r.points = a->points;
            r.unlocked = a->unlocked != RC_CLIENT_ACHIEVEMENT_UNLOCKED_NONE;
            r.unlockTime = (int64_t)a->unlock_time;
            r.rarity = a->rarity;
            r.badge = a->badge_name;
            (r.unlocked ? unlocked : locked).push_back(std::move(r));
        }
    rc_client_destroy_achievement_list(list);
    unlocked.insert(unlocked.end(), locked.begin(), locked.end());
    return unlocked;
}

void SetBadgeFolder(const std::string& folder)
{
    g_badgeDir = folder;
}

unsigned BadgeVersion()
{
    return g_badgeVersion.load();
}

bool Badge(const std::string& name, bool locked, std::vector<uint32_t>& argb, int& w, int& h, bool fetch)
{
    if (!BadgeNameOk(name)) return false;
    bool queueFetch = false;
    {
        std::lock_guard<std::mutex> bLock(g_badgeMutex);
        BadgePixels& b = g_badges[name];
        if (b.state == 0)
        {
            // (First from the folder; else asked of the server, on the requests' thread.)
            std::string bytes;
            if (!g_badgeDir.empty() && ReadBadgeFile(g_badgeDir + "/" + name + ".png", bytes) && DecodeBadge(bytes, b)) {}
            else if (fetch && g_client)
            {
                b.state = 1;
                queueFetch = true;
            }
            else if (!g_client) b.state = 3;
        }
        if (b.state == 2)
        {
            argb = locked ? b.grey : b.px;
            w = b.w;
            h = b.h;
            return true;
        }
    }
    if (queueFetch)
    {
        Request r{"https://media.retroachievements.org/Badge/" + name + ".png", "", "", nullptr, new std::string(name)};
        std::lock_guard<std::mutex> lock(g_queueMutex);
        g_requests.push_back(std::move(r));
        g_queueWake.notify_one();
    }
    return false;
}

bool LoginForToken(const std::string& user, const std::string& password, const std::string& product,
                   std::string& outUser, std::string& outToken, std::string& error)
{
    if (user.empty() || password.empty())
    {
        error = "USER NAME AND PASSWORD NEEDED";
        return false;
    }
    rc_api_login_request_t params = {};
    params.username = user.c_str();
    params.password = password.c_str();
    rc_api_request_t request;
    if (rc_api_init_login_request(&request, &params) != RC_OK)
    {
        error = "COULD NOT MAKE THE REQUEST";
        return false;
    }
    int status = 0;
    std::string body;
    const bool sent = HttpPost(request.url, request.post_data ? request.post_data : "", request.content_type ? request.content_type : "",
                               product + " (" + SystemName() + ")", status, body, error);
    rc_api_destroy_request(&request);
    if (!sent)
    {
        if (error.empty()) error = "NO CONNECTION";
        return false;
    }
    rc_api_server_response_t answer = {};
    answer.body = body.c_str();
    answer.body_length = body.size();
    answer.http_status_code = status;
    rc_api_login_response_t response = {};
    const int rc = rc_api_process_login_server_response(&response, &answer);
    const bool ok = rc == RC_OK && response.response.succeeded && response.api_token && *response.api_token;
    if (ok)
    {
        outUser = response.username ? response.username : user;
        outToken = response.api_token;
    }
    else
        error = response.response.error_message && *response.response.error_message ? response.response.error_message
              : status ? "THE SERVER SAID NO (" + std::to_string(status) + ")" : "NO ANSWER";
    rc_api_destroy_login_response(&response);
    fprintf(stderr, "[achievements] login from the game list: %s\n", ok ? "done" : error.c_str());
    return ok;
}

void Stop()
{
    if (!g_client) return;
#ifdef __vita__
    StopEvalWorker();
#endif
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        g_quit = true;
        DrainPendingRequestsLocked();
        g_queueWake.notify_all();
    }
    // (A request on its way is left to finish on its own: the program is ending.)
    fprintf(stderr, "[exit] achievements: letting the request thread go%s\n", g_busy.load() ? " (it is in a request)" : "");
    fflush(stderr);
#if defined(__SWITCH__) || defined(__vita__)
    // (Idle, it ends by itself the moment it is told to quit: joined cleanly before exit.
    // If busy in a network request, wait briefly then leave detached so exit never hangs.)
#ifdef __vita__
    extern void HttpStop(bool on);
    HttpStop(true);
#endif
    bool workerJoined = false;
    if (g_worker.joinable())
    {
        for (int i = 0; i < 40 && g_busy.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!g_busy.load()) { g_worker.join(); workerJoined = true; }
        else new std::thread(std::move(g_worker));
    }
#ifdef __vita__
    if (workerJoined) ShutdownNetwork();
#endif
#else
    if (g_worker.joinable()) g_worker.detach();
#endif
    fprintf(stderr, "[exit] achievements: the game's set%s\n", g_loaded ? " unloaded" : "");
    fflush(stderr);
    {
        std::lock_guard<std::recursive_mutex> clientLock(g_clientMutex);
        if (g_client && g_loaded) rc_client_unload_game(g_client);
        g_client = nullptr;
        g_loaded = false;
        g_raOn.store(false, std::memory_order_release);
    }
    g_nds = nullptr;
    g_read.store(nullptr);
    g_readUd.store(nullptr);
    // (Not destroyed: the request thread may still hand it an answer. The program ends next.)
}

}
