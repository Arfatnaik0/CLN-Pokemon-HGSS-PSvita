// PS Vita platform layer interface for pokeheartgold-vita.
// Kept free of <psp2/*> headers so frontend/ and melonDS/ do not see Vita macros.
#pragma once
#ifdef __vita__
#include <atomic>
#include <cstdint>
#include <string>

namespace VitaPlatform
{
constexpr size_t kRomPrefixBytes = 4u * 1024u * 1024u;
inline size_t g_romPrefixLen = 0;
inline size_t g_romTotalLen = 0;
inline const uint8_t* g_romPrefixPtr = nullptr;

inline size_t RomPrefixBytes() { return g_romPrefixLen; }
inline size_t RomTotalLength() { return g_romTotalLen; }

/// Demand-paged ROM loader: reads only the 4 MB header/ARM9/ARM7/FNT/FAT prefix upfront
/// (~0.3s) and serves any byte past the prefix from an 8 MB 4-way LRU cache via sceIoPread.
bool InitRomPager(const char* path, size_t totalLen, uint8_t* prefixBuf, size_t prefixLen);

/// Read ROM bytes [offset, offset + len) from prefix or 8 MB LRU page cache (pads 0xFF at EOF).
void ReadRomBytes(size_t offset, size_t len, void* dst);

/// Close demand-paged ROM handle and release cache memory.
void CloseRomPager();

/// Initialize in-memory PlayStation button prompt ROM overlay (icons + dialogue glyphs/text).
void InitButtonPrompts(bool byLabel);

/// Update in-memory PlayStation button prompt overlay when the PS VITA / DS POSITIONS setting toggles.
void SetButtonPromptsByLabel(bool byLabel);
bool HasDexRomPatch();

// Legacy shims kept compatible for any caller referencing StopRomStream / EnsureRomRange.
inline void StopRomStream() { CloseRomPager(); }
inline void EnsureRomRange(size_t, size_t) {}

#ifndef VITA_TITLEID_STR
#ifdef VITA_GAME_PT
#define VITA_TITLEID_STR "PKMNPT001"
#elif defined(VITA_GAME_SGP)
#define VITA_TITLEID_STR "PKMNSGP01"
#elif defined(VITA_GAME_SS)
#define VITA_TITLEID_STR "PKMNSS001"
#else
#define VITA_TITLEID_STR "PKMNHG001"
#endif
#endif
#ifndef VITA_DATA_DIR_STR
#ifdef VITA_GAME_PT
#define VITA_DATA_DIR_STR "PKMNPT"
#elif defined(VITA_GAME_SGP)
#define VITA_DATA_DIR_STR "PKMNSGP"
#elif defined(VITA_GAME_SS)
#define VITA_DATA_DIR_STR "PKMNSS"
#else
#define VITA_DATA_DIR_STR "PKMNHG"
#endif
#endif
#ifndef VITA_APP_NAME_STR
#ifdef VITA_GAME_PT
#define VITA_APP_NAME_STR "Pokemon Platinum"
#elif defined(VITA_GAME_SGP)
#define VITA_APP_NAME_STR "Pokemon Sacred Gold+"
#elif defined(VITA_GAME_SS)
#define VITA_APP_NAME_STR "Pokemon SoulSilver"
#else
#define VITA_APP_NAME_STR "Pokemon HeartGold"
#endif
#endif

constexpr int kScreenWidth = 960;
constexpr int kScreenHeight = 544;
constexpr const char* kTitleId = VITA_TITLEID_STR;
constexpr const char* kAppTitle = VITA_APP_NAME_STR;
constexpr const char* kDataRoot = "ux0:data/" VITA_DATA_DIR_STR;
constexpr const char* kRomsDir = "ux0:data/" VITA_DATA_DIR_STR "/roms";
constexpr const char* kSavesDir = "ux0:data/" VITA_DATA_DIR_STR "/saves";

/// Initialize Vita clocks, data directories, log redirection, and launch argv.
bool Start(int& argc, char**& argv);

/// Return current local wall-clock time from sceRtcGetCurrentClockLocalTime.
bool LocalTime(int& year, int& month, int& day, int& hour, int& minute, int& second);

/// Format clock frequencies and free user/CDRAM memory for frame-time profiling.
std::string Status();

/// Spawn the emulation worker thread pinned to Core 0 with a 4 MB stack.
bool StartThread(void (*entry)(void*), void* arg);

/// Join and clean up the emulation worker thread.
void JoinThread();

/// Probe whether CapUnlocker / Core 3 (0x80000) is usable on this device.
bool ProbeCore3();

/// Returns true iff Core 3 (0x80000) was verified available by ProbeCore3().
bool HasCore3();

/// Move the SDL/UI main thread off Core 0 onto Core 2 so ARM9 runs uncontended.
void MoveMainThread();

/// Pin a melonDS/widescreen helper thread based on SsrThreads role:
///  0 = primary 3D (Core 1, prio 96), 4 = secondary 3D (Core 3, prio 96),
///  8 = tertiary 3D (Core 2, prio 120), 5 = SPU (Core 2, prio 112),
///  6 = 2D A (Core 3, prio 104), 7 = 2D B (Core 1|Core 3, prio 104),
/// -1 = wide lists (Cores 1..3, prio 168), 1..3 = wide raster (Cores 1..3, prio 176).
void PinHelperThread(int role);

/// Initialize sceCtrl and sceTouch front capacitive touch sampling.
void InitInput();

/// Sample front touch panel and scale 1920x1088 coordinates into 960x544 screen space.
bool PollFrontTouch(int& x960, int& y544);

/// Translate 960x544 Vita touch coordinates into 256x192 DS coordinates within an active HUD rect.
bool MapHudTouchToDS(int x960, int y544, int boxX, int boxY, int boxW, int boxH, int& dsX, int& dsY);

/// Poll Vita L1 / SELECT / R1 trigger edge states for quick drawer/touch-view toggles.
void PollTriggers(bool& toggleDrawerEdge, bool& holdTouchView);

/// Return file size cleanly via sceIoGetstat.
bool FileSize(const char* path, size_t& outLen);

/// Fast unbuffered chunked read via sceIoOpen/sceIoRead (2 MB chunks) with optional progress callback.
bool ReadExact(const char* path, uint8_t* dst, size_t len, void (*onProgress)(size_t done, size_t total, void* user) = nullptr, void* user = nullptr);

/// Flush logs cleanly before exit.
void Finish();

/// Terminate the Vita process cleanly.
[[noreturn]] void ForceExit();
} // namespace VitaPlatform
#endif
