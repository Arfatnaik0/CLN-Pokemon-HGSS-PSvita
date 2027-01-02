// PS Vita entry setup, Newlib heap configuration, clock scaling, and ux0:data/PKMNHG|PKMNSS|PKMNPT storage.
#ifdef __vita__
#include "vita_platform.h"
#include "vita_diag.h"
#include "vita_button_prompts.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <unistd.h>
#include <vector>

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/sysmodule.h>

// Non-static stb_image implementation (needed by launcher thumbnails and ThemePack::ZipRead inflate).
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "thirdparty/stb_image.h"
#undef STB_IMAGE_IMPLEMENTATION

// 112 MB Newlib heap: reserves ~194 MB freeUser at boot so ensure_cache_allocated()
// can lock a 64-96 MB OS user-memblock ROM cache BEFORE vitaGL claims the remaining pool.
int _newlib_heap_size_user = 112 * 1024 * 1024;
unsigned int sceLibcHeapSize = 112 * 1024 * 1024;
// Override VitaSDK's tiny 32 KB default pthread stack size so std::thread workers
// (SoftRenderer, WideAccess::Draw, ListHelper) never overflow their stacks.
extern "C" unsigned int _pthread_stack_default_user = 512 * 1024;
// 1 MB main thread stack so main() + rcheevos game-set/RichPresence parsing never overflow.
unsigned int sceUserMainThreadStackSize = 1024 * 1024;

namespace
{
std::vector<std::string> g_args;
std::vector<char*> g_argv;
std::string g_romPath;
std::string g_savePath;
std::string g_cfgPath;

int vita_init_hardware()
{
    const int result = scePowerSetArmClockFrequency(VITA_CPU_MHZ);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    return result;
}

void ensure_dir(const char* path)
{
    sceIoMkdir(path, 0777);
}

bool ends_with_nds(const char* name)
{
    const size_t n = strlen(name);
    if (n < 4) return false;
    const char* ext = name + n - 4;
    return (tolower((unsigned char)ext[0]) == '.' &&
            tolower((unsigned char)ext[1]) == 'n' &&
            tolower((unsigned char)ext[2]) == 'd' &&
            tolower((unsigned char)ext[3]) == 's');
}

bool file_exists(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

bool rom_matches_lang(const std::string& path, char want_lang_char)
{
    if (!want_lang_char) return true;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    unsigned char hdr[0x58] = {};
    const size_t got = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    if (got < 0x10) return false;
#ifdef VITA_GAME_PT
    // Only accept exact matching game code (CPUE Rev 1 for EN; never route EU CPUP onto CPUE AOT code).
    if (hdr[0x0C] != 'C' || hdr[0x0D] != 'P' || hdr[0x0E] != 'U' || hdr[0x0F] != want_lang_char)
        return false;
    if (want_lang_char == 'E' && got >= 0x1Fu && hdr[0x1E] != 1u)
        return false;
    return true;
#elif defined(VITA_GAME_SGP)
    // Prefer Sacred Gold Plus ROMs (HeartGold USA IPKE base with expanded 129-entry ARM9 overlay table).
    if (hdr[0x0C] != 'I' || hdr[0x0D] != 'P' || hdr[0x0E] != 'K' || hdr[0x0F] != 'E') return false;
    if (got < sizeof(hdr)) return false;
    const uint32_t ovt_size = (uint32_t)hdr[0x54] | ((uint32_t)hdr[0x55] << 8) |
                              ((uint32_t)hdr[0x56] << 16) | ((uint32_t)hdr[0x57] << 24);
    return ovt_size >= 129u * 32u;
#else
    return hdr[0x0C] == 'I' && hdr[0x0D] == 'P' &&
           (hdr[0x0E] == 'K' || hdr[0x0E] == 'G') && hdr[0x0F] == want_lang_char;
#endif
}

std::string find_rom_in_dir(const char* dir_path, char prefer_lang_char = 0)
{
    DIR* d = opendir(dir_path);
    if (!d) return {};
    std::vector<std::string> candidates;
    while (struct dirent* ent = readdir(d))
    {
        if (ent->d_name[0] == '.') continue;
        if (ends_with_nds(ent->d_name))
            candidates.emplace_back(std::string(dir_path) + "/" + ent->d_name);
    }
    closedir(d);
    std::sort(candidates.begin(), candidates.end());
    if (candidates.empty()) return {};
    if (prefer_lang_char)
    {
        for (const std::string& p : candidates)
            if (rom_matches_lang(p, prefer_lang_char))
                return p;
    }
    return candidates.front();
}

std::string detect_save_name(const std::string& rom_path)
{
#ifdef VITA_GAME_SGP
    // Keep Sacred Gold Plus saves strictly isolated from vanilla HeartGold saves
    // because SGP stores custom extra-Bag / Plus-settings save chunks.
    (void)rom_path;
    return "sacredgoldplus.sav";
#else
    FILE* f = fopen(rom_path.c_str(), "rb");
    if (f)
    {
        char hdr[0x10] = {};
        const size_t got = fread(hdr, 1, sizeof(hdr), f);
        fclose(f);
        if (got == sizeof(hdr))
        {
            if (memcmp(hdr + 0x0C, "IPK", 3) == 0) return "heartgold.sav";
            if (memcmp(hdr + 0x0C, "IPG", 3) == 0) return "soulsilver.sav";
            if (memcmp(hdr + 0x0C, "CPU", 3) == 0) return "platinum.sav";
        }
    }
#ifdef VITA_GAME_PT
    return "platinum.sav";
#elif defined(VITA_GAME_SS)
    return "soulsilver.sav";
#else
    return "heartgold.sav";
#endif
#endif
}
} // namespace

namespace VitaPlatform
{
namespace
{
bool ensure_cache_allocated();
// Pass 22: Non-blocking ring-buffered async stderr -> ux0:data/<PKMNHG|PKMNSS>/game.log writer.
// Eliminates ~340-351 ms synchronous ux0: sceIoWrite stalls on Core 2 during [perf]/[touch] logs
// while still flushing safely every ~250 ms and draining completely on VitaPlatform::Finish().
constexpr size_t kLogRingSize = 128 * 1024;
char g_logRing[kLogRingSize];
char g_logLineBuf[4096];
size_t g_logHead = 0; // write offset
size_t g_logTail = 0; // read offset
std::mutex g_logMtx;
int g_logFd = -1;
SceUID g_logThread = -1;
std::atomic<bool> g_logStop{false};
std::atomic<bool> g_logAsyncReady{false};

void drain_async_log_once()
{
    char tmp[8192];
    for (;;)
    {
        size_t n = 0;
        {
            std::lock_guard<std::mutex> lk(g_logMtx);
            if (g_logHead == g_logTail) break;
            const size_t avail = (g_logHead >= g_logTail)
                ? (g_logHead - g_logTail)
                : (kLogRingSize - g_logTail);
            n = std::min(avail, sizeof(tmp));
            memcpy(tmp, g_logRing + g_logTail, n);
            g_logTail = (g_logTail + n) % kLogRingSize;
        }
        if (g_logFd >= 0 && n > 0)
        {
            size_t off = 0;
            while (off < n)
            {
                const ssize_t w = write(g_logFd, tmp + off, n - off);
                if (w <= 0) break;
                off += (size_t)w;
            }
        }
    }
}

int async_log_thread(SceSize, void*)
{
    const int mask = SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2 |
        (VitaPlatform::HasCore3() ? SCE_KERNEL_CPU_MASK_SYSTEM : 0);
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), mask);
    while (!g_logStop.load(std::memory_order_acquire))
    {
        drain_async_log_once();
        sceKernelDelayThread(250 * 1000);
    }
    drain_async_log_once();
    return 0;
}

_READ_WRITE_RETURN_TYPE async_log_write(struct _reent*, void*, const char* buf, _READ_WRITE_BUFSIZE_TYPE len)
{
    if (len <= 0 || !buf) return 0;
    const size_t n = (size_t)len;
    std::lock_guard<std::mutex> lk(g_logMtx);
    const size_t used = (g_logHead >= g_logTail)
        ? (g_logHead - g_logTail)
        : (kLogRingSize - g_logTail + g_logHead);
    const size_t freeSpace = (kLogRingSize - 1u) - used;
    const size_t take = std::min(n, freeSpace);
    if (take > 0)
    {
        const size_t first = std::min(take, kLogRingSize - g_logHead);
        memcpy(g_logRing + g_logHead, buf, first);
        if (take > first)
            memcpy(g_logRing, buf + first, take - first);
        g_logHead = (g_logHead + take) % kLogRingSize;
    }
    return (_READ_WRITE_RETURN_TYPE)len;
}

void start_async_log_thread()
{
    if (!g_logAsyncReady.load(std::memory_order_relaxed) || g_logThread >= 0) return;
    g_logStop.store(false, std::memory_order_relaxed);
    g_logThread = sceKernelCreateThread("async_log", async_log_thread, 140, 0x8000, 0, 0, nullptr);
    if (g_logThread >= 0 && sceKernelStartThread(g_logThread, 0, nullptr) < 0)
    {
        sceKernelDeleteThread(g_logThread);
        g_logThread = -1;
    }
}

void stop_async_log_thread()
{
    if (g_logThread >= 0)
    {
        g_logStop.store(true, std::memory_order_release);
        sceKernelWaitThreadEnd(g_logThread, nullptr, nullptr);
        sceKernelDeleteThread(g_logThread);
        g_logThread = -1;
    }
    if (g_logAsyncReady.load(std::memory_order_relaxed))
        drain_async_log_once();
}

// Updated only on physical reads. Status reports deltas over the same window as frame timings.
std::atomic<uint32_t> g_readCount{0}, g_readMicros{0};
}

bool Start(int& argc, char**& argv)
{
    (void)argc;
    const int clockResult = vita_init_hardware();

    ensure_dir("ux0:data");
    ensure_dir(kDataRoot);
    ensure_dir(kRomsDir);
    ensure_dir(kSavesDir);
    ensure_dir((std::string(kDataRoot) + "/cheats").c_str());

    std::string log_path = std::string(kDataRoot) + "/game.log";
    if (FILE* logf = freopen(log_path.c_str(), "w", stderr))
    {
        setvbuf(logf, g_logLineBuf, _IOLBF, sizeof(g_logLineBuf));
        g_logFd = fileno(logf);
        if (g_logFd >= 0)
        {
            logf->_write = async_log_write;
            g_logAsyncReady.store(true, std::memory_order_release);
        }
    }

    fprintf(stderr, "[vita] %s (%s) booting (ARM=%dMHz BUS=%dMHz GPU=%dMHz)\n",
            kTitleId, kAppTitle,
            scePowerGetArmClockFrequency(),
            scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency());
#ifndef VITA_LANG_STR
#define VITA_LANG_STR "EN"
#endif
#ifndef VITA_RELEASE_VERSION_STR
#define VITA_RELEASE_VERSION_STR "v1.0.0"
#endif
    fprintf(stderr, "[vita] build=vita-perf-pass-48 (" VITA_RELEASE_VERSION_STR " lang=%s) requestedARM=%dMHz result=0x%08x\n",
            VITA_LANG_STR, VITA_CPU_MHZ, (unsigned)clockResult);

    // Move main thread off Core 0 BEFORE SDL_Init / audio / splash so child OS threads inherit Core 2,
    // and probe CapUnlocker Core 3 (0x80000) before any workers start.
    MoveMainThread();
    ProbeCore3();
    start_async_log_thread();

    const char want_lang_char = (strcmp(VITA_LANG_STR, "ES") == 0) ? 'S'
                              : (strcmp(VITA_LANG_STR, "FR") == 0) ? 'F'
                              : (strcmp(VITA_LANG_STR, "DE") == 0) ? 'D'
                              : (strcmp(VITA_LANG_STR, "IT") == 0) ? 'I' : 'E';
#ifdef VITA_GAME_PT
    const char* preferred[] = {
        "ux0:data/" VITA_DATA_DIR_STR "/platinum.nds",
        "ux0:data/" VITA_DATA_DIR_STR "/roms/platinum.nds",
    };
#elif defined(VITA_GAME_SGP)
    const char* preferred[] = {
        "ux0:data/" VITA_DATA_DIR_STR "/sacredgoldplus.nds",
        "ux0:data/" VITA_DATA_DIR_STR "/roms/sacredgoldplus.nds",
    };
#elif defined(VITA_GAME_SS)
    const char* preferred[] = {
        "ux0:data/" VITA_DATA_DIR_STR "/soulsilver.nds",
        "ux0:data/" VITA_DATA_DIR_STR "/roms/soulsilver.nds",
    };
#else
    const char* preferred[] = {
        "ux0:data/" VITA_DATA_DIR_STR "/heartgold.nds",
        "ux0:data/" VITA_DATA_DIR_STR "/roms/heartgold.nds",
    };
#endif
    // First prefer a ROM matching this binary's language (supports switching between multiple
    // regional ROMs via the LiveArea Language Switcher), then fall back to the default ROM order.
    for (const char* p : preferred)
    {
        if (file_exists(p) && rom_matches_lang(p, want_lang_char))
        {
            g_romPath = p;
            break;
        }
    }
    if (g_romPath.empty())
    {
        std::string cand = find_rom_in_dir(kRomsDir, want_lang_char);
        if (!cand.empty() && rom_matches_lang(cand, want_lang_char)) g_romPath = cand;
    }
    if (g_romPath.empty())
    {
        std::string cand = find_rom_in_dir(kDataRoot, want_lang_char);
        if (!cand.empty() && rom_matches_lang(cand, want_lang_char)) g_romPath = cand;
    }
    if (g_romPath.empty())
    {
        for (const char* p : preferred)
        {
            if (file_exists(p)) { g_romPath = p; break; }
        }
    }
    if (g_romPath.empty()) g_romPath = find_rom_in_dir(kRomsDir);
    if (g_romPath.empty()) g_romPath = find_rom_in_dir(kDataRoot);

    if (g_romPath.empty())
    {
        fprintf(stderr, "[vita] ERROR: No .nds ROM found in %s or %s\n", kDataRoot, kRomsDir);
        return false;
    }
#ifdef VITA_GAME_SGP
    if (!rom_matches_lang(g_romPath, want_lang_char))
    {
        fprintf(stderr, "[vita] WARNING: '%s' does not match Sacred Gold Plus EN signature (IPKE + >=129 overlays); AOT chunks may mismatch!\n",
                g_romPath.c_str());
    }
#endif

    g_savePath = std::string(kSavesDir) + "/" + detect_save_name(g_romPath);
    g_cfgPath = std::string(kDataRoot) + "/settings.cfg";

    g_args.clear();
    g_args.emplace_back(argc > 0 && argv && argv[0] ? argv[0] : "app0:eboot.bin");
    g_args.push_back(g_romPath);
    g_args.emplace_back("--save");
    g_args.push_back(g_savePath);
    g_args.emplace_back("--config");
    g_args.push_back(g_cfgPath);
    g_args.emplace_back("--layout");
    g_args.emplace_back("merged");

    g_argv.clear();
    for (auto& s : g_args) g_argv.push_back(&s[0]);
    g_argv.push_back(nullptr);

    argc = (int)g_args.size();
    argv = g_argv.data();

    InitInput();
    ensure_cache_allocated();
    {
        unsigned char romHdr[0x58] = {};
        size_t romBytes = 0;
        FileSize(g_romPath.c_str(), romBytes);
        if (FILE* rf = fopen(g_romPath.c_str(), "rb"))
        {
            const size_t got = fread(romHdr, 1, sizeof(romHdr), rf);
            fclose(rf);
            if (got >= 0x58)
            {
                const uint32_t ovtSz = (uint32_t)romHdr[0x54] | ((uint32_t)romHdr[0x55] << 8) |
                                       ((uint32_t)romHdr[0x56] << 16) | ((uint32_t)romHdr[0x57] << 24);
                fprintf(stderr, "[vita] ROM header: code=%c%c%c%c rev=%u ovl=%u size=%lu\n",
                        isprint(romHdr[0x0C]) ? romHdr[0x0C] : '?',
                        isprint(romHdr[0x0D]) ? romHdr[0x0D] : '?',
                        isprint(romHdr[0x0E]) ? romHdr[0x0E] : '?',
                        isprint(romHdr[0x0F]) ? romHdr[0x0F] : '?',
                        (unsigned)romHdr[0x1E], (unsigned)(ovtSz / 32u), (unsigned long)romBytes);
            }
        }
    }
    fprintf(stderr, "[vita] ROM=%s SAVE=%s %s\n", g_romPath.c_str(), g_savePath.c_str(), Status().c_str());
    fflush(stderr);
    if (g_logAsyncReady.load(std::memory_order_relaxed))
        drain_async_log_once();
    return true;
}

bool LocalTime(int& year, int& month, int& day, int& hour, int& minute, int& second)
{
    SceDateTime dt = {};
    if (sceRtcGetCurrentClockLocalTime(&dt) < 0) return false;
    year = dt.year;
    month = dt.month;
    day = dt.day;
    hour = dt.hour;
    minute = dt.minute;
    second = dt.second;
    return true;
}

std::string Status()
{
    SceKernelFreeMemorySizeInfo mem = {};
    mem.size = sizeof(mem);
    sceKernelGetFreeMemorySize(&mem);
    char buf[160];
    const uint32_t reads = g_readCount.exchange(0, std::memory_order_relaxed);
    const uint32_t readUs = g_readMicros.exchange(0, std::memory_order_relaxed);
    snprintf(buf, sizeof(buf), "ARM %dMHz GPU %dMHz freeUser=%dMB freeCDRAM=%dMB ROM reads=%u ioMs=%.2f",
             scePowerGetArmClockFrequency(),
             scePowerGetGpuClockFrequency(),
             mem.size_user / (1024 * 1024),
             mem.size_cdram / (1024 * 1024), (unsigned)reads, readUs / 1000.0);
    return buf;
}

bool FileSize(const char* path, size_t& outLen)
{
    outLen = 0;
    SceIoStat st = {};
    if (sceIoGetstat(path, &st) < 0 || st.st_size <= 0) return false;
    outLen = (size_t)st.st_size;
    return true;
}

bool ReadExact(const char* path, uint8_t* dst, size_t len, void (*onProgress)(size_t done, size_t total, void* user), void* user)
{
    const SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    const SceUInt32 t0 = sceKernelGetProcessTimeLow();
    constexpr size_t kChunk = 2 * 1024 * 1024;
    size_t done = 0;
    while (done < len)
    {
        const size_t want = std::min(kChunk, len - done);
        const int r = sceIoRead(fd, dst + done, (SceSize)want);
        if (r <= 0)
        {
            sceIoClose(fd);
            return false;
        }
        done += (size_t)r;
        if (onProgress) onProgress(done, len, user);
    }
    sceIoClose(fd);
    const unsigned ms = (unsigned)((sceKernelGetProcessTimeLow() - t0) / 1000u);
    fprintf(stderr, "[vita] ReadExact %lu MB in %u ms\n", (unsigned long)(len / (1024 * 1024)), ms);
    fflush(stderr);
    return true;
}

namespace
{
// 96 MB / 64 MB 4-way set-associative page cache (up to 384 sets x 4 ways x 64 KB pages) for demand-paged ROM reads,
// pre-allocated from Vita OS user memory BEFORE vitaGL init so vglInitExtended does not starve the ROM cache.
constexpr size_t kPageShift = 16; // 64 KB
constexpr size_t kPageSize = 1u << kPageShift;
constexpr size_t kWays = 4;
constexpr size_t kMaxSets = 512; // up to 512 x 4 x 64 KB = 128 MB
constexpr size_t kMaxPages = kMaxSets * kWays;

SceUID g_romFd = -1;
size_t g_romUsedEnd = 0;
std::mutex g_romPagerMutex;
SceUID g_cacheMemBlock = -1;
uint8_t* g_cachePtr = nullptr;
std::unique_ptr<uint8_t[]> g_cacheHeapFallback;
size_t g_numSets = 0;
uint32_t g_cacheTags[kMaxPages] = {};
uint32_t g_cacheLru[kMaxPages] = {};
uint32_t g_cacheTick = 0;
std::atomic<uint32_t> g_lastReadDoneUs{0};
uint32_t g_cacheHits = 0, g_cacheMisses = 0;
VitaButtonPrompts::Overlay g_buttonPrompts;
std::atomic<bool> g_buttonPromptsActive{false};

void reset_cache_tags()
{
    for (size_t i = 0; i < kMaxPages; i++)
    {
        g_cacheTags[i] = 0xFFFFFFFFu;
        g_cacheLru[i] = 0;
    }
    g_cacheTick = 0;
    g_cacheHits = g_cacheMisses = 0;
}

bool ensure_cache_allocated()
{
    if (g_cachePtr && g_numSets > 0) return true;
    // Leave at least ~76 MB of freeUser for SDL2 + vitaGL (with 24 MB ram_threshold) + OS thread
    // stacks + plugins (PSVshell/overlays/RetroAchievements) so plugin-heavy Vitas step down
    // cleanly to a 64/32/16 MB ROM cache instead of exhausting freeUser (C2-12828-1).
    SceKernelFreeMemorySizeInfo mem = {};
    mem.size = sizeof(mem);
    sceKernelGetFreeMemorySize(&mem);
    const size_t freeUserMB = mem.size_user / (1024 * 1024);
    const size_t trySets[] = { 384, 256, 128, 64 }; // 96 MB, 64 MB, 32 MB, 16 MB
    for (size_t sets : trySets)
    {
        const size_t cacheMB = (sets * kWays * kPageSize) / (1024 * 1024);
        if (freeUserMB > 0 && cacheMB + 76 > freeUserMB && sets > 64)
            continue;
        const SceSize bytes = (SceSize)(sets * kWays * kPageSize);
        const SceUID uid = sceKernelAllocMemBlock("rom_cache", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, bytes, nullptr);
        if (uid >= 0)
        {
            void* base = nullptr;
            if (sceKernelGetMemBlockBase(uid, &base) >= 0 && base)
            {
                g_cacheMemBlock = uid;
                g_cachePtr = (uint8_t*)base;
                g_numSets = sets;
                return true;
            }
            sceKernelFreeMemBlock(uid);
        }
    }
    // Fallback to 16 MB in Newlib heap if OS memblock allocation failed.
    g_numSets = 64;
    g_cacheHeapFallback = std::make_unique<uint8_t[]>(g_numSets * kWays * kPageSize);
    g_cachePtr = g_cacheHeapFallback.get();
    return g_cachePtr != nullptr;
}

size_t page_set_base(size_t pageIdx)
{
    const size_t set = g_numSets == 384 ? pageIdx % 384 : pageIdx & (g_numSets - 1);
    return set * kWays;
}

const uint8_t* get_page_locked(size_t pageIdx)
{
    const size_t setBase = page_set_base(pageIdx);
    size_t victim = setBase;
    uint32_t oldest = 0xFFFFFFFFu;
    for (size_t w = 0; w < kWays; w++)
    {
        const size_t slot = setBase + w;
        if (g_cacheTags[slot] == (uint32_t)pageIdx)
        {
            ++g_cacheHits;
            g_cacheLru[slot] = ++g_cacheTick;
            return g_cachePtr + slot * kPageSize;
        }
        if (g_cacheTags[slot] == 0xFFFFFFFFu)
        {
            victim = slot;
            oldest = 0;
            break;
        }
        if (g_cacheLru[slot] < oldest)
        {
            oldest = g_cacheLru[slot];
            victim = slot;
        }
    }

    if ((++g_cacheMisses & 255u) == 0)
        fprintf(stderr, "[vita-rom] page cache hits=%u misses=%u\n", g_cacheHits, g_cacheMisses);
    uint8_t* dst = g_cachePtr + victim * kPageSize;
    const size_t off = pageIdx << kPageShift;
    if (off >= g_romUsedEnd || g_romFd < 0)
    {
        memset(dst, 0xFF, kPageSize);
    }
    else
    {
        const size_t want = std::min(kPageSize, g_romUsedEnd - off);
        size_t got = 0;
        const uint32_t previousStage = VitaDiag::stage.load(std::memory_order_relaxed);
        VitaDiag::detail.store((uint32_t)pageIdx, std::memory_order_relaxed);
        VitaDiag::stage.store(10, std::memory_order_relaxed); // ROM page read
        const SceUInt32 readStart = sceKernelGetProcessTimeLow();
        while (got < want)
        {
            const int r = sceIoPread(g_romFd, dst + got, (SceSize)(want - got), (SceOff)(off + got));
            if (r <= 0)
            {
                fprintf(stderr, "[vita-rom] read failed at %08lx after %lu/%lu bytes: 0x%08x\n",
                    (unsigned long)off, (unsigned long)got, (unsigned long)want, (unsigned)r);
                break;
            }
            got += (size_t)r;
        }
        const uint32_t done = sceKernelGetProcessTimeLow();
        g_lastReadDoneUs.store(done, std::memory_order_relaxed);
        const uint32_t readUs = done - readStart;
        g_readMicros.fetch_add(readUs, std::memory_order_relaxed);
        g_readCount.fetch_add(1, std::memory_order_relaxed);
        const unsigned readMs = readUs / 1000u;
        if (readMs >= 100)
            fprintf(stderr, "[vita-rom] slow page %lu: %u ms\n", (unsigned long)pageIdx, readMs);
        VitaDiag::stage.store(previousStage, std::memory_order_relaxed);
        if (got < kPageSize) memset(dst + got, 0xFF, kPageSize - got);
    }
    g_cacheTags[victim] = (uint32_t)pageIdx;
    g_cacheLru[victim] = ++g_cacheTick;
    return dst;
}
// Only publish complete pages into empty ways. Reads happen outside the pager
// lock, and demand-loaded pages always win a race with a speculative read.
SceUID g_warmThread = -1;
std::atomic<bool> g_stopWarm{false};
alignas(64) uint8_t g_warmBuffer[2 * kPageSize];
constexpr uint16_t kHeartGoldPages[] = {
    107, 108, 109, 110, 111, 115, 125, 130, 131, 132, 133, 134,
    136, 170, 213, 214, 215, 216, 217, 218, 219, 220, 227, 228,
    229, 230, 231, 297, 499, 501, 506, 509, 510, 511, 512, 516,
    517, 518, 519, 526, 542, 544, 554, 556, 575, 584, 651, 654,
    655, 694, 703, 722, 723, 725, 728, 729, 730, 731, 732, 733,
    734, 775, 776, 880, 1077, 1078, 1110, 1117, 1126, 1134, 1135, 1188,
    1203, 1204, 1205, 1206, 1207, 1212, 1236, 1237, 1238, 1252, 1265, 1266,
    1267, 1268, 1269, 1270, 1271, 1275, 1276, 1310, 1311, 1327, 1654, 1655,
    1721,
};

size_t empty_slot_locked(size_t page)
{
    const size_t base = page_set_base(page);
    for (size_t slot = base; slot < base + kWays; ++slot)
    {
        if (g_cacheTags[slot] == page) return kMaxPages;
        if (g_cacheTags[slot] == UINT32_MAX) return slot;
    }
    return kMaxPages;
}

int warm_rom(SceSize, void*)
{
    const size_t first = (g_romPrefixLen + kPageSize - 1) >> kPageShift;
    const size_t end = (g_romUsedEnd + kPageSize - 1) >> kPageShift;
    unsigned published = 0;
    auto warm = [&](size_t page, size_t pages) {
        if (page < first || page >= end) return;
        pages = std::min(pages, end - page);
        {
            std::lock_guard<std::mutex> lock(g_romPagerMutex);
            if (empty_slot_locked(page) == kMaxPages &&
                (pages == 1 || empty_slot_locked(page + 1) == kMaxPages)) return;
        }
        const size_t offset = page << kPageShift;
        const size_t bytes = std::min(pages * kPageSize, g_romUsedEnd - offset);
        size_t got = 0;
        while (got < bytes)
        {
            const int n = sceIoPread(g_romFd, g_warmBuffer + got, bytes - got, offset + got);
            if (n <= 0) return;
            got += n;
        }
        if (bytes < pages * kPageSize)
            memset(g_warmBuffer + bytes, 0xFF, pages * kPageSize - bytes);
        for (size_t i = 0; i < pages; ++i)
        {
            std::lock_guard<std::mutex> lock(g_romPagerMutex);
            const size_t slot = empty_slot_locked(page + i);
            if (slot == kMaxPages) continue;
            memcpy(g_cachePtr + slot * kPageSize, g_warmBuffer + i * kPageSize, kPageSize);
            g_cacheTags[slot] = page + i;
            g_cacheLru[slot] = 0; // first candidate for eviction until a game read touches it
            ++published;
        }
    };

    // Seed this cartridge's measured boot, house warp and New Bark working set.
    // Other revisions still get sequential read-ahead from their own ROM.
    if (g_romPrefixLen >= 0x160 && !memcmp(g_romPrefixPtr + 12, "IPKE", 4) &&
        g_romPrefixPtr[0x15e] == 0x1f && g_romPrefixPtr[0x15f] == 0x16)
    {
        for (size_t i = 0; i < sizeof(kHeartGoldPages) / sizeof(kHeartGoldPages[0]); ++i)
        {
            if (g_stopWarm.load()) return 0;
            const size_t start = kHeartGoldPages[i];
            const bool pair = i + 1 < sizeof(kHeartGoldPages) / sizeof(kHeartGoldPages[0]) &&
                              kHeartGoldPages[i + 1] == start + 1;
            warm(start, pair ? 2 : 1);
            if (pair) ++i;
        }
    }
    const size_t limit = std::min(end, first + g_numSets * kWays);
    for (size_t page = first; page < limit; page += 2)
    {
        if (g_stopWarm.load()) return 0;
        // Leave the storage queue to the foreground during a burst of cold reads.
        for (;;)
        {
            const uint32_t last = g_lastReadDoneUs.load(std::memory_order_relaxed);
            const uint32_t elapsed = sceKernelGetProcessTimeLow() - last;
            if (!last || elapsed >= 10000) break;
            sceKernelDelayThread(10000 - elapsed);
            if (g_stopWarm.load()) return 0;
        }
        warm(page, std::min<size_t>(2, limit - page));
    }
    fprintf(stderr, "[vita-rom] background read-ahead cached %u pages\n", published);
    return 0;
}
} // namespace

bool InitRomPager(const char* path, size_t totalLen, uint8_t* prefixBuf, size_t prefixLen)
{
    CloseRomPager();
    if (!path || !prefixBuf || totalLen == 0 || prefixLen == 0) return false;

    const SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return false;

    const SceUInt32 t0 = sceKernelGetProcessTimeLow();
    const size_t prefixBytes = std::min(totalLen, prefixLen);
    size_t done = 0;
    while (done < prefixBytes)
    {
        const int r = sceIoRead(fd, prefixBuf + done, (SceSize)(prefixBytes - done));
        if (r <= 0)
        {
            sceIoClose(fd);
            return false;
        }
        done += (size_t)r;
    }

    size_t usedEnd = totalLen;
    if (prefixBytes >= 0x84)
    {
        const uint32_t hdrUsed = (uint32_t)prefixBuf[0x80] | ((uint32_t)prefixBuf[0x81] << 8) |
                                 ((uint32_t)prefixBuf[0x82] << 16) | ((uint32_t)prefixBuf[0x83] << 24);
        if (hdrUsed >= 0x4000 && hdrUsed < totalLen)
            usedEnd = std::min(totalLen, (size_t)hdrUsed + kPageSize);
    }

    std::lock_guard<std::mutex> lock(g_romPagerMutex);
    g_romFd = fd;
    g_romPrefixPtr = prefixBuf;
    g_romPrefixLen = prefixBytes;
    g_romTotalLen = totalLen;
    g_romUsedEnd = usedEnd;
    if (!ensure_cache_allocated())
    {
        sceIoClose(fd);
        g_romFd = -1;
        return false;
    }
    reset_cache_tags();
    g_lastReadDoneUs.store(0, std::memory_order_relaxed);
    g_stopWarm.store(false);
    g_warmThread = sceKernelCreateThread("rom_read_ahead", warm_rom, 144, 0x8000, 0, 0, nullptr);
    if (g_warmThread >= 0 && sceKernelStartThread(g_warmThread, 0, nullptr) < 0)
    {
        sceKernelDeleteThread(g_warmThread);
        g_warmThread = -1;
    }

    const unsigned ms = (unsigned)((sceKernelGetProcessTimeLow() - t0) / 1000u);
    const unsigned cacheMB = (unsigned)((g_numSets * kWays * kPageSize) / (1024 * 1024));
    fprintf(stderr, "[vita] Demand-paged ROM ready: prefix %lu KB in %u ms + %u MB 64KB-LRU cache (%s, used %lu MB of %lu MB)\n",
            (unsigned long)(prefixBytes / 1024), ms, cacheMB,
            g_cacheMemBlock >= 0 ? "user-memblock" : "heap",
            (unsigned long)(usedEnd / (1024 * 1024)),
            (unsigned long)(totalLen / (1024 * 1024)));
    fflush(stderr);
    if (g_logAsyncReady.load(std::memory_order_relaxed))
        drain_async_log_once();
    return true;
}

namespace
{
void read_raw_rom_locked(size_t offset, size_t len, uint8_t* out)
{
    if (offset >= g_romTotalLen)
    {
        memset(out, 0xFF, len);
        return;
    }
    if (offset + len > g_romTotalLen)
    {
        const size_t valid = g_romTotalLen - offset;
        memset(out + valid, 0xFF, len - valid);
        len = valid;
    }
    if (g_romPrefixPtr && offset < g_romPrefixLen)
    {
        const size_t n = std::min(len, g_romPrefixLen - offset);
        memcpy(out, g_romPrefixPtr + offset, n);
        offset += n;
        out += n;
        len -= n;
        if (len == 0) return;
    }
    while (len > 0)
    {
        const size_t pageIdx = offset >> kPageShift;
        const size_t inPage = offset & (kPageSize - 1);
        const size_t chunk = std::min(len, kPageSize - inPage);
        const uint8_t* page = get_page_locked(pageIdx);
        memcpy(out, page + inPage, chunk);
        offset += chunk;
        out += chunk;
        len -= chunk;
    }
}
} // namespace

void InitButtonPrompts(bool byLabel)
{
    std::lock_guard<std::mutex> lock(g_romPagerMutex);
    if (g_romTotalLen == 0) return;
    auto rawRead = [](size_t off, size_t len, void* dst) {
        read_raw_rom_locked(off, len, (uint8_t*)dst);
    };
    const bool ok = g_buttonPrompts.Init(rawRead, g_romTotalLen, byLabel);
    g_buttonPromptsActive.store(ok && g_buttonPrompts.Active(), std::memory_order_release);
}

void SetButtonPromptsByLabel(bool byLabel)
{
    std::lock_guard<std::mutex> lock(g_romPagerMutex);
    if (!g_buttonPrompts.Active()) return;
    auto rawRead = [](size_t off, size_t len, void* dst) {
        read_raw_rom_locked(off, len, (uint8_t*)dst);
    };
    g_buttonPrompts.SetByLabel(rawRead, byLabel);
}

bool HasDexRomPatch()
{
    return g_buttonPromptsActive.load(std::memory_order_relaxed) && g_buttonPrompts.HasDexPatch();
}

void ReadRomBytes(size_t offset, size_t len, void* dst)
{
    if (!dst || len == 0) return;
    uint8_t* const origOut = (uint8_t*)dst;
    const size_t origOff = offset;
    const size_t origLen = len;
    if (g_romPrefixPtr && offset + len <= g_romPrefixLen &&
        !g_buttonPromptsActive.load(std::memory_order_acquire))
    {
        memcpy(origOut, g_romPrefixPtr + offset, len);
        return;
    }

    std::lock_guard<std::mutex> lock(g_romPagerMutex);
    read_raw_rom_locked(origOff, origLen, origOut);
    if (g_buttonPromptsActive.load(std::memory_order_relaxed))
        g_buttonPrompts.Apply(origOff, origLen, origOut);
}

void CloseRomPager()
{
    // The worker borrows the fd and prefix until it exits.
    if (g_warmThread >= 0)
    {
        g_stopWarm.store(true);
        sceKernelWaitThreadEnd(g_warmThread, nullptr, nullptr);
        sceKernelDeleteThread(g_warmThread);
        g_warmThread = -1;
    }
    std::lock_guard<std::mutex> lock(g_romPagerMutex);
    g_buttonPromptsActive.store(false, std::memory_order_release);
    g_buttonPrompts.Clear();
    if (g_romFd >= 0)
    {
        sceIoClose(g_romFd);
        g_romFd = -1;
    }
    g_romPrefixPtr = nullptr;
    g_romPrefixLen = 0;
    g_romTotalLen = 0;
    g_romUsedEnd = 0;
    reset_cache_tags();
}

void Finish()
{
    CloseRomPager();
    if (g_cacheMemBlock >= 0)
    {
        sceKernelFreeMemBlock(g_cacheMemBlock);
        g_cacheMemBlock = -1;
        g_cachePtr = nullptr;
        g_numSets = 0;
    }
    fflush(stderr);
    fflush(stdout);
    stop_async_log_thread();
}

[[noreturn]] void ForceExit()
{
    Finish();
    sceKernelExitProcess(0);
    for (;;) {}
}
} // namespace VitaPlatform
#endif
