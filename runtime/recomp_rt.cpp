// Dispatcher for recompiled chunks.
// Modified 2026 for the PS Vita single-screen port.
//
// Several overlays are linked at the same addresses, so an address alone does not
// identify code. A chunk is only entered after its bytes have been compared with
// what is in emulated memory, and every recompiled instruction re-checks its own
// opcode, so a stale chunk can never execute the wrong instruction.
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "NDS.h"
#include "ARM.h"
#include "GPU.h"
#include "GPU3D.h"
#include "ARMInterpreter.h"
#include "SsrWatch.h"
#include "recomp_rt.h"
#include "recomp_api.h"
#include "recomp_loops.h"
#ifdef __vita__
#include "vita_diag.h"
#endif

using namespace melonDS;

bool rc_single = false;
RcStats rc_stats;
u32 rc_frame = 1;
u32 rc_section_last_frame[512];
RcChunkFn rc_bios_irq_fn = nullptr;

// Direct AOT ARMv7 ASM 4-way set-associative fast-cache (4096 sets x 4 ways = 128 KB, 32B/set = 1 L1/L2 cache line).
// Eliminates Goldenrod 2-way conflict misses (indMiss 31-47/f) with zero extra cache-line touches on hit.
constexpr u32 kRcAsmFastCacheSets = 4096u;
constexpr u32 kRcAsmFastCacheSetMask = kRcAsmFastCacheSets - 1u;
struct RcAsmFastSet { u32 key0; void* pc0; u32 key1; void* pc1; u32 key2; void* pc2; u32 key3; void* pc3; };
extern "C" {
u32 rc_asm_flat_ok = 0;
u32 rc_asm_allow_cache = 0;
u64 rc_asm_slow_op_count = 0;
u64 rc_asm_ind_miss_count = 0;
alignas(64) RcAsmFastSet rc_asm_fast_cache[kRcAsmFastCacheSets] = {};
u32 rc_diag_ring[32] = {};
u32 rc_diag_pos = 0;
}
static u16 rc_asm_ephemeral_slots[kRcAsmFastCacheSets];
static u8 rc_asm_ephemeral_mark[kRcAsmFastCacheSets];
static u32 rc_asm_ephemeral_count = 0;

extern "C" void rc_asm_c_record_ephemeral(u32 slot)
{
    slot &= kRcAsmFastCacheSetMask;
    if (!rc_asm_ephemeral_mark[slot])
    {
        rc_asm_ephemeral_mark[slot] = 1;
        rc_asm_ephemeral_slots[rc_asm_ephemeral_count++] = (u16)slot;
    }
}

namespace
{
const u32 kMainBase = 0x02000000, kMainEnd = 0x02400000;
const u32 kItcmBase = 0x01FF8000, kItcmEnd = 0x02000000;
const u32 kLowBase = kItcmBase, kLowSpan = kMainEnd - kItcmBase;
const u32 kBiosBase = 0xFFFF0000, kBiosEnd = 0xFFFF1000;

// Chunk index + 1 for every halfword of executable address space; 0 means nothing stamped.
std::vector<u32> viewLow(kLowSpan >> 1);
std::vector<u32> viewBios((kBiosEnd - kBiosBase) >> 1);
u32 dsProtectSec = ~0u, dsProtectBase = 0, dsProtectEnd = 0;
u32 sgpReserveSec = ~0u;
const RcPortableGame* portableGame = nullptr;

std::vector<u32> chunkLastFrame;

struct Probe
{
    u32 addr;
    u32 section;
    u32 lastFrame;
    u32 next; // next probe at the same address (index + 1), for overlays that share addresses
    u32 chunk; // the chunk the address is in (~0u: none): a function is not always a chunk's start
    RcHook hook = nullptr; // called on every entry (rc_add_hook), not only once a frame
    void* hookUser = nullptr;
};
std::vector<Probe> probes;
std::vector<u32> probeHead; // per halfword of main RAM: first probe index + 1
std::vector<u8> chunkHasProbe; // 0=none, 1=probe-only, 2=has hook
u64 stamps = 0, evictions = 0;

struct RcChunkMeta
{
    u32 page0 = 0;
    u32 page1 = 0;
    u32 validGen0 = 0;
    u32 validGen1 = 0;
    u32 checkEnd = 0;
    u16 puPage0 = 0;
    u16 puPage1 = 0;
    u8 kind = 2; // 0 = MainRAM, 1 = ITCM, 2 = BIOS9
};
std::vector<RcChunkMeta> chunkMeta;

// Layer 3 fast memory page tables (0x02000000..0x02FFFFFF -> 4096 x 4KB pages = 16 KB on Vita)
// Entry layout: bits 31..12 = 4KB-aligned host page base, bit 11 = cached MainRAM (LDM/STM 2+n),
//               bits 10..6 = d16 cycles, bits 5..0 = d32 cycles; 0 = slow path.
alignas(64) uintptr_t rc_fast_read[4096] = {};
alignas(64) uintptr_t rc_fast_write[4096] = {};
alignas(64) RcFastCacheEntry rc_fast_cache[kRcFastCacheSize] = {};
std::vector<void*> rc_direct_fn;
u32 rc_built_mem_epoch = ~0u;
u32 rc_seen_inval_epoch = 0;
u32 rc_fast_cache_frame = ~0u;
// Slots in rc_fast_cache belonging to probe-only chunks or short overlays that must be
// cleared once per frame (so probes & rc_section_last_frame stay 100% frame-accurate)
// without wiping the 32 KB cache of permanent main/ITCM indirect targets every frame.
u16 rc_ephemeral_slots[kRcFastCacheSize];
u8 rc_ephemeral_mark[kRcFastCacheSize];
u32 rc_ephemeral_count = 0;

struct RcArPatch { u32 addr; u8 orig; };
struct RcArOvlPatch { u32 addr; u32 pageGen; u8 orig; u8 patched; };
std::vector<RcArPatch> rc_ar_sec0_patches;
std::vector<RcArOvlPatch> rc_ar_ovl_patches;

void EraseArOvlPatchesForPage(u32 page)
{
    if (rc_ar_ovl_patches.empty()) return;
    size_t w = 0;
    for (size_t i = 0; i < rc_ar_ovl_patches.size(); ++i)
    {
        if (((rc_ar_ovl_patches[i].addr >> 12) & 0x7FFu) != page)
            rc_ar_ovl_patches[w++] = rc_ar_ovl_patches[i];
    }
    rc_ar_ovl_patches.resize(w);
}

bool HasArOvlPatchOnPage(u32 page)
{
    for (const RcArOvlPatch& p : rc_ar_ovl_patches)
        if (((p.addr >> 12) & 0x7FFu) == page) return true;
    return false;
}
std::vector<u8> rc_ar_bypass_chunk;
bool rc_ar_has_bypass = false;
bool rc_ar_sec0_dirty = false; // full fallback only if >256 chunks reachable

void ClearFastChains()
{
    memset(rc_fast_cache, 0, sizeof(rc_fast_cache));
    memset(rc_ephemeral_mark, 0, sizeof(rc_ephemeral_mark));
    rc_ephemeral_count = 0;
    memset(rc_asm_fast_cache, 0, sizeof(rc_asm_fast_cache));
    memset(rc_asm_ephemeral_mark, 0, sizeof(rc_asm_ephemeral_mark));
    rc_asm_ephemeral_count = 0;
    if (!rc_direct_fn.empty())
        std::fill(rc_direct_fn.begin(), rc_direct_fn.end(), nullptr);
}

inline void RecordEphemeralSlot(u32 slot)
{
    if (!rc_ephemeral_mark[slot])
    {
        rc_ephemeral_mark[slot] = 1;
        rc_ephemeral_slots[rc_ephemeral_count++] = (u16)slot;
    }
}

inline void ClearEphemeralFastCache()
{
    for (u32 i = 0; i < rc_ephemeral_count; i++)
    {
        const u32 s = rc_ephemeral_slots[i];
        rc_fast_cache[s].key = 0;
        rc_ephemeral_mark[s] = 0;
    }
    rc_ephemeral_count = 0;
    for (u32 i = 0; i < rc_asm_ephemeral_count; i++)
    {
        const u32 s = rc_asm_ephemeral_slots[i];
        if (rc_asm_ephemeral_mark[s] == 1)
        {
            rc_asm_fast_cache[s].key0 = 0;
            rc_asm_fast_cache[s].key1 = 0;
            rc_asm_fast_cache[s].key2 = 0;
            rc_asm_fast_cache[s].key3 = 0;
        }
        rc_asm_ephemeral_mark[s] = 0;
    }
    rc_asm_ephemeral_count = 0;
}

void ClearFastWriteRamPage(ARMv5* cpu, u32 ramPage)
{
    if (!cpu || !cpu->RcFastWrite) return;
    const u32 maskPages = (cpu->NDS.MainRAMMask >> 12) & 0xFFFu;
    const u32 stride = maskPages + 1u;
    const u32 base = ramPage & maskPages;
    for (u32 slot = base; slot < 4096u; slot += stride)
    {
        const u32 gaddr = 0x02000000u + (slot << 12);
        if ((gaddr & cpu->DTCMMask) != cpu->DTCMBase)
            rc_fast_write[slot] = 0;
    }
}

void RestoreFastWriteRamPage(ARMv5* cpu, u32 ramPage)
{
    if (!cpu || !cpu->RcFastWrite) return;
    const u32 ramMask = cpu->NDS.MainRAMMask;
    const u32 maskPages = (ramMask >> 12) & 0xFFFu;
    const u32 stride = maskPages + 1u;
    const u32 base = ramPage & maskPages;
    u8* const mainRam = cpu->NDS.MainRAM;
    const u32 itcmSize = cpu->ITCMSize;
    const u32 dtcmBase = cpu->DTCMBase;
    const u32 dtcmMask = cpu->DTCMMask;
    const u8* const puMap = cpu->PU_Map;
    for (u32 slot = base; slot < 4096u; slot += stride)
    {
        const u32 gaddr = 0x02000000u + (slot << 12);
        if (gaddr < itcmSize || (gaddr & dtcmMask) == dtcmBase)
            continue;
        const u32 p12 = gaddr >> 12;
        const u8 pu = puMap[p12];
        if (!(pu & 2u))
        {
            rc_fast_write[slot] = 0;
            continue;
        }
        const uintptr_t hostPage = (uintptr_t)(mainRam + (gaddr & ramMask));
        if ((hostPage & 0xFFFu) != 0)
        {
            rc_fast_write[slot] = 0;
            continue;
        }
        const bool cached = (pu & 0x10u) != 0;
        const u32 d32 = cached ? 3u : (u32)cpu->MemTimings[p12][2];
        const u32 d16 = cached ? 3u : (u32)cpu->MemTimings[p12][1];
        rc_fast_write[slot] = (d32 <= 63u && d16 <= 31u)
            ? (hostPage | d32 | (d16 << 6) | (cached ? (1u << 11) : 0u))
            : 0;
    }
}

void RebuildFastMem(ARMv5* cpu)
{
    const u32 ramMask = cpu->NDS.MainRAMMask;
    u8* const mainRam = cpu->NDS.MainRAM;
    u8* const dtcm = cpu->DTCM;
    const u32 itcmSize = cpu->ITCMSize;
    const u32 dtcmBase = cpu->DTCMBase;
    const u32 dtcmMask = cpu->DTCMMask;
    const u8* const puMap = cpu->PU_Map;

    for (u32 slot = 0; slot < 4096u; slot++)
    {
        const u32 gaddr = 0x02000000u + (slot << 12);
        if (gaddr < itcmSize)
        {
            rc_fast_read[slot] = 0;
            rc_fast_write[slot] = 0;
            continue;
        }
        const u32 p12 = gaddr >> 12;
        const u8 pu = puMap[p12];
        if ((gaddr & dtcmMask) == dtcmBase)
        {
            const uintptr_t hostPage = (uintptr_t)(dtcm + (gaddr & (DTCMPhysicalSize - 1u)));
            if ((hostPage & 0xFFFu) == 0)
            {
                const uintptr_t val = hostPage | 1u | (1u << 6);
                rc_fast_read[slot] = (pu & 1u) ? val : 0;
                rc_fast_write[slot] = (pu & 2u) ? val : 0;
            }
            else
            {
                rc_fast_read[slot] = 0;
                rc_fast_write[slot] = 0;
            }
        }
        else
        {
            const uintptr_t hostPage = (uintptr_t)(mainRam + (gaddr & ramMask));
            if ((hostPage & 0xFFFu) == 0)
            {
                const bool cached = (pu & 0x10u) != 0;
                const u32 d32 = cached ? 3u : (u32)cpu->MemTimings[p12][2];
                const u32 d16 = cached ? 3u : (u32)cpu->MemTimings[p12][1];
                if (d32 <= 63u && d16 <= 31u)
                {
                    const uintptr_t val = hostPage | d32 | (d16 << 6) | (cached ? (1u << 11) : 0u);
                    rc_fast_read[slot] = (pu & 1u) ? val : 0;
                    const u32 ramPage = p12 & 0x7FFu;
                    rc_fast_write[slot] = ((pu & 2u) && !rc_ram_page_active[ramPage]) ? val : 0;
                }
                else
                {
                    rc_fast_read[slot] = 0;
                    rc_fast_write[slot] = 0;
                }
            }
            else
            {
                rc_fast_read[slot] = 0;
                rc_fast_write[slot] = 0;
            }
        }
    }

    cpu->RcFastRead = rc_fast_read;
    cpu->RcFastWrite = rc_fast_write;
    cpu->RcMainRAM = mainRam;
    // NitroSDK reserves MainRAM top 128 KB (0x023E0000..0x023FFFFF, PU region 2, dataRW=0) for ARM7.
    // Track A inline fastmem restricts direct MainRAM loads/stores to 0x02000000..0x023DFFFF (992 pages = 3,968 KB)
    // and routes 0x023E0000..0x023FFFFF to slow PU-checked helpers.
    bool flatOk = (itcmSize <= 0x02000000u) && (dtcmBase == 0x027E0000u) &&
                  (dtcmMask == 0xFFFFC000u) && (ramMask >= 0x3FFFFFu) &&
                  (((uintptr_t)mainRam & 0xFFFu) == 0);
    u32 firstBadPage = 0xFFFFFFFFu;
    if (flatOk)
    {
        for (u32 p = 0; p < 992u; p++)
            if ((puMap[0x2000u + p] & 3u) != 3u) { flatOk = false; firstBadPage = 0x2000u + p; break; }
    }
    if (flatOk)
    {
        for (u32 p = 0; p < 4u; p++)
            if ((puMap[0x27E0u + p] & 3u) != 3u) { flatOk = false; firstBadPage = 0x27E0u + p; break; }
    }
    if (flatOk)
    {
        if ((puMap[0x04000u] & 0x13u) != 0x03u ||
            cpu->MemTimings[0x04000u][1] != 8u ||
            cpu->MemTimings[0x04000u][2] != 8u ||
            cpu->MemTimings[0x04000u][3] != 2u)
        {
            flatOk = false;
            firstBadPage = 0x04000u;
        }
    }
    const u32 newFlat = flatOk ? 1u : 0u;
    static u32 s_lastFlatLogged = 2u;
    if (newFlat != s_lastFlatLogged)
    {
        s_lastFlatLogged = newFlat;
        fprintf(stderr, "[rc-asm] flatOk=%u (itcm=0x%08x dtcm=0x%08x/0x%08x ramMask=0x%x ramAlign=0x%x badPage=0x%x frame=%u)\n",
                newFlat, itcmSize, dtcmBase, dtcmMask, ramMask, (u32)((uintptr_t)mainRam & 0xFFFu), firstBadPage, rc_frame);
        fflush(stderr);
    }
    rc_asm_flat_ok = newFlat;
    rc_built_mem_epoch = cpu->RcMemEpoch;
    ClearFastChains();
}

inline u32 FastCacheHash(u32 targetThumb)
{
    return ((targetThumb >> 1) ^ (targetThumb >> 13)) & kRcFastCacheMask;
}

// Addresses where Miss found no chunk, so that code run there by the interpreter (a
// section changed at run time, such as the copy-protection code that decrypts itself)
// does not search every section again for each instruction. An entry lasts a few
// frames, after which the address is looked up again (code may have been loaded there).
struct NoChunk
{
    u32 addr;  // address | thumb, 0 = empty
    u32 until; // rc_frame up to which it holds
    u32 epoch; // a code write makes a previous miss eligible for lookup again
};
NoChunk noChunk[4096];
const u32 kNoChunkFrames = 4;
inline NoChunk& NoChunkSlot(u32 key) { return noChunk[((key >> 1) ^ (key >> 13)) & 4095]; }

inline __attribute__((always_inline)) u32* ViewSlot(u32 addr)
{
    const u32 lowOff = addr - kLowBase;
    if (__builtin_expect(lowOff < kLowSpan, 1)) return &viewLow[lowOff >> 1];
    const u32 biosOff = addr - kBiosBase;
    if (biosOff < (kBiosEnd - kBiosBase)) return &viewBios[biosOff >> 1];
    return nullptr;
}

// For each executable page, keep the contiguous chunk range from each overlapping
// section, in section order. Overlays can share addresses with different contents.
struct PageChunkRange { u32 section, first, end; };
constexpr u32 kLowPages = kLowSpan >> 12;
std::vector<PageChunkRange> pageChunks[kLowPages + 1]; // final page is BIOS9

u32 CodePage(u32 addr)
{
    return (addr - kLowBase < kLowSpan) ? (addr - kLowBase) >> 12 : kLowPages;
}

void InvalidateChunkChains(u32 id)
{
    const RcChunk& c = rc_chunks[id];
    if (id < rc_direct_fn.size()) rc_direct_fn[id] = nullptr;
    const u32 step = c.thumb ? 2u : 4u;
    for (u32 a = c.start; a < c.end; a += step)
    {
        const u32 key = a | (u32)c.thumb;
        auto& entry = rc_fast_cache[FastCacheHash(key)];
        if ((entry.key & 0x03FFFFFFu) == key) entry.key = 0;
        auto& set = rc_asm_fast_cache[((key >> 1) ^ (key >> 13)) & kRcAsmFastCacheSetMask];
        if (set.key0 == key) set.key0 = 0;
        if (set.key1 == key) set.key1 = 0;
        if (set.key2 == key) set.key2 = 0;
        if (set.key3 == key) set.key3 = 0;
    }
}

void InvalidatePageChains(u32 addr)
{
    for (const auto& range : pageChunks[CodePage(addr)])
        for (u32 id = range.first; id < range.end; ++id)
        {
            auto& m = chunkMeta[id];
            if (!(m.validGen0 | m.validGen1)) continue;
            InvalidateChunkChains(id);
            m.validGen0 = m.validGen1 = 0;
        }
    if (++rc_code_inval_epoch == 0) memset(noChunk, 0, sizeof(noChunk));
}

const u8* GuestPtr(ARMv5* cpu, u32 addr)
{
    if (addr >= kBiosBase) return cpu->NDS.GetARM9BIOS().data() + (addr - kBiosBase);
    if (addr >= kMainBase) return cpu->NDS.MainRAM + (addr & cpu->NDS.MainRAMMask);
    return cpu->ITCM + (addr & (ITCMPhysicalSize - 1));
}

void Stamp(ARMv5* cpu, u32 id)
{
    const RcChunk& c = rc_chunks[id];
    for (u32 a = c.start; a < c.end; a += 2)
        if (u32* slot = ViewSlot(a)) *slot = id + 1;
    if (id < chunkMeta.size())
    {
        RcChunkMeta& m = chunkMeta[id];
        if (m.kind == 0)
        {
            m.validGen0 = rc_ram_page_gen[m.page0];
            m.validGen1 = rc_ram_page_gen[m.page1];
            if (c.section > 1u && c.section != sgpReserveSec)
            {
                rc_ram_page_active[m.page0] = 1;
                rc_ram_page_active[m.page1] = 1;
                ClearFastWriteRamPage(cpu, m.page0);
                if (m.page1 != m.page0) ClearFastWriteRamPage(cpu, m.page1);
            }
        }
        else if (m.kind == 1)
        {
            m.validGen0 = rc_itcm_page_gen[m.page0];
            m.validGen1 = rc_itcm_page_gen[m.page1];
            rc_itcm_page_active[m.page0] = 1;
            rc_itcm_page_active[m.page1] = 1;
        }
    }
    stamps++;
}

void Evict(u32 id)
{
    const RcChunk& c = rc_chunks[id];
    for (u32 a = c.start; a < c.end; a += 2)
        if (u32* slot = ViewSlot(a))
            if (*slot == id + 1) *slot = 0;
    if (id < chunkMeta.size())
    {
        chunkMeta[id].validGen0 = 0;
        chunkMeta[id].validGen1 = 0;
    }
    InvalidateChunkChains(id);
    evictions++;
}

// Finds a chunk whose code is really present at addr and stamps it. Returns chunk index + 1, or 0.
u32 Miss(ARMv5* cpu, u32 addr, bool thumb)
{
    for (const auto& range : pageChunks[CodePage(addr)])
    {
        const RcSection& sec = rc_sections[range.section];
        if (addr < sec.base || addr - sec.base >= sec.size || !sec.image) continue;
        u32 lo = range.first, hi = range.end;
        while (lo < hi)
        {
            u32 mid = (lo + hi) / 2;
            if (rc_chunks[mid].end <= addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= range.end) continue;
        const RcChunk& c = rc_chunks[lo];
        if (addr < c.start || (bool)c.thumb != thumb) continue;

        const u8* const guestPtr = GuestPtr(cpu, c.start);
        const u8* const imgPtr = sec.image + (c.start - sec.base);
        const u32 cLen = c.end - c.start;
        // Thumb chunks may start on a halfword boundary.
        u32 guestWord, imageWord;
        if (cLen >= sizeof(u32))
        {
            memcpy(&guestWord, guestPtr, sizeof(guestWord));
            memcpy(&imageWord, imgPtr, sizeof(imageWord));
            if (guestWord != imageWord) continue;
        }
        if (memcmp(imgPtr, guestPtr, cLen) != 0) continue;
        Stamp(cpu, lo);
        return lo + 1;
    }
    return 0;
}

bool RevalidateChunk(ARMv5* cpu, u32 id, u32 g0, u32 g1)
{
    const RcChunk& c = rc_chunks[id];
    const RcSection& sec = rc_sections[c.section];
    if (!sec.image) return false;
    if (memcmp(sec.image + (c.start - sec.base), GuestPtr(cpu, c.start), c.end - c.start) != 0)
        return false;
    RcChunkMeta& m = chunkMeta[id];
    m.validGen0 = g0;
    m.validGen1 = g1;
    if (m.kind == 0 && c.section > 1u && c.section != sgpReserveSec)
    {
        rc_ram_page_active[m.page0] = 1;
        rc_ram_page_active[m.page1] = 1;
        ClearFastWriteRamPage(cpu, m.page0);
        if (m.page1 != m.page0) ClearFastWriteRamPage(cpu, m.page1);
    }
    else if (m.kind == 1)
    {
        rc_itcm_page_active[m.page0] = 1;
        rc_itcm_page_active[m.page1] = 1;
    }
    return true;
}

void BuildChunkMeta()
{
    for (auto& ranges : pageChunks) ranges.clear();
    chunkMeta.resize(rc_num_chunks);
    for (u32 i = 0; i < rc_num_chunks; i++)
    {
        const RcChunk& c = rc_chunks[i];
        if (c.end > c.start && ViewSlot(c.start) && ViewSlot(c.end - 1))
        {
            for (u32 p = CodePage(c.start); p <= CodePage(c.end - 1); ++p)
            {
                auto& ranges = pageChunks[p];
                if (!ranges.empty() && ranges.back().section == c.section && ranges.back().end == i)
                    ranges.back().end = i + 1;
                else
                    ranges.push_back({c.section, i, i + 1});
            }
        }
        RcChunkMeta& m = chunkMeta[i];
        const u32 step = c.thumb ? 2u : 4u;
        if (c.start >= kMainBase && c.end <= 0x02800000u)
        {
            m.kind = 0;
            m.page0 = (c.start >> 12) & 0x7FFu;
            m.page1 = ((c.end - 1u) >> 12) & 0x7FFu;
            m.puPage0 = (u16)(c.start >> 12);
            m.puPage1 = (u16)((c.end + step) >> 12);
            m.checkEnd = c.end;
            m.validGen0 = 0;
            m.validGen1 = 0;
        }
        else if (c.start < kMainBase)
        {
            m.kind = 1;
            m.page0 = (c.start >> 12) & 7u;
            m.page1 = ((c.end - 1u) >> 12) & 7u;
            m.puPage0 = (u16)(c.start >> 12);
            m.puPage1 = (u16)((c.end - 1u) >> 12);
            m.checkEnd = c.end + 8u;
            m.validGen0 = 0;
            m.validGen1 = 0;
        }
        else
        {
            m.kind = 2;
            m.validGen0 = 1;
            m.validGen1 = 1;
        }
    }
}

void BailCommon(u32 section, u32 addr)
{
    rc_stats.guardFails++;
    if (u32* slot = ViewSlot(addr))
        if (*slot) Evict(*slot - 1);
    (void)section;
}
}

// Tables without the game's code (rc_register_portable): the game the ROM is, and where each
// chunk is in it (SoulSilver's addresses with that game's shifts applied).
namespace
{
const RcPortable* portable = nullptr;
bool portableLoaded = false;
std::vector<std::vector<u8>> portableImages;
std::vector<u32> portableImageBase; // where the ROM's overlay loads (another language's can be elsewhere)
std::vector<u32> chunkStart, chunkEnd;

// A SoulSilver address in section `sec` as it is in the game being played.
u32 Remap(u32 sec, u32 addr)
{
    if (!portableGame) return addr;
    const char* name = rc_sections[sec].name;
    for (unsigned i = 0; i < portableGame->numShifts; i++)
    {
        const RcPortableShift& sh = portableGame->shifts[i];
        if (addr >= sh.from && addr < sh.to && !strcmp(sh.section, name)) return addr + sh.shift;
    }
    return addr;
}

void ChunkAddresses()
{
    if (chunkStart.size() == rc_num_chunks) return;
    chunkStart.resize(rc_num_chunks);
    chunkEnd.resize(rc_num_chunks);
    for (u32 i = 0; i < rc_num_chunks; i++)
    {
        const RcChunk& c = rc_chunks[i];
        chunkStart[i] = Remap(c.section, c.start);
        chunkEnd[i] = chunkStart[i] + (c.end - c.start);
    }
}
}

bool rc_register_portable(const RcPortable* tables)
{
    portable = tables;
    return true;
}

bool rc_portable_needed() { return portable && !portableLoaded; }

bool rc_portable_knows(const char code[4])
{
    if (!portable) return !memcmp(code, "IPGE", 4) || !memcmp(code, "IPKE", 4);
    for (unsigned g = 0; g < portable->numGames; g++)
        if (!memcmp(portable->games[g].code, code, 4)) return true;
    return false;
}

const char* rc_portable_load(const char code[4], const unsigned char* (*overlay)(void*, int, unsigned*, unsigned*), void* user)
{
    if (!portable) return nullptr;
    portableLoaded = true;
    portableGame = nullptr;
    for (unsigned g = 0; g < portable->numGames; g++)
        if (!memcmp(portable->games[g].code, code, 4)) portableGame = &portable->games[g];
    if (!portableGame)
    {
        fprintf(stderr, "[recomp] game %.4s: not one these tables know; layouts that need the game's functions are off\n", code);
        return nullptr;
    }
    portableImages.assign(rc_num_sections, {});
    portableImageBase.assign(rc_num_sections, 0);
    unsigned loaded = 0, missing = 0;
    for (u32 s = 0; s < rc_num_sections; s++)
    {
        if (portable->overlayOf[s] < 0) continue;
        unsigned size = 0, ram = rc_sections[s].base;
        const unsigned char* data = overlay(user, portable->overlayOf[s], &size, &ram);
        if (!data) { missing++; continue; }
        portableImages[s].assign(data, data + size);
        portableImageBase[s] = ram;
        rc_sections[s].image = portableImages[s].data();
        // (Loaded elsewhere in another game: the Italian HeartGold's main program is shorter.
        // Its chunks' addresses are the shifted ones, so the image is placed where they are.)
        rc_sections[s].base = ram;
        // (An overlay can be a little longer in another game: HeartGold's title screen.)
        if (size > rc_sections[s].size) rc_sections[s].size = size;
        loaded++;
    }
    chunkStart.clear();
    ChunkAddresses();
    BuildChunkMeta();
    fprintf(stderr, "[recomp] %s (%.4s): code of %u overlays read from the ROM%s\n", portableGame->name, code, loaded,
        missing ? ", some missing" : "");
    return portableGame->name;
}

// The watch used without the recompiled code (rc_watch_attach).
namespace
{
const u32 kWatchBase = 0x01FF8000, kWatchEnd = 0x02400000; // ITCM and main RAM
NDS* watchNds = nullptr;
std::vector<u8> watchBitmap;                             // one bit per halfword
// Chunk indices by start address: per watched halfword, an index + 1 into watchList, where
// the chunks starting there follow each other, ended by ~0u (0: none).
std::vector<u32> watchFirst, watchList;
std::vector<u8> sectionShared;                           // other sections use its addresses

void WatchAddress(u32 addr)
{
    if (watchBitmap.empty() || addr < kWatchBase || addr >= kWatchEnd) return;
    const u32 bit = (addr - kWatchBase) >> 1;
    watchBitmap[bit >> 3] |= 1 << (bit & 7);
}

// Whether the chunk's own code is in memory: many overlays are loaded at the same addresses.
// Its first bytes are compared (up to 16; a chunk is a whole function, rarely shorter).
bool WatchChunkPresent(u32 id)
{
    const RcChunk& c = rc_chunks[id];
    const RcSection& sec = rc_sections[c.section];
    if (!sectionShared[c.section]) return true;
    if (!sec.image) return false;
    const u32 start = chunkStart[id];
    const u32 base = c.section < portableImageBase.size() && portableImageBase[c.section] ? portableImageBase[c.section] : sec.base;
    u32 n = c.end - c.start < 16 ? c.end - c.start : 16;
    const size_t imageSize = c.section < portableImages.size() && !portableImages[c.section].empty()
        ? portableImages[c.section].size() : sec.size;
    if (start < base || start - base > imageSize || n > imageSize - (start - base)) return false;
    return memcmp(sec.image + (start - base), GuestPtr(&watchNds->ARM9, start), n) == 0;
}

void WatchHit(void*, u32 addr, bool thumb)
{
    // A probe: on a function, which is not always the start of a chunk (the recompiler puts
    // small functions together), so it is looked up by its own address. Its overlay is told
    // by the bytes of the chunk it is in.
    if (!probeHead.empty() && addr >= kMainBase && addr < kMainEnd)
        for (u32 p = probeHead[(addr - kMainBase) >> 1]; p; p = probes[p - 1].next)
        {
            Probe& pr = probes[p - 1];
            if (pr.chunk == ~0u || (bool)rc_chunks[pr.chunk].thumb != thumb) continue;
            if (pr.hook)
            {
                if (WatchChunkPresent(pr.chunk)) pr.hook(pr.hookUser, &watchNds->ARM9);
                continue;
            }
            if (pr.lastFrame == rc_frame) continue;
            if (!WatchChunkPresent(pr.chunk)) continue;
            pr.lastFrame = rc_frame;
            rc_section_last_frame[pr.section] = rc_frame;
            chunkLastFrame[pr.chunk] = rc_frame;
        }
    const u32 first = watchFirst[(addr - kWatchBase) >> 1];
    if (!first) return;
    for (u32 i = first - 1; watchList[i] != ~0u; i++)
    {
        const u32 id = watchList[i];
        const RcChunk& c = rc_chunks[id];
        if ((bool)c.thumb != thumb) continue;
        // Most functions are entered many times a frame: once is enough to know.
        if (chunkLastFrame[id] == rc_frame) return;
        if (!WatchChunkPresent(id)) continue;
        rc_section_last_frame[c.section] = rc_frame;
        chunkLastFrame[id] = rc_frame;
        return;
    }
}
}

bool rc_watch_attach(NDS& nds)
{
    if (SsrWatch.Hook) return false;
    if (chunkLastFrame.empty()) rc_reset();
    watchNds = &nds;
    watchBitmap.assign(((kWatchEnd - kWatchBase) >> 1) / 8 + 1, 0);
    sectionShared.assign(rc_num_sections, 0);
    for (u32 a = 0; a < rc_num_sections; a++)
        for (u32 b = 0; b < rc_num_sections; b++)
            if (a != b && rc_sections[a].base < rc_sections[b].base + rc_sections[b].size &&
                rc_sections[b].base < rc_sections[a].base + rc_sections[a].size)
                sectionShared[a] = 1;
    // Every chunk can be recognised; the overlays' chunk starts are watched, so that it is known
    // which overlays run (the main program and the ITCM run all the time and are only watched
    // where there are probes).
    size_t watched = 0;
    ChunkAddresses();
    std::unordered_map<u32, std::vector<u32>> byStart;
    for (u32 id = 0; id < rc_num_chunks; id++)
        if (chunkStart[id] >= kWatchBase && chunkStart[id] < kWatchEnd)
            byStart[chunkStart[id]].push_back(id);
    watchFirst.assign((kWatchEnd - kWatchBase) >> 1, 0);
    watchList.clear();
    for (auto& [start, ids] : byStart)
    {
        watchFirst[(start - kWatchBase) >> 1] = (u32)watchList.size() + 1;
        watchList.insert(watchList.end(), ids.begin(), ids.end());
        watchList.push_back(~0u);
    }
    for (u32 id = 0; id < rc_num_chunks; id++)
    {
        const RcChunk& c = rc_chunks[id];
        const char* name = rc_sections[c.section].name;
        if (strcmp(name, "main") && strcmp(name, "ITCM") && strcmp(name, "bios9") && strcmp(name, "sgp_reserve"))
        {
            WatchAddress(chunkStart[id]);
            watched++;
        }
    }
    for (const Probe& p : probes) WatchAddress(p.addr);
    SsrWatch.Bitmap = watchBitmap.data();
    SsrWatch.Base = kWatchBase;
    SsrWatch.End = kWatchEnd;
    SsrWatch.Hook = &WatchHit;
    SsrWatch.User = nullptr;
    fprintf(stderr, "[recomp] without the recompiled code: watching %lu overlay functions and the probes\n", (unsigned long)watched);
    return true;
}

void rc_mem_reset();

void rc_reset()
{
    std::fill(viewLow.begin(), viewLow.end(), 0);
    std::fill(viewBios.begin(), viewBios.end(), 0);
    chunkLastFrame.assign(rc_num_chunks, 0);
    dsProtectSec = ~0u;
    dsProtectBase = dsProtectEnd = 0;
    sgpReserveSec = ~0u;
    for (u32 s = 0; s < rc_num_sections; s++)
    {
        if (strcmp(rc_sections[s].name, "ds_protect") == 0)
        {
            dsProtectSec = s;
            dsProtectBase = rc_sections[s].base;
            dsProtectEnd = dsProtectBase + rc_sections[s].size;
        }
        else if (strcmp(rc_sections[s].name, "sgp_reserve") == 0)
        {
            sgpReserveSec = s;
        }
    }
    rc_stats = RcStats();
    stamps = evictions = 0;
    memset(noChunk, 0, sizeof(noChunk));
    memset(rc_ram_page_active, 0, sizeof(rc_ram_page_active));
    for (u32& g : rc_ram_page_gen) { if (++g == 0) g = 1; }
    memset(rc_itcm_page_active, 0, sizeof(rc_itcm_page_active));
    for (u32& g : rc_itcm_page_gen) { if (++g == 0) g = 1; }
    rc_direct_fn.assign(rc_num_chunks, nullptr);
    rc_bios_irq_fn = nullptr;
    rc_ar_sec0_patches.clear();
    rc_ar_ovl_patches.clear();
    rc_ar_bypass_chunk.clear();
    rc_ar_has_bypass = false;
    rc_ar_sec0_dirty = false;
    ClearFastChains();
    rc_built_mem_epoch = ~0u;
    rc_seen_inval_epoch = rc_code_inval_epoch;
    rc_fast_cache_frame = ~0u;
    BuildChunkMeta();
    rc_mem_reset();
}

void rc_print_stats()
{
    u64 total = rc_stats.dispatches + rc_stats.interpreted;
    fprintf(stderr, "[recomp] chunk entries %llu, interpreter fallbacks %llu (%.2f%% of dispatches), "
        "guard failures %llu, chunks stamped %llu, evicted %llu\n",
        (unsigned long long)rc_stats.dispatches, (unsigned long long)rc_stats.interpreted,
        total ? 100.0 * rc_stats.interpreted / total : 0.0,
        (unsigned long long)rc_stats.guardFails, (unsigned long long)stamps, (unsigned long long)evictions);
}

void rc_bail_arm(ARMv5* cpu, u32 section)
{
    u32 addr = cpu->R[15] - 8;
    if (cpu->CheckCondition(cpu->CurInstr >> 28))
    {
        u32 icode = ((cpu->CurInstr >> 4) & 0xF) | ((cpu->CurInstr >> 16) & 0xFF0);
        ARMInterpreter::ARMInstrTable[icode](cpu);
    }
    else if ((cpu->CurInstr & 0xFE000000) == 0xFA000000)
        ARMInterpreter::A_BLX_IMM(cpu);
    else
        cpu->AddCycles_C();
    BailCommon(section, addr);
}

void rc_bail_thumb(ARMv5* cpu, u32 section)
{
    u32 addr = cpu->R[15] - 4;
    u32 icode = (cpu->CurInstr >> 6) & 0x3FF;
    ARMInterpreter::THUMBInstrTable[icode](cpu);
    BailCommon(section, addr);
}

namespace melonDS
{
bool RecompCopy16Loop(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompCopy32Loop(ARMv5* cpu, u32 pc, u32 chunkEnd, bool fixedDestination);
bool RecompPollRAM(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompSpinWait(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompFill16Loop(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompFill32Loop(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompFillFast32BLoop(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompCopyFast32BLoop(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompFill8WordLoop(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompCopy8WordLoop(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompCopy8HalfLoop(ARMv5* cpu, u32 pc, u32 chunkEnd);
bool RecompCopy8UnalignedLoop(ARMv5* cpu, u32 pc, u32 chunkEnd);

bool RecompLoop(ARMv5* cpu, u32 pc, u32 end, RcLoop kind)
{
    // A hook anywhere in this chunk may need to see an instruction that the
    // shortcut would skip. The ordinary generated path retains all guards.
    const u32* slot = ViewSlot(pc);
    bool handled = false;
    if (slot && *slot && (chunkHasProbe.empty() || chunkHasProbe[*slot - 1] < 2) && !SsrWatch.Hook)
    {
        switch (kind)
        {
        case RcLoop::Copy16: handled = RecompCopy16Loop(cpu, pc, end); break;
        case RcLoop::Copy32: handled = RecompCopy32Loop(cpu, pc, end, false); break;
        case RcLoop::Send32: handled = RecompCopy32Loop(cpu, pc, end, true); break;
        case RcLoop::PollRAM: handled = RecompPollRAM(cpu, pc, end); break;
        case RcLoop::SpinWait: handled = RecompSpinWait(cpu, pc, end); break;
        case RcLoop::Fill16: handled = RecompFill16Loop(cpu, pc, end); break;
        case RcLoop::Fill32: handled = RecompFill32Loop(cpu, pc, end); break;
        case RcLoop::FillFast32B: handled = RecompFillFast32BLoop(cpu, pc, end); break;
        case RcLoop::CopyFast32B: handled = RecompCopyFast32BLoop(cpu, pc, end); break;
        case RcLoop::Fill8Word: handled = RecompFill8WordLoop(cpu, pc, end); break;
        case RcLoop::Copy8Word: handled = RecompCopy8WordLoop(cpu, pc, end); break;
        case RcLoop::Copy8Half: handled = RecompCopy8HalfLoop(cpu, pc, end); break;
        case RcLoop::Copy8Unaligned: handled = RecompCopy8UnalignedLoop(cpu, pc, end); break;
        }
    }
    if (!handled)
    {
        const s64 rem = (s64)cpu->NDS.ARM9Target - (s64)cpu->NDS.ARM9Timestamp;
        const s32 nb = (rem <= 0) ? 0 : (rem > 0x3FFFFFFF ? 0x3FFFFFFF : (s32)rem);
        cpu->RcBudget = nb;
        cpu->RcLeft = nb;
    }
    return handled;
}

[[gnu::noinline]] void HandleProbe(ARMv5* cpu, u32 section, u32 addr, u32 curFrame)
{
    if (addr < kMainBase || addr >= kMainEnd) return;
    for (u32 p = probeHead[(addr - kMainBase) >> 1]; p; p = probes[p - 1].next)
        if (probes[p - 1].section == section)
        {
            probes[p - 1].lastFrame = curFrame;
            if (probes[p - 1].hook) probes[p - 1].hook(probes[p - 1].hookUser, cpu);
        }
}

// Signature-verified HLE for NitroSDK ds_protect self-modifying wrappers.
// Eliminates 105-154 ms transition stalls caused by interpreting ~1.5M self-decrypting
// instructions on every door/route/menu/battle overlay load while preserving exact ABI.
static bool TryHandleDSProtect(ARMv5* cpu, u32 addr, bool thumb, u32& retVal)
{
    if (__builtin_expect(thumb || dsProtectSec == ~0u || addr < dsProtectBase || addr >= dsProtectEnd, 1))
        return false;
    const u32 off = addr - dsProtectBase;
    u32 val = 0;
    bool checkCallback = false;
    switch (off)
    {
    case 0x410u: // DSProt_DetectFlashcart
    case 0x500u: // DSProt_DetectEmulator
    case 0x5F0u: // DSProt_DetectDummy
        val = 0u;
        break;
    case 0x488u: // DSProt_DetectNotFlashcart
    case 0x578u: // DSProt_DetectNotEmulator
    case 0x668u: // DSProt_DetectNotDummy
        val = 1u;
        checkCallback = true;
        break;
    default:
        return false;
    }
    const u8* ram = cpu->NDS.MainRAM;
    const u32 mask = cpu->NDS.MainRAMMask;
    if (!ram || addr < kMainBase || addr + 16u > kMainBase + mask + 1u)
        return false;
    const u32 ramOff = addr & mask;
    u32 w0, w1, w2, w3;
    memcpy(&w0, ram + ramOff + 0u, 4);
    memcpy(&w1, ram + ramOff + 4u, 4);
    memcpy(&w2, ram + ramOff + 8u, 4);
    memcpy(&w3, ram + ramOff + 12u, 4);
    if (w0 != 0xE92D00F0u || w1 != 0xE92D000Fu || w2 != 0xE8BD00F0u || w3 != 0xE59F1060u)
        return false;
    // Only shortcut when HW_WIFI_MAC_ADDR (0x027FFCF4) holds a valid non-zero, non-NO$GBA MAC.
    const u8* mac = ram + (0x027FFCF4u & mask);
    if ((mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0u)
        return false;
    if (mac[0] == 0x00 && mac[1] == 0x09 && mac[2] == 0xBF &&
        mac[3] == 0x00 && mac[4] == 0x00 && mac[5] == 0x31)
        return false;
    if (checkCallback && cpu->R[0] != 0u)
    {
        const u32 cb = cpu->R[0];
        const u32 cbAddr = cb & ~1u;
        if (cbAddr < kMainBase || cbAddr + 4u > kMainBase + mask + 1u)
            return false;
        if (cb & 1u)
        {
            u16 ins = 0;
            memcpy(&ins, ram + (cbAddr & mask), 2);
            if (ins != 0x4770u) // Thumb bx lr
                return false;
        }
        else
        {
            u32 ins = 0;
            memcpy(&ins, ram + (cbAddr & mask), 4);
            if (ins != 0xE12FFF1Eu) // ARM bx lr
                return false;
        }
    }
    retVal = val;
    return true;
}

// Called by the core's ARM9 loop in place of interpreting one instruction.
// Returns false if there is no recompiled code for the current PC.
bool RecompRun(ARMv5* cpu)
{
    if (__builtin_expect(chunkLastFrame.empty(), 0)) rc_reset();
    if (__builtin_expect(rc_ar_sec0_dirty || cpu->TraceHook || rc_single || cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target, 0))
    {
        rc_stats.interpreted++;
        return false;
    }

    u32* const viewLowPtr = viewLow.data();
    u32* const viewBiosPtr = viewBios.data();
    u32* const chunkLastFramePtr = chunkLastFrame.data();
    RcChunkMeta* const chunkMetaPtr = chunkMeta.data();
    const u8* const chunkHasProbePtr = chunkHasProbe.empty() ? nullptr : chunkHasProbe.data();
    const u32 curFrame = rc_frame;
    if (__builtin_expect(!cpu->RcFastRead || rc_built_mem_epoch != cpu->RcMemEpoch, 0))
        RebuildFastMem(cpu);
    rc_seen_inval_epoch = rc_code_inval_epoch;
    if (__builtin_expect(rc_fast_cache_frame != curFrame, 0))
    {
        ClearEphemeralFastCache();
        rc_fast_cache_frame = curFrame;
    }
    const bool allowChain = !cpu->TraceHook && !rc_single &&
        cpu->ITCMSize <= 0x02000000u && cpu->DTCMBase >= 0x02400000u;
    cpu->RcDirectFn = allowChain ? rc_direct_fn.data() : nullptr;
    cpu->RcFastCache = allowChain ? (void*)rc_fast_cache : nullptr;
    u32 localDispatches = 0;
#ifdef __vita__
    const u32 baseDispatches = static_cast<u32>(rc_stats.dispatches);
#endif

    bool ran = false;
    u32 stop;
    do
    {
        const bool thumb = (cpu->CPSR & 0x20) != 0;
        const u32 addr = cpu->R[15] - (thumb ? 2u : 4u);
#ifdef __vita__
        // Sample during long dispatch runs as well as between scheduler slices.
        if (((baseDispatches + localDispatches) & 63u) == 0)
            VitaDiag::pc.store(addr, std::memory_order_relaxed);
#endif
        const u32 lowOff = addr - kLowBase;
        u32* slot;
        if (__builtin_expect(lowOff < kLowSpan, 1))
            slot = &viewLowPtr[lowOff >> 1];
        else if ((addr - kBiosBase) < (kBiosEnd - kBiosBase))
            slot = &viewBiosPtr[(addr - kBiosBase) >> 1];
        else
        {
            rc_stats.dispatches += localDispatches;
            rc_stats.interpreted++;
            return ran;
        }
        u32 id = *slot;
        if (__builtin_expect(!id || (bool)rc_chunks[id - 1].thumb != thumb, 0))
        {
            u32 dspRet = 0;
            if (__builtin_expect(TryHandleDSProtect(cpu, addr, thumb, dspRet), 0))
            {
                if (dsProtectSec < rc_num_sections) rc_section_last_frame[dsProtectSec] = curFrame;
                cpu->R[0] = dspRet;
                cpu->JumpTo(cpu->R[14]);
                cpu->NDS.ARM9Timestamp += 32u;
                ran = true;
                stop = cpu->StopExecution;
                continue;
            }
            const u32 key = addr | (u32)thumb;
            NoChunk& known = NoChunkSlot(key);
            if (known.addr == key && known.epoch == rc_code_inval_epoch && known.until >= curFrame)
            {
                rc_stats.dispatches += localDispatches;
                rc_stats.interpreted++;
                return ran;
            }
            id = Miss(cpu, addr, thumb);
            if (!id)
            {
                known.addr = key;
                known.epoch = rc_code_inval_epoch;
                known.until = (addr >= dsProtectBase && addr < dsProtectEnd) ? curFrame : (curFrame + kNoChunkFrames);
                rc_stats.dispatches += localDispatches;
                rc_stats.interpreted++;
                return ran;
            }
        }
    retry_meta:;
        if (__builtin_expect(rc_ar_has_bypass && id && rc_ar_bypass_chunk[id - 1], 0))
        {
            rc_stats.dispatches += localDispatches;
            rc_stats.interpreted++;
            return ran;
        }
        RcChunkMeta& m = chunkMetaPtr[id - 1];
        if (m.kind == 0)
        {
            if (__builtin_expect(
                    cpu->ITCMSize > 0x02000000u ||
                    cpu->DTCMBase < 0x02400000u ||
                    (cpu->PU_Map[m.puPage0] & 0x55u) != 0x55u ||
                    (cpu->PU_Map[m.puPage1] & 0x55u) != 0x55u ||
                    cpu->CodeMem.Mem != cpu->NDS.MainRAM ||
                    cpu->CodeMem.Mask != cpu->NDS.MainRAMMask, 0))
            {
                rc_stats.dispatches += localDispatches;
                rc_stats.interpreted++;
                return ran;
            }
            if (__builtin_expect(cpu->RegionCodeCycles != 0xFF, 0))
                cpu->RegionCodeCycles = 0xFF;
            const u32 g0 = rc_ram_page_gen[m.page0];
            const u32 g1 = rc_ram_page_gen[m.page1];
            if (__builtin_expect(m.validGen0 != g0 || m.validGen1 != g1, 0))
            {
                if (!RevalidateChunk(cpu, id - 1, g0, g1))
                {
                    rc_stats.guardFails++;
                    Evict(id - 1);
                    id = Miss(cpu, addr, thumb);
                    if (!id)
                    {
                        u32 dspRet = 0;
                        if (__builtin_expect(TryHandleDSProtect(cpu, addr, thumb, dspRet), 0))
                        {
                            if (dsProtectSec < rc_num_sections) rc_section_last_frame[dsProtectSec] = curFrame;
                            cpu->R[0] = dspRet;
                            cpu->JumpTo(cpu->R[14]);
                            cpu->NDS.ARM9Timestamp += 32u;
                            ran = true;
                            stop = cpu->StopExecution;
                            continue;
                        }
                        rc_stats.dispatches += localDispatches;
                        rc_stats.interpreted++;
                        return ran;
                    }
                    goto retry_meta;
                }
            }
        }
        else if (m.kind == 1)
        {
            if (__builtin_expect(m.checkEnd > cpu->ITCMSize ||
                    (cpu->PU_Map[m.puPage0] & 0x05u) != 0x05u ||
                    (cpu->PU_Map[m.puPage1] & 0x05u) != 0x05u, 0))
            {
                rc_stats.dispatches += localDispatches;
                rc_stats.interpreted++;
                return ran;
            }
            const u32 g0 = rc_itcm_page_gen[m.page0];
            const u32 g1 = rc_itcm_page_gen[m.page1];
            if (__builtin_expect(m.validGen0 != g0 || m.validGen1 != g1, 0))
            {
                if (!RevalidateChunk(cpu, id - 1, g0, g1))
                {
                    rc_stats.guardFails++;
                    Evict(id - 1);
                    id = Miss(cpu, addr, thumb);
                    if (!id)
                    {
                        u32 dspRet = 0;
                        if (__builtin_expect(TryHandleDSProtect(cpu, addr, thumb, dspRet), 0))
                        {
                            if (dsProtectSec < rc_num_sections) rc_section_last_frame[dsProtectSec] = curFrame;
                            cpu->R[0] = dspRet;
                            cpu->JumpTo(cpu->R[14]);
                            cpu->NDS.ARM9Timestamp += 32u;
                            ran = true;
                            stop = cpu->StopExecution;
                            continue;
                        }
                        rc_stats.dispatches += localDispatches;
                        rc_stats.interpreted++;
                        return ran;
                    }
                    goto retry_meta;
                }
            }
        }
        const RcChunk& chunk = rc_chunks[id - 1];
        localDispatches++;
        const bool firstInSec = (rc_section_last_frame[chunk.section] != curFrame);
        if (firstInSec) rc_section_last_frame[chunk.section] = curFrame;
        if (chunkLastFramePtr[id - 1] != curFrame) chunkLastFramePtr[id - 1] = curFrame;
        rc_seen_inval_epoch = rc_code_inval_epoch;
        if (__builtin_expect(!cpu->RcFastRead || rc_built_mem_epoch != cpu->RcMemEpoch, 0))
            RebuildFastMem(cpu);
        const bool chainOk = !cpu->TraceHook && !rc_single &&
            cpu->ITCMSize <= 0x02000000u && cpu->DTCMBase >= 0x02400000u;
        cpu->RcDirectFn = chainOk ? rc_direct_fn.data() : nullptr;
        cpu->RcFastCache = chainOk ? (void*)rc_fast_cache : nullptr;
        const u8 probeKind = chunkHasProbePtr ? chunkHasProbePtr[id - 1] : 0;
        if (__builtin_expect(probeKind != 0, 0))
            HandleProbe(cpu, chunk.section, addr, curFrame);
        if (chainOk && m.kind <= 1u && probeKind < 2u)
        {
            if (probeKind == 0)
                rc_direct_fn[id - 1] = (void*)chunk.fn;
            const u32 targetThumb = addr | (u32)thumb;
            u32 c, jcyc;
            if (m.kind == 1u)
            {
                c = (!thumb || (addr & 2u)) ? 1u : 0u;
                jcyc = c ? 2u : 1u;
            }
            else if (!thumb)
            {
                c = ((addr + 4u) & 0x1Fu) ? 1u : 3u;
                jcyc = 3u + c;
            }
            else if (addr & 2u)
            {
                c = ((addr + 2u) & 0x1Fu) ? 1u : 3u;
                jcyc = 3u + c;
            }
            else
            {
                c = 0u;
                jcyc = 3u;
            }
            const u32 slotIdx = FastCacheHash(targetThumb);
            RcFastCacheEntry& ce = rc_fast_cache[slotIdx];
            ce.key = 0x80000000u | (c << 29) | (jcyc << 26) | targetThumb;
            ce.fn = chunk.fn;
            // Keep main (sec 0), ITCM (sec 1), and permanent sgp_reserve cached across frames; mark
            // probe-only entries and all overlay section slots ephemeral so rc_section_last_frame stays
            // 100% accurate even when an overlay (e.g. OVY_8 battle bag/switch) is entered via a non-first chunk.
            if (probeKind == 1u || (chunk.section > 1u && chunk.section != sgpReserveSec))
                RecordEphemeralSlot(slotIdx);
        }
        else if (chainOk && m.kind == 2u && chunk.start == 0xFFFF06DCu && rc_bios_irq_fn == nullptr)
        {
            rc_bios_irq_fn = chunk.fn;
        }
        rc_asm_allow_cache = (chainOk && m.kind <= 2u && probeKind < 2u)
            ? ((probeKind == 1u || (m.kind != 2u && chunk.section > 1u)) ? 2u : 1u) : 0u;
        const s64 rem = (s64)cpu->NDS.ARM9Target - (s64)cpu->NDS.ARM9Timestamp;
        const s32 budget = (rem > 0x3FFFFFFF) ? 0x3FFFFFFF : (s32)rem;
        cpu->RcBudget = budget;
        cpu->RcLeft = budget;
        cpu->RcExit = 0;
        cpu->Cycles = 0;
        rc_diag_ring[rc_diag_pos++ & 31u] = addr | (u32)thumb;
        chunk.fn(cpu, addr);
        const s32 spent = cpu->RcBudget - cpu->RcLeft;
        if (spent > 0) cpu->NDS.ARM9Timestamp += (u32)spent;
        cpu->RcBudget = 0;
        cpu->RcLeft = 0;
        cpu->Cycles = 0;
        ran = true;
        stop = cpu->StopExecution;
        if (__builtin_expect(cpu->RcExit != 0, 0))
        {
            const u32 reason = cpu->RcExit;
            cpu->RcExit = 0;
            if (reason == 2 && !(stop & ~0xFF00u) && (!stop || (cpu->CPSR & 0x80u)) && cpu->NDS.ARM9Timestamp < cpu->NDS.ARM9Target)
            {
                rc_stats.dispatches += localDispatches;
                rc_stats.interpreted++;
                return false;
            }
        }
    } while (__builtin_expect(!cpu->TraceHook && !(stop & ~0xFF00u) && (!stop || (cpu->CPSR & 0x80u)) && cpu->NDS.ARM9Timestamp < cpu->NDS.ARM9Target && cpu->RecompEnable, 1));
    rc_stats.dispatches += localDispatches;
    return ran;
}
}

bool rc_ran_recently(const char* section, unsigned addr, unsigned frames)
{
    if (chunkLastFrame.empty()) return false;
    for (u32 s = 0; s < rc_num_sections; s++)
    {
        const RcSection& sec = rc_sections[s];
        if (strcmp(sec.name, section) != 0) continue;
        ChunkAddresses();
        addr = Remap(s, addr);
        for (u32 c = sec.firstChunk; c < sec.firstChunk + sec.numChunks; c++)
            if (addr >= chunkStart[c] && addr < chunkEnd[c])
            {
                if (chunkHasProbe.empty()) chunkHasProbe.assign(rc_num_chunks, 0);
                if (chunkHasProbe[c] < 1) chunkHasProbe[c] = 1;
                return chunkLastFrame[c] && chunkLastFrame[c] + frames >= rc_frame;
            }
    }
    return false;
}

int rc_add_probe(const char* section, unsigned addr)
{
    u32 sec = ~0u;
    for (u32 s = 0; s < rc_num_sections; s++)
        if (!strcmp(rc_sections[s].name, section)) sec = s;
    if (sec == ~0u) return -1;
    ChunkAddresses();
    addr = Remap(sec, addr);
    if (addr < kMainBase || addr >= kMainEnd) return -1;
    if (probeHead.empty()) probeHead.assign((kMainEnd - kMainBase) >> 1, 0);
    u32& head = probeHead[(addr - kMainBase) >> 1];
    probes.push_back({ addr, sec, 0, head, ~0u });
    if (chunkHasProbe.empty()) chunkHasProbe.assign(rc_num_chunks, 0);
    for (u32 c = rc_sections[sec].firstChunk; c < rc_sections[sec].firstChunk + rc_sections[sec].numChunks; c++)
        if (addr >= chunkStart[c] && addr < chunkEnd[c])
        {
            if (chunkHasProbe[c] < 1) chunkHasProbe[c] = 1;
            if (c < rc_direct_fn.size()) rc_direct_fn[c] = nullptr;
            probes.back().chunk = c;
        }
    ClearFastChains();
    head = (u32)probes.size();
    WatchAddress(addr);
    return (int)probes.size() - 1;
}

int rc_add_hook(const char* section, unsigned addr, RcHook hook, void* user)
{
    const int p = rc_add_probe(section, addr);
    if (p >= 0)
    {
        probes[p].hook = hook;
        probes[p].hookUser = user;
        if (probes[p].chunk != ~0u)
            chunkHasProbe[probes[p].chunk] = 2;
    }
    return p;
}

unsigned rc_probe_last_frame(int probe)
{
    return probe >= 0 && probe < (int)probes.size() ? probes[probe].lastFrame : 0;
}

unsigned rc_current_frame()
{
    return rc_frame;
}

extern "C" void rc_asm_c_exit_at(ARMv5* cpu, u32 next_addr, u32 thumb);

extern "C" void rc_handle_ram_code_write(ARMv5* arm9, u32 addr)
{
    const u32 page = (addr >> 12) & 0x7FFu;
    if (__builtin_expect(!rc_ar_ovl_patches.empty(), 0))
    {
        if (!arm9 || (addr & arm9->DTCMMask) != arm9->DTCMBase)
            EraseArOvlPatchesForPage(page);
    }
    if (!rc_ram_page_active[page]) return;
    if (arm9 && (addr & arm9->DTCMMask) == arm9->DTCMBase) return;
    const u32 a = kMainBase + ((addr & 0x003FFFFFu) & ~3u);
    const u32 lowOff = a - kLowBase;
    if (__builtin_expect(lowOff + 2u < kLowSpan, 1))
    {
        const u32 id0 = viewLow[lowOff >> 1];
        const u32 id1 = viewLow[(lowOff >> 1) + 1u];
        if ((id0 | id1) == 0u)
            return;
    }
    rc_ram_page_gen[page]++;
    rc_ram_page_active[page] = 0;
    if (arm9) RestoreFastWriteRamPage(arm9, page);
    InvalidatePageChains(a);
    if (arm9)
    {
        arm9->RcExit = 1;
        arm9->RcLeft = 0;
        arm9->RcDirectFn = nullptr;
        arm9->RcFastCache = nullptr;
    }
}

extern "C" void rc_invalidate_ram_page_for_burst(ARMv5* arm9, u32 page)
{
    page &= 0x7FFu;
    const u32 a = kMainBase + (page << 12);
    if (arm9 && (a & arm9->DTCMMask) == arm9->DTCMBase) return;
    if (__builtin_expect(!rc_ar_ovl_patches.empty(), 0))
        EraseArOvlPatchesForPage(page);
    if (!rc_ram_page_active[page]) return;
    rc_ram_page_gen[page]++;
    rc_ram_page_active[page] = 0;
    if (arm9) RestoreFastWriteRamPage(arm9, page);
    InvalidatePageChains(a);
    if (arm9)
    {
        arm9->RcDirectFn = nullptr;
        arm9->RcFastCache = nullptr;
    }
}

extern "C" void rc_handle_itcm_code_write(ARMv5* arm9, u32 addr)
{
    const u32 page = (addr >> 12) & 7u;
    if (!rc_itcm_page_active[page]) return;
    const u32 a = kItcmBase + ((addr & 0x7FFFu) & ~3u);
    const u32 lowOff = a - kLowBase;
    if (__builtin_expect(lowOff + 2u < kLowSpan, 1))
    {
        const u32 id0 = viewLow[lowOff >> 1];
        const u32 id1 = viewLow[(lowOff >> 1) + 1u];
        if ((id0 | id1) == 0u)
            return;
    }
    rc_itcm_page_gen[page]++;
    rc_itcm_page_active[page] = 0;
    InvalidatePageChains(a);
    if (arm9)
    {
        arm9->RcExit = 1;
        arm9->RcLeft = 0;
        arm9->RcDirectFn = nullptr;
        arm9->RcFastCache = nullptr;
    }
}

static bool IsDirectS0CallerSection(u32 s)
{
    if (s == 0 || s == 1 || s == 2 || s == 3 || s == 4 || s == 12 || s == 14 || s == 27 || s == 29 || s == 60 || s == 97)
        return true;
    const char* n = rc_sections[s].name;
    return n && (strcmp(n, "field") == 0 || strcmp(n, "OVY_1") == 0 || strcmp(n, "OVY_2") == 0 ||
                 strcmp(n, "OVY_12") == 0 || strcmp(n, "OVY_27") == 0 || strcmp(n, "pokegear") == 0 ||
                 strcmp(n, "sgp_reserve") == 0);
}

static void RebuildArSection0Bypass(ARMv5* arm9)
{
    if (rc_ar_sec0_patches.empty())
    {
        if (rc_ar_has_bypass || rc_ar_sec0_dirty)
        {
            rc_ar_has_bypass = false;
            rc_ar_sec0_dirty = false;
            if (!rc_ar_bypass_chunk.empty())
                std::fill(rc_ar_bypass_chunk.begin(), rc_ar_bypass_chunk.end(), 0);
            ClearFastChains();
            if (++rc_code_inval_epoch == 0) memset(noChunk, 0, sizeof(noChunk));
            if (arm9) { arm9->RcDirectFn = nullptr; arm9->RcFastCache = nullptr; }
        }
        return;
    }

    if (rc_ar_bypass_chunk.size() != rc_num_chunks)
        rc_ar_bypass_chunk.assign(rc_num_chunks, 0);
    else
        std::fill(rc_ar_bypass_chunk.begin(), rc_ar_bypass_chunk.end(), 0);

    // Seed with every section 0 chunk containing a patched byte.
    std::vector<u32> frontier;
    u32 totalBypassed = 0;
    const u32 s0First = rc_sections[0].firstChunk;
    const u32 s0End = s0First + rc_sections[0].numChunks;
    for (const RcArPatch& p : rc_ar_sec0_patches)
    {
        for (u32 cid = s0First; cid < s0End; ++cid)
        {
            const RcChunk& c = rc_chunks[cid];
            if (p.addr >= c.start && p.addr < c.end && !rc_ar_bypass_chunk[cid])
            {
                rc_ar_bypass_chunk[cid] = 1;
                frontier.push_back(cid);
                totalBypassed++;
            }
        }
    }

    // Backwards BFS over direct-branch caller sections so unguarded `b rc_dir_s0_*` branches
    // (and same-section `b rc_dir_s{s}_*` branches) can never bypass the patched section 0
    // chunk while keeping 99.8%+ of Track A ASM at 60 FPS.
    // Crucially, only match targets in section 0 or the caller's OWN section `s`, because
    // mutually exclusive overlays share virtual addresses (e.g. 0x021E5900) and cannot
    // directly branch into a different overlay section.
    bool overflow = false;
    for (int hop = 0; hop < 8 && !frontier.empty() && !overflow; ++hop)
    {
        std::vector<u32> nextFrontier;
        for (u32 s = 0; s < rc_num_sections && !overflow; ++s)
        {
            if (!IsDirectS0CallerSection(s) || !rc_sections[s].image) continue;
            const u8* const img = rc_sections[s].image;
            const u32 secBase = rc_sections[s].base;
            const u32 secSize = rc_sections[s].size;
            const u32 cFirst = rc_sections[s].firstChunk;
            const u32 cEnd = cFirst + rc_sections[s].numChunks;

            for (u32 cid = cFirst; cid < cEnd; ++cid)
            {
                if (rc_ar_bypass_chunk[cid]) continue;
                const RcChunk& c = rc_chunks[cid];
                if (c.start < secBase || c.end > secBase + secSize) continue;
                bool hits = false;
                auto hitsFrontier = [&](u32 tgt) -> bool {
                    if (tgt >= c.start && tgt < c.end) return false;
                    for (u32 fid : frontier)
                    {
                        const RcChunk& fc = rc_chunks[fid];
                        if ((fc.section == 0u || fc.section == s) && tgt >= fc.start && tgt < fc.end)
                            return true;
                    }
                    return false;
                };
                if (c.thumb)
                {
                    for (u32 a = c.start; a + 2u <= c.end && !hits; a += 2u)
                    {
                        const u32 off = a - secBase;
                        const u16 h0 = (u16)(img[off] | ((u16)img[off + 1u] << 8));
                        u32 tgt = 0;
                        bool hasTgt = false;
                        if ((h0 & 0xF800u) == 0xF000u && a + 4u <= c.end)
                        {
                            const u16 h1 = (u16)(img[off + 2u] | ((u16)img[off + 3u] << 8));
                            if ((h1 & 0xE800u) == 0xE800u)
                            {
                                const s32 hi = (s32)((h0 & 0x7FFu) << 21) >> 9;
                                tgt = a + 4u + (u32)hi + ((u32)(h1 & 0x7FFu) << 1);
                                if (!(h1 & 0x1000u)) tgt &= ~3u;
                                hasTgt = true;
                                a += 2u;
                            }
                        }
                        else if ((h0 & 0xF800u) == 0xE000u)
                        {
                            const s32 disp = (s32)((h0 & 0x7FFu) << 21) >> 20;
                            tgt = a + 4u + (u32)disp;
                            hasTgt = true;
                        }
                        else if ((h0 & 0xF000u) == 0xD000u && (h0 & 0x0F00u) < 0x0E00u)
                        {
                            const s32 disp = (s32)((s8)(h0 & 0xFFu)) << 1;
                            tgt = a + 4u + (u32)disp;
                            hasTgt = true;
                        }
                        if (hasTgt && hitsFrontier(tgt))
                            hits = true;
                    }
                }
                else
                {
                    for (u32 a = c.start; a + 4u <= c.end && !hits; a += 4u)
                    {
                        const u32 off = a - secBase;
                        u32 w = 0;
                        memcpy(&w, img + off, 4u);
                        if (((w >> 25) & 7u) == 5u)
                        {
                            const s32 disp = ((s32)(w << 8) >> 6);
                            const u32 hbit = ((w >> 28) == 0xFu) ? (((w >> 24) & 1u) << 1) : 0u;
                            const u32 tgt = a + 8u + (u32)disp + hbit;
                            if (hitsFrontier(tgt))
                                hits = true;
                        }
                    }
                }
                if (hits)
                {
                    rc_ar_bypass_chunk[cid] = 1;
                    nextFrontier.push_back(cid);
                    if (++totalBypassed > 256u) { overflow = true; break; }
                }
            }
        }
        frontier.swap(nextFrontier);
    }
    if (!frontier.empty())
        overflow = true;

    rc_ar_sec0_dirty = overflow;
    rc_ar_has_bypass = !overflow && totalBypassed > 0;
    ClearFastChains();
    if (++rc_code_inval_epoch == 0) memset(noChunk, 0, sizeof(noChunk));
    if (arm9) { arm9->RcDirectFn = nullptr; arm9->RcFastCache = nullptr; }
    fprintf(stderr, "[cheats] AR section-0 bypass: %u chunk(s) (%s)\n",
            totalBypassed, overflow ? "full-interp fallback" : "surgical 60fps");
    fflush(stderr);
}

static bool AddrInSection0Chunk(u32 ba)
{
    if (rc_num_sections == 0) return false;
    const u32 cp = CodePage(ba);
    for (const PageChunkRange& r : pageChunks[cp])
    {
        if (r.section != 0u) continue;
        for (u32 cid = r.first; cid < r.end; ++cid)
        {
            const RcChunk& c = rc_chunks[cid];
            if (ba >= c.start && ba < c.end)
                return true;
        }
    }
    return false;
}

extern "C" void rc_notify_ar_write(ARMv5* arm9, u32 addr, u32 width, u32 oldVal)
{
    if (!arm9) return;
    const u32 mask = arm9->NDS.MainRAMMask;
    const u32 a = kMainBase + (addr & mask);
    if (rc_num_sections > 0 && rc_sections[0].image &&
        a >= rc_sections[0].base && a < rc_sections[0].base + rc_sections[0].size)
    {
        const u32 secBase = rc_sections[0].base;
        const u32 secSize = rc_sections[0].size;
        const u8* const img = rc_sections[0].image;
        const u8* const ram = arm9->NDS.MainRAM;
        bool changed = false;
        for (u32 i = 0; i < width; ++i)
        {
            const u32 ba = a + i;
            const u32 off = ba - secBase;
            if (off >= secSize) break;
            // Only record/bypass writes that fall inside a compiled section-0 code chunk,
            // never mutable .data variables inside section 0.
            if (!AddrInSection0Chunk(ba)) continue;
            const u8 cur = ram[ba & mask];
            const u8 orig = img[off];
            size_t found = rc_ar_sec0_patches.size();
            for (size_t j = 0; j < rc_ar_sec0_patches.size(); ++j)
                if (rc_ar_sec0_patches[j].addr == ba) { found = j; break; }
            if (cur != orig)
            {
                if (found == rc_ar_sec0_patches.size())
                {
                    rc_ar_sec0_patches.push_back({ba, orig});
                    changed = true;
                }
            }
            else if (found < rc_ar_sec0_patches.size())
            {
                rc_ar_sec0_patches[found] = rc_ar_sec0_patches.back();
                rc_ar_sec0_patches.pop_back();
                changed = true;
            }
        }
        if (changed)
            RebuildArSection0Bypass(arm9);
        return;
    }

    // Overlay / non-section-0 code page write: only record original bytes when that overlay
    // page is actually active (or already AR-patched) and the pre-write byte matches the
    // overlay section's ROM image, preventing AR data cheats or unloaded overlays from
    // recording heap/data bytes.
    if (a >= kLowBase && a < kMainEnd)
    {
        const u32 cp = CodePage(a);
        if (!pageChunks[cp].empty())
        {
            const u32 page = (a >> 12) & 0x7FFu;
            const bool pageWasActive = (rc_ram_page_active[page] != 0);
            const bool pageHasOvlPatch = HasArOvlPatchOnPage(page);
            bool touchedOvlCode = false;
            if (pageWasActive || pageHasOvlPatch)
            {
                const u8* const ram = arm9->NDS.MainRAM;
                for (u32 i = 0; i < width; ++i)
                {
                    const u32 ba = a + i;
                    const u8 oldByte = (u8)((oldVal >> (i * 8u)) & 0xFFu);
                    const u8 curByte = ram[ba & mask];
                    bool matchedOvlCode = false;
                    for (const PageChunkRange& r : pageChunks[cp])
                    {
                        if (r.section == 0u || r.section >= rc_num_sections) continue;
                        const RcSection& sec = rc_sections[r.section];
                        if (!sec.image || ba < sec.base || ba >= sec.base + sec.size) continue;
                        for (u32 cid = r.first; cid < r.end; ++cid)
                        {
                            const RcChunk& c = rc_chunks[cid];
                            if (ba >= c.start && ba < c.end)
                            {
                                if (sec.image[ba - sec.base] == oldByte)
                                    matchedOvlCode = true;
                                break;
                            }
                        }
                        if (matchedOvlCode) break;
                    }
                    size_t existing = rc_ar_ovl_patches.size();
                    for (size_t j = 0; j < rc_ar_ovl_patches.size(); ++j)
                        if (rc_ar_ovl_patches[j].addr == ba) { existing = j; break; }
                    if (existing < rc_ar_ovl_patches.size())
                    {
                        rc_ar_ovl_patches[existing].patched = curByte;
                        touchedOvlCode = true;
                    }
                    else if (matchedOvlCode && curByte != oldByte)
                    {
                        rc_ar_ovl_patches.push_back({ba, 0u, oldByte, curByte});
                        touchedOvlCode = true;
                    }
                }
            }
            if (pageWasActive || touchedOvlCode)
            {
                const u32 newGen = ++rc_ram_page_gen[page];
                if (touchedOvlCode)
                {
                    for (RcArOvlPatch& p : rc_ar_ovl_patches)
                        if (((p.addr >> 12) & 0x7FFu) == page) p.pageGen = newGen;
                }
                rc_ram_page_active[page] = 0;
                RestoreFastWriteRamPage(arm9, page);
                InvalidatePageChains(a);
                arm9->RcDirectFn = nullptr;
                arm9->RcFastCache = nullptr;
            }
        }
    }
}

extern "C" void rc_ar_restore_code(ARMv5* arm9)
{
    if (rc_ar_sec0_patches.empty() && rc_ar_ovl_patches.empty() && !rc_ar_has_bypass && !rc_ar_sec0_dirty) return;
    if (arm9)
    {
        u8* const ram = arm9->NDS.MainRAM;
        const u32 mask = arm9->NDS.MainRAMMask;
        for (const RcArPatch& p : rc_ar_sec0_patches)
            ram[p.addr & mask] = p.orig;
        std::vector<u32> restoredPages;
        for (const RcArOvlPatch& p : rc_ar_ovl_patches)
        {
            const u32 page = (p.addr >> 12) & 0x7FFu;
            if (rc_ram_page_gen[page] != p.pageGen) continue;
            if (ram[p.addr & mask] != p.patched) continue;
            ram[p.addr & mask] = p.orig;
            bool seen = false;
            for (u32 rp : restoredPages) if (rp == page) { seen = true; break; }
            if (!seen) restoredPages.push_back(page);
        }
        for (u32 page : restoredPages)
        {
            rc_ram_page_gen[page]++;
            rc_ram_page_active[page] = 0;
            RestoreFastWriteRamPage(arm9, page);
            InvalidatePageChains(kMainBase + (page << 12));
        }
    }
    rc_ar_sec0_patches.clear();
    rc_ar_ovl_patches.clear();
    RebuildArSection0Bypass(arm9);
}

extern "C" void* rc_asm_resolve_pc(ARMv5* cpu, u32 target_thumb)
{
    const u32 stop = cpu->StopExecution;
    if (__builtin_expect(
            !rc_asm_flat_ok || cpu->RcLeft <= 0 || cpu->RcExit != 0 ||
            cpu->TraceHook || rc_single || !cpu->RecompEnable ||
            rc_seen_inval_epoch != rc_code_inval_epoch ||
            rc_built_mem_epoch != cpu->RcMemEpoch ||
            (stop & ~0xFF00u) != 0 ||
            (stop != 0 && !(cpu->CPSR & 0x80u)), 0))
    {
        return nullptr;
    }

    const bool thumb = (target_thumb & 1u) != 0;
    const u32 addr = thumb ? (target_thumb & ~1u) : (target_thumb & ~3u);
    const u32 key = addr | (thumb ? 1u : 0u);
    const u32 slot = ((key >> 1) ^ (key >> 13)) & kRcAsmFastCacheSetMask;
    RcAsmFastSet& set = rc_asm_fast_cache[slot];
    if (set.key0 == key)
    {
        if (thumb) cpu->CPSR |= 0x20u;
        else       cpu->CPSR &= ~0x20u;
        return set.pc0;
    }
    if (set.key1 == key)
    {
        if (thumb) cpu->CPSR |= 0x20u;
        else       cpu->CPSR &= ~0x20u;
        return set.pc1;
    }
    if (set.key2 == key)
    {
        if (thumb) cpu->CPSR |= 0x20u;
        else       cpu->CPSR &= ~0x20u;
        return set.pc2;
    }
    if (set.key3 == key)
    {
        if (thumb) cpu->CPSR |= 0x20u;
        else       cpu->CPSR &= ~0x20u;
        return set.pc3;
    }

    u32 id = 0;
    const u32 lowOff = addr - kLowBase;
    if (__builtin_expect(lowOff < kLowSpan, 1))
    {
        id = viewLow[lowOff >> 1];
    }
    else
    {
        const u32 biosOff = addr - kBiosBase;
        if (biosOff < (kBiosEnd - kBiosBase))
            id = viewBios[biosOff >> 1];
    }
    if (__builtin_expect(!id, 0))
        return nullptr;
    if (__builtin_expect(rc_ar_has_bypass && rc_ar_bypass_chunk[id - 1], 0))
        return nullptr;
    const RcChunk& chunk = rc_chunks[id - 1];
    if (__builtin_expect((bool)chunk.thumb != thumb, 0))
        return nullptr;

    const RcChunkMeta& m = chunkMeta[id - 1];
    if (m.kind == 0)
    {
        if (__builtin_expect(
                m.validGen0 != rc_ram_page_gen[m.page0] ||
                m.validGen1 != rc_ram_page_gen[m.page1] ||
                (cpu->PU_Map[m.puPage0] & 0x55u) != 0x55u ||
                (cpu->PU_Map[m.puPage1] & 0x55u) != 0x55u, 0))
            return nullptr;
    }
    else if (m.kind == 1)
    {
        if (__builtin_expect(
                m.validGen0 != rc_itcm_page_gen[m.page0] ||
                m.validGen1 != rc_itcm_page_gen[m.page1] ||
                m.checkEnd > cpu->ITCMSize ||
                (cpu->PU_Map[m.puPage0] & 0x05u) != 0x05u ||
                (cpu->PU_Map[m.puPage1] & 0x05u) != 0x05u, 0))
            return nullptr;
    }
    else if (m.kind == 2)
    {
        if (__builtin_expect((cpu->PU_Map[m.puPage0] & 0x04u) != 0x04u, 0))
            return nullptr;
    }
    else
    {
        return nullptr;
    }

    const u8 probeKind = chunkHasProbe.empty() ? 0 : chunkHasProbe[id - 1];
    if (__builtin_expect(probeKind >= 2u, 0))
        return nullptr;

    const u8* const fnBytes = reinterpret_cast<const u8*>(chunk.fn);
    const u32* const hdr = reinterpret_cast<const u32*>(fnBytes + 8u);
    const u32 start = hdr[0];
    const u32 count = hdr[1];
    const u32 hdrThumb = hdr[2];
    if (__builtin_expect((hdrThumb != 0) != thumb || addr < start, 0))
        return nullptr;
    const u32 idx = thumb ? ((addr - start) >> 1) : ((addr - start) >> 2);
    if (__builtin_expect(idx >= count, 0))
        return nullptr;
    const u16* const offs = reinterpret_cast<const u16*>(hdr + 3u);
    const u32 woff = offs[idx];
    if (__builtin_expect(woff == 0u, 0))
        return nullptr;
    void* const host_pc = const_cast<u8*>(reinterpret_cast<const u8*>(hdr) + (woff << 2));

    const u32 curFrame = rc_frame;
    if (__builtin_expect(probeKind == 1u, 0))
        melonDS::HandleProbe(cpu, chunk.section, addr, curFrame);
    const bool firstInSec = (rc_section_last_frame[chunk.section] != curFrame);
    if (firstInSec)
        rc_section_last_frame[chunk.section] = curFrame;
    if (chunkLastFrame[id - 1] != curFrame)
        chunkLastFrame[id - 1] = curFrame;

    if (set.key0 != key && set.key0 != 0)
    {
        set.key3 = set.key2;
        set.pc3  = set.pc2;
        set.key2 = set.key1;
        set.pc2  = set.pc1;
        set.key1 = set.key0;
        set.pc1  = set.pc0;
    }
    set.key0 = key;
    set.pc0 = host_pc;
    if (probeKind == 0 && m.kind <= 1u)
        rc_direct_fn[id - 1] = (void*)chunk.fn;
    if (probeKind == 1u || (m.kind != 2u && chunk.section > 1u && chunk.section != sgpReserveSec))
        rc_asm_c_record_ephemeral(slot);
    // Keep any existing ephemeral mark for the set if the demoted Way 1 entry was ephemeral!

    if (thumb) cpu->CPSR |= 0x20u;
    else       cpu->CPSR &= ~0x20u;
    return host_pc;
}

#ifdef __vita__
extern "C" void* rc_asm_c_lookup(ARMv5* cpu, u32 target_thumb)
{
    rc_asm_ind_miss_count++;
    if (void* host_pc = rc_asm_resolve_pc(cpu, target_thumb))
        return host_pc;
    u32 dspRet = 0;
    if (__builtin_expect(melonDS::TryHandleDSProtect(cpu, target_thumb & ~1u, (target_thumb & 1u) != 0, dspRet), 0))
    {
        if (dsProtectSec < rc_num_sections) rc_section_last_frame[dsProtectSec] = rc_frame;
        cpu->R[0] = dspRet;
        cpu->RcLeft -= 32;
        const u32 retTarget = cpu->R[14];
        if (void* host_pc = rc_asm_resolve_pc(cpu, retTarget))
            return host_pc;
        rc_asm_c_exit_at(cpu, retTarget & ~1u, retTarget & 1u);
        return nullptr;
    }
    rc_asm_c_exit_at(cpu, target_thumb & ~1u, target_thumb & 1u);
    return nullptr;
}
#endif

extern "C" u32 rc_asm_c_send32_gxfifo(ARMv5* cpu, const u32* ptr, u32 words)
{
    auto& gpu3d = cpu->NDS.GPU.GPU3D;
    if (!gpu3d.GeometryEnabled ||
        (!gpu3d.IsAsyncGeomActive() && gpu3d.CmdFIFO.Level() + words * 4u >= 252u))
        return 0u;
    gpu3d.WriteToGXFIFO_Burst(ptr, words);
    return 1u;
}

extern "C" u32 rc_asm_c_g3d_send(ARMv5* cpu, u32 cmd, const u32* args, u32 num)
{
    auto& gpu3d = cpu->NDS.GPU.GPU3D;
    if (!gpu3d.GeometryEnabled ||
        (!gpu3d.IsAsyncGeomActive() && gpu3d.CmdFIFO.Level() + (num + 1u) * 4u >= 252u))
        return 0u;
    gpu3d.WriteToGXFIFO(cmd);
    if (num > 0u)
        gpu3d.WriteToGXFIFO_Burst(args, num);
    return 1u;
}

extern "C" u32 rc_asm_c_copy16_oam(ARMv5* cpu, const u8* src, u32 dstAddr, u32 size)
{
    if (__builtin_expect(!(cpu->PU_Map[dstAddr >> 12] & 2u), 0)) return 0u;
    if (__builtin_expect(dstAddr < cpu->ITCMSize || (dstAddr & cpu->DTCMMask) == cpu->DTCMBase, 0)) return 0u;
    if (__builtin_expect((dstAddr & 0x7FFu) + size > 0x800u, 0)) return 0u;
    cpu->NDS.GPU.WriteOAMBlock(dstAddr, src, size, cpu->NDS.PowerControl9);
    return 1u;
}

static inline bool RcGpuDstPermOk(ARMv5* cpu, u32 dstAddr, u32 size) noexcept
{
    if (__builtin_expect(size == 0u, 0)) return true;
    const u32 end = dstAddr + size - 1u;
    if (__builtin_expect(end < dstAddr, 0)) return false;
    if (__builtin_expect((dstAddr >> 24) != (end >> 24), 0)) return false;
    if (__builtin_expect(dstAddr < cpu->ITCMSize, 0)) return false;
    if (__builtin_expect((dstAddr & cpu->DTCMMask) == cpu->DTCMBase ||
                         (end & cpu->DTCMMask) == cpu->DTCMBase, 0)) return false;
    const u32 p0 = dstAddr >> 12;
    const u32 p1 = end >> 12;
    for (u32 p = p0; p <= p1; ++p)
        if (__builtin_expect(!(cpu->PU_Map[p] & 2u), 0)) return false;
    return true;
}

extern "C" u32 rc_asm_c_copy_gpu(ARMv5* cpu, const u8* src, u32 dstAddr, u32 size)
{
    if (__builtin_expect(!RcGpuDstPermOk(cpu, dstAddr, size), 0)) return 0u;
    const u32 reg = dstAddr >> 24;
    auto& gpu = cpu->NDS.GPU;
    if (reg == 0x06u)
    {
        gpu.WriteOrFillVRAMBlock(dstAddr, src, 0u, size, 4u);
        return 1u;
    }
    if (reg == 0x05u)
    {
        if (__builtin_expect((dstAddr & 0x7FFu) + size > 0x800u, 0)) return 0u;
        gpu.WritePaletteBlock(dstAddr, src, size, cpu->NDS.PowerControl9);
        return 1u;
    }
    if (reg == 0x07u)
    {
        if (__builtin_expect((dstAddr & 0x7FFu) + size > 0x800u, 0)) return 0u;
        gpu.WriteOAMBlock(dstAddr, src, size, cpu->NDS.PowerControl9);
        return 1u;
    }
    return 0u;
}

static inline u32 RcAsmFillGpuImpl(ARMv5* cpu, u32 val, u32 dstAddr, u32 size, u32 width)
{
    if (__builtin_expect(!RcGpuDstPermOk(cpu, dstAddr, size), 0)) return 0u;
    const u32 reg = dstAddr >> 24;
    auto& gpu = cpu->NDS.GPU;
    if (reg == 0x06u)
    {
        gpu.WriteOrFillVRAMBlock(dstAddr, nullptr, val, size, width);
        return 1u;
    }
    if (reg == 0x05u)
    {
        if (__builtin_expect((dstAddr & 0x7FFu) + size > 0x800u, 0)) return 0u;
        gpu.FillPaletteBlock(dstAddr, val, size, width, cpu->NDS.PowerControl9);
        return 1u;
    }
    if (reg == 0x07u)
    {
        if (__builtin_expect((dstAddr & 0x7FFu) + size > 0x800u, 0)) return 0u;
        gpu.FillOAMBlock(dstAddr, val, size, width, cpu->NDS.PowerControl9);
        return 1u;
    }
    return 0u;
}

extern "C" u32 rc_asm_c_fill16_gpu(ARMv5* cpu, u32 val, u32 dstAddr, u32 size)
{
    return RcAsmFillGpuImpl(cpu, val & 0xFFFFu, dstAddr, size, 2u);
}

extern "C" u32 rc_asm_c_fill32_gpu(ARMv5* cpu, u32 val, u32 dstAddr, u32 size)
{
    return RcAsmFillGpuImpl(cpu, val, dstAddr, size, 4u);
}

extern "C" u32 rc_asm_c_dma3_gxfifo(ARMv5* cpu, u32 val)
{
    return cpu->NDS.TryRunDMA9ImmediateGXFIFO(3u, val, cpu->RcLeft);
}

extern "C" void rc_asm_c_gxfifo_word(ARMv5* cpu, u32 val)
{
    cpu->NDS.GPU.GPU3D.WriteToGXFIFO(val);
}

extern "C" s32 rc_asm_c_cp_save(ARMv5* cpu, u32* out)
{
    auto& nds = cpu->NDS;
    const s32 spent = cpu->RcBudget - cpu->RcLeft;
    const u64 now9 = nds.ARM9Timestamp + (spent > 0 ? (u32)spent : 0u);
    u32 extra = 0;
    if (!nds.SaveMathContextAt(out, now9, extra))
        return -1;
    return (s32)extra;
}

extern "C" void rc_asm_c_cp_restore(ARMv5* cpu, const u32* in)
{
    auto& nds = cpu->NDS;
    const s32 spent = cpu->RcBudget - cpu->RcLeft;
    const u64 now9 = nds.ARM9Timestamp + (spent > 0 ? (u32)spent : 0u);
    nds.RestoreMathContextAt(in, now9);
}

extern "C" u64 rc_asm_c_uldiv(u64 num, u64 den)
{
    return num / den;
}

extern "C" u64 rc_asm_c_ulmod(u64 num, u64 den)
{
    return num % den;
}
