// Runtime in-game PS Vita PlayStation button prompt overlay for Pokémon HeartGold & SoulSilver.
// Intercepts ROM reads in memory without modifying the .nds file on disk or affecting host replay.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

namespace VitaButtonPrompts
{

enum PsBtn : uint8_t
{
    PS_BTN_CROSS = 0,
    PS_BTN_CIRCLE = 1,
    PS_BTN_TRIANGLE = 2,
    PS_BTN_SQUARE = 3,
};

enum DsBtn : uint8_t
{
    DS_BTN_A = 0,
    DS_BTN_B = 1,
    DS_BTN_X = 2,
    DS_BTN_Y = 3,
};

// Gen4 1-based character codes mapping to unused 0-based font glyph slots 0x01EC..0x01EF.
static constexpr uint16_t kFontGlyphBase = 0x01ECu;
static constexpr uint16_t kCharCross    = kFontGlyphBase + 1u + PS_BTN_CROSS;    // 0x01ED
static constexpr uint16_t kCharCircle   = kFontGlyphBase + 1u + PS_BTN_CIRCLE;   // 0x01EE
static constexpr uint16_t kCharTriangle = kFontGlyphBase + 1u + PS_BTN_TRIANGLE; // 0x01EF
static constexpr uint16_t kCharSquare   = kFontGlyphBase + 1u + PS_BTN_SQUARE;   // 0x01F0

// Crisp 8x8 2px-stroke PlayStation icon bitmaps (MSB = x=0, LSB = x=7)
// Designed with clean corner margins to sit inside HeartGold's 16x16 circular button badges
// and match the stroke weight of the native 2px DS A/B/X/Y icons and dialogue font.
static constexpr uint8_t kIconBitmap[4][8] = {
    // PS_BTN_CROSS (×)
    { 0x42, 0xE7, 0x7E, 0x3C, 0x3C, 0x7E, 0xE7, 0x42 },
    // PS_BTN_CIRCLE (○)
    { 0x3C, 0x7E, 0xC3, 0xC3, 0xC3, 0xC3, 0x7E, 0x3C },
    // PS_BTN_TRIANGLE (△)
    { 0x18, 0x3C, 0x66, 0x66, 0xC3, 0xC3, 0xFF, 0xFF },
    // PS_BTN_SQUARE (□)
    { 0xFF, 0xFF, 0xC3, 0xC3, 0xC3, 0xC3, 0xFF, 0xFF },
};

// Crisp 8x8 PlayStation font bitmaps (slightly thinner 1px/1.5px stroke for 16px dialogue text with 1px drop shadow)
static constexpr uint8_t kFontBitmap[4][8] = {
    // PS_BTN_CROSS (×)
    { 0xC3, 0xE7, 0x7E, 0x3C, 0x3C, 0x7E, 0xE7, 0xC3 },
    // PS_BTN_CIRCLE (○)
    { 0x3C, 0x66, 0xC3, 0xC3, 0xC3, 0xC3, 0x66, 0x3C },
    // PS_BTN_TRIANGLE (△)
    { 0x18, 0x3C, 0x66, 0x66, 0xC3, 0xC3, 0xFF, 0x00 },
    // PS_BTN_SQUARE (□)
    { 0xFF, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xFF },
};

inline PsBtn MapDsToPs(DsBtn ds, bool byLabel)
{
    switch (ds)
    {
    case DS_BTN_A: return byLabel ? PS_BTN_CROSS : PS_BTN_CIRCLE;
    case DS_BTN_B: return byLabel ? PS_BTN_CIRCLE : PS_BTN_CROSS;
    case DS_BTN_X: return PS_BTN_TRIANGLE;
    case DS_BTN_Y: return PS_BTN_SQUARE;
    }
    return PS_BTN_CROSS;
}

inline uint16_t PsCharCode(PsBtn ps)
{
    return (uint16_t)(kFontGlyphBase + 1u + (uint16_t)ps);
}

struct PatchSpan
{
    uint32_t off;
    std::vector<uint8_t> data;
};

struct TextPatchSlot
{
    uint32_t romOff;
    uint16_t xorKey;
    DsBtn dsBtn;
};

struct UncompIconSlot
{
    uint32_t romBase; // ROM offset of NCGR pixel data (after RAHC header)
    uint16_t tiles[4];
    uint8_t bx, by;   // 8x8 interior top-left within 16x16 grid
    uint8_t bgCol;
    uint8_t fgTop, fgMid, fgBot;
    DsBtn dsBtn;
};

class Overlay
{
public:
    using ReadFn = std::function<void(size_t off, size_t len, void* dst)>;

    void Clear()
    {
        Spans.clear();
        A014Orig.clear();
        A014RomOff = 0;
        A014RawLen = 0;
        UncompIcons.clear();
        FontSpans.clear();
        TextSlots.clear();
        Initialized = false;
        ByLabel = true;
    }

    bool Init(const ReadFn& read, size_t romLen, bool byLabel)
    {
        Clear();
        if (romLen < 0x200) return false;

        uint8_t hdr[0x58];
        read(0, sizeof(hdr), hdr);
        // Only activate on Pokémon HeartGold / SoulSilver (IPK* / IPG*)
        if (memcmp(hdr + 0x0C, "IPK", 3) != 0 && memcmp(hdr + 0x0C, "IPG", 3) != 0)
            return false;

        const uint32_t fntOff = ReadU32(hdr + 0x40);
        const uint32_t fntSz  = ReadU32(hdr + 0x44);
        const uint32_t fatOff = ReadU32(hdr + 0x48);
        const uint32_t fatSz  = ReadU32(hdr + 0x4C);
        if (!fntSz || !fatSz || fntOff + fntSz > romLen || fatOff + fatSz > romLen)
            return false;

        std::vector<uint8_t> fnt(fntSz);
        std::vector<uint8_t> fat(fatSz);
        read(fntOff, fntSz, fnt.data());
        read(fatOff, fatSz, fat.data());

        // Sacred Gold Plus replaces overlay 54 (options_app, retail ~4.3 KB) with a rewritten
        // >8 KB native Plus Options / Field Guide module that validates a/0/1/6 font data.
        bool isSgp = false;
        if (memcmp(hdr + 0x0C, "IPKE", 4) == 0 && fatSz >= 55u * 8u)
        {
            const uint32_t ov54Start = ReadU32(fat.data() + 54u * 8u);
            const uint32_t ov54End   = ReadU32(fat.data() + 54u * 8u + 4u);
            if (ov54End > ov54Start && (ov54End - ov54Start) > 8192u)
                isSgp = true;
        }

        auto findFile = [&](const char* path, uint32_t& outStart, uint32_t& outEnd) -> bool {
            uint16_t dirId = 0xF000;
            const char* p = path;
            while (*p)
            {
                const char* slash = strchr(p, '/');
                const size_t nlen = slash ? (size_t)(slash - p) : strlen(p);
                const bool wantDir = (slash != nullptr);
                const uint32_t idx = dirId & 0xFFFu;
                if ((idx + 1u) * 8u > fntSz) return false;
                const uint32_t subOff = ReadU32(fnt.data() + idx * 8u);
                uint16_t fid = ReadU16(fnt.data() + idx * 8u + 4u);
                uint32_t cur = subOff;
                bool matched = false;
                while (cur < fntSz)
                {
                    const uint8_t b = fnt[cur++];
                    if (b == 0) break;
                    const bool isDir = (b & 0x80u) != 0;
                    const uint8_t len = b & 0x7Fu;
                    if (cur + len + (isDir ? 2u : 0u) > fntSz) return false;
                    const bool same = (len == nlen && memcmp(fnt.data() + cur, p, nlen) == 0);
                    cur += len;
                    if (isDir)
                    {
                        const uint16_t child = ReadU16(fnt.data() + cur);
                        cur += 2;
                        if (wantDir && same)
                        {
                            dirId = child;
                            matched = true;
                            break;
                        }
                    }
                    else
                    {
                        if (!wantDir && same)
                        {
                            if (((uint32_t)fid + 1u) * 8u > fatSz) return false;
                            outStart = ReadU32(fat.data() + (uint32_t)fid * 8u);
                            outEnd   = ReadU32(fat.data() + (uint32_t)fid * 8u + 4u);
                            return outStart < outEnd && outEnd <= romLen;
                        }
                        fid++;
                    }
                }
                if (!matched) return false;
                p = slash + 1;
            }
            return false;
        };

        struct NarcTable
        {
            uint32_t gmifBase = 0;
            std::vector<std::pair<uint32_t, uint32_t>> members;
        };

        auto openNarc = [&](const char* path, NarcTable& tbl) -> bool {
            uint32_t ns = 0, ne = 0;
            if (!findFile(path, ns, ne) || ne - ns < 40) return false;
            uint8_t nh[28];
            read(ns, sizeof(nh), nh);
            if (memcmp(nh, "NARC", 4) != 0 || memcmp(nh + 16, "BTAF", 4) != 0) return false;
            const uint32_t btafSz = ReadU32(nh + 20);
            const uint32_t cnt = ReadU32(nh + 24);
            if (cnt == 0 || 12u + cnt * 8u > btafSz || ns + 16u + btafSz + 16u > ne) return false;

            std::vector<uint8_t> entries(cnt * 8u);
            read(ns + 28u, entries.size(), entries.data());
            uint8_t btnf[8];
            read(ns + 16u + btafSz, 8, btnf);
            if (memcmp(btnf, "BTNF", 4) != 0) return false;
            const uint32_t btnfSz = ReadU32(btnf + 4);
            const uint32_t gmifOff = ns + 16u + btafSz + btnfSz;
            if (gmifOff + 8u > ne) return false;
            uint8_t gmif[8];
            read(gmifOff, 8, gmif);
            if (memcmp(gmif, "GMIF", 4) != 0) return false;

            tbl.gmifBase = gmifOff + 8u;
            tbl.members.resize(cnt);
            for (uint32_t i = 0; i < cnt; i++)
            {
                tbl.members[i].first  = ReadU32(entries.data() + i * 8u);
                tbl.members[i].second = ReadU32(entries.data() + i * 8u + 4u);
            }
            return true;
        };

        // 1. Overworld Touch UI & Start Menu sprites: a/0/1/4[70] (LZ10-compressed 4bpp NCGR)
        {
            NarcTable nt;
            if (openNarc("a/0/1/4", nt) && nt.members.size() > 70)
            {
                const uint32_t ms = nt.gmifBase + nt.members[70].first;
                const uint32_t ml = nt.members[70].second - nt.members[70].first;
                if (ml > 16 && ml < 65536)
                {
                    std::vector<uint8_t> raw(ml);
                    read(ms, ml, raw.data());
                    std::vector<uint8_t> dec;
                    if (Lz10Decompress(raw.data(), raw.size(), dec) && dec.size() >= 0x30 + 296 * 32 &&
                        memcmp(dec.data(), "RGCN", 4) == 0)
                    {
                        const uint32_t charOff = ReadU16(dec.data() + 12) + 0x20u;
                        if (charOff + 296u * 32u <= dec.size() &&
                            Check4bppRow(dec.data() + charOff, 11, 1, 0xF5, 0xFF, 0x5F) &&   // (Y) normal arc "5FFFF5"
                            Check4bppRow(dec.data() + charOff, 203, 1, 0xF9, 0xFF, 0x9F) &&  // (A) normal arc "9FFFF9"
                            Check4bppRow(dec.data() + charOff, 292, 1, 0x00, 0x00, 0x30))    // (X) MENU arc "00000322"
                        {
                            A014Orig = std::move(dec);
                            A014RomOff = ms;
                            A014RawLen = ml;
                        }
                    }
                }
            }
        }

        // 2. Uncompressed NCGR UI button badges: a/0/1/5[51], a/0/6/0[23], a/0/3/9[20]
        auto inspectUncompNcgr = [&](const char* narcPath, uint32_t memberIdx,
                                     const uint16_t* aTiles, const uint16_t* bTiles,
                                     uint8_t bgCol, uint8_t fgTop, uint8_t fgMid, uint8_t fgBot,
                                     uint8_t arcB2, uint8_t arcB3) {
            NarcTable nt;
            if (!openNarc(narcPath, nt) || nt.members.size() <= memberIdx) return;
            const uint32_t ms = nt.gmifBase + nt.members[memberIdx].first;
            const uint32_t ml = nt.members[memberIdx].second - nt.members[memberIdx].first;
            if (ml < 0x30 + 128) return;
            uint8_t nhdr[0x30];
            read(ms, sizeof(nhdr), nhdr);
            if (memcmp(nhdr, "RGCN", 4) != 0) return;
            const uint32_t charOff = ReadU16(nhdr + 12) + 0x20u;
            auto checkAndAdd = [&](const uint16_t t[4], DsBtn btn) {
                if (!t) return;
                uint32_t maxT = std::max(std::max(t[0], t[1]), std::max(t[2], t[3]));
                if (charOff + (maxT + 1u) * 32u > ml) return;
                uint8_t tile0[32];
                read(ms + charOff + t[0] * 32u, 32, tile0);
                // Verify row 1 bytes 2..3 match the expected badge circle top arc
                if (tile0[6] == arcB2 && tile0[7] == arcB3)
                {
                    UncompIconSlot s;
                    s.romBase = ms + charOff;
                    for (int k = 0; k < 4; k++) s.tiles[k] = t[k];
                    s.bx = 4; s.by = 4;
                    s.bgCol = bgCol;
                    s.fgTop = fgTop; s.fgMid = fgMid; s.fgBot = fgBot;
                    s.dsBtn = btn;
                    UncompIcons.push_back(s);
                }
            };
            checkAndAdd(aTiles, DS_BTN_A);
            checkAndAdd(bTiles, DS_BTN_B);
        };

        {
            static constexpr uint16_t kBagA[4] = { 262, 263, 264, 265 };
            static constexpr uint16_t kBagB[4] = { 298, 299, 300, 301 };
            // Row 1 of a/0/1/5[51]: "00000DFFFFD00000" -> tile0[4..7] = 00, 00, D0, FF
            inspectUncompNcgr("a/0/1/5", 51, kBagA, kBagB, 0x1, 0xF, 0xE, 0xD, 0xD0, 0xFF);

            static constexpr uint16_t kGearA[4] = { 144, 145, 146, 147 };
            static constexpr uint16_t kGearB[4] = { 172, 173, 174, 175 };
            inspectUncompNcgr("a/0/6/0", 23, kGearA, kGearB, 0x1, 0xF, 0xE, 0xD, 0xD0, 0xFF);

            static constexpr uint16_t kSumA[4] = { 0, 1, 2, 3 };
            // Row 1 of a/0/3/9[20]: "0000001111000000" -> tile0[4..7] = 00, 00, 00, 11
            inspectUncompNcgr("a/0/3/9", 20, kSumA, nullptr, 0xD, 0x3, 0x3, 0x3, 0x00, 0x11);
        }

        // 3. Inject 2bpp PlayStation glyphs into unused slots 0x01EC..0x01EF in fonts a/0/1/6[0..4].
        // Skip on Sacred Gold Plus (rewritten >8 KB overlay 54): SGP's native Plus Options /
        // Field Guide validates a/0/1/6 font data and aborts back to the X-Menu on any mismatch.
        // Keeping FontSpans empty also skips a/0/2/7 dialogue glyph substitution below while
        // preserving all graphical PlayStation button badges (a/0/1/4, a/0/1/5, a/0/6/0, a/0/3/9, a/0/6/8).
        if (!isSgp)
        {
            NarcTable nt;
            if (openNarc("a/0/1/6", nt))
            {
                std::vector<uint8_t> glyphBlock(4 * 64, 0);
                for (int b = 0; b < 4; b++)
                    EncodeFontGlyph(kFontBitmap[b], glyphBlock.data() + b * 64);
                const std::vector<uint8_t> widthBlock = { 10, 10, 10, 10 };

                const uint32_t maxFonts = std::min<uint32_t>((uint32_t)nt.members.size(), 5u);
                for (uint32_t fi = 0; fi < maxFonts; fi++)
                {
                    const uint32_t ms = nt.gmifBase + nt.members[fi].first;
                    const uint32_t ml = nt.members[fi].second - nt.members[fi].first;
                    if (ml < 0x8000) continue;
                    uint8_t fhdr[16];
                    read(ms, 16, fhdr);
                    const uint32_t hdrSz = ReadU32(fhdr + 0);
                    const uint32_t wtOff = ReadU32(fhdr + 4);
                    const uint32_t numG  = ReadU32(fhdr + 8);
                    if (hdrSz != 0x10 || numG < kFontGlyphBase + 4u || wtOff + numG > ml) continue;
                    uint8_t wchk[4];
                    read(ms + wtOff + kFontGlyphBase, 4, wchk);
                    if (wchk[0] == 0 && wchk[1] == 0 && wchk[2] == 0 && wchk[3] == 0)
                    {
                        FontSpans.push_back({ ms + hdrSz + (uint32_t)kFontGlyphBase * 64u, glyphBlock });
                        FontSpans.push_back({ ms + wtOff + (uint32_t)kFontGlyphBase, widthBlock });
                    }
                }
            }
        }

        // 4. Scan dialogue msgdata a/0/2/7 for "A/B/X/Y Button" / "A/B BUTTON" / "A or X Button"
        if (!FontSpans.empty())
        {
            NarcTable nt;
            if (openNarc("a/0/2/7", nt))
            {
                std::vector<uint8_t> bankBuf;
                std::vector<uint16_t> chars;
                for (uint32_t bi = 0; bi < (uint32_t)nt.members.size(); bi++)
                {
                    // Sacred Gold Plus stores its CRC32-checked binary Guide payload in member 829
                    // of a/0/2/7 (830 members total); never scan or patch it as Gen 4 dialogue text.
                    if (bi == 829u && nt.members.size() == 830u) continue;
                    const uint32_t ms = nt.gmifBase + nt.members[bi].first;
                    const uint32_t ml = nt.members[bi].second - nt.members[bi].first;
                    if (ml < 12 || ml > 256 * 1024) continue;
                    bankBuf.resize(ml);
                    read(ms, ml, bankBuf.data());
                    if (memcmp(bankBuf.data(), "GRC", 3) == 0 || memcmp(bankBuf.data(), "SGP", 3) == 0) continue;
                    const uint16_t nstr = ReadU16(bankBuf.data() + 0);
                    const uint16_t seed = ReadU16(bankBuf.data() + 2);
                    if (nstr == 0 || 4u + (uint32_t)nstr * 8u > ml) continue;

                    for (uint32_t si = 0; si < nstr; si++)
                    {
                        const uint32_t k = (uint32_t)((seed * 0x2FDu * (si + 1u)) & 0xFFFFu);
                        const uint32_t mask = k | (k << 16);
                        const uint32_t off = ReadU32(bankBuf.data() + 4u + si * 8u) ^ mask;
                        const uint32_t ln  = ReadU32(bankBuf.data() + 8u + si * 8u) ^ mask;
                        if (ln < 8 || off + ln * 2u > ml) continue;

                        chars.resize(ln);
                        uint16_t ck = (uint16_t)((0x91BD3u * (si + 1u)) & 0xFFFFu);
                        for (uint32_t ci = 0; ci < ln; ci++)
                        {
                            chars[ci] = (uint16_t)(ReadU16(bankBuf.data() + off + ci * 2u) ^ ck);
                            ck = (uint16_t)(ck + 0x493Du);
                        }

                        // Match "<btn> Button", "<btn> BUTTON", and "A or X Button"
                        static constexpr uint16_t kSpButton[7] = { 0x01DE, 0x012C, 0x0159, 0x0158, 0x0158, 0x0153, 0x0152 }; // " Button"
                        static constexpr uint16_t kSpBUTTON[7] = { 0x01DE, 0x012C, 0x013F, 0x013E, 0x013E, 0x0139, 0x0138 }; // " BUTTON"
                        static constexpr uint16_t kSpOrSp[4]   = { 0x01DE, 0x0153, 0x0156, 0x01DE };                         // " or "

                        auto isBoundary = [&](uint32_t idx) -> bool {
                            if (idx == 0) return true;
                            const uint16_t p = chars[idx - 1];
                            return p == 0x01DE || p == 0xE000 || p == 0x25BC || p == 0x25BD ||
                                   p == 0x01B9 || p == 0x01B4 || p == 0x01B6 || p == 0x01BB; // space/nl/(/"/slash
                        };
                        auto matchSeq = [&](uint32_t pos, const uint16_t* seq, uint32_t n) -> bool {
                            if (pos + n > ln) return false;
                            for (uint32_t j = 0; j < n; j++)
                                if (chars[pos + j] != seq[j]) return false;
                            return true;
                        };
                        auto asDsBtn = [](uint16_t ch, DsBtn& out) -> bool {
                            if (ch == 0x012B) { out = DS_BTN_A; return true; } // 'A'
                            if (ch == 0x012C) { out = DS_BTN_B; return true; } // 'B'
                            if (ch == 0x0142) { out = DS_BTN_X; return true; } // 'X'
                            if (ch == 0x0143) { out = DS_BTN_Y; return true; } // 'Y'
                            return false;
                        };
                        auto recordSlot = [&](uint32_t ci, DsBtn btn) {
                            const uint16_t xk = (uint16_t)((0x91BD3u * (si + 1u) + ci * 0x493Du) & 0xFFFFu);
                            TextSlots.push_back({ ms + off + ci * 2u, xk, btn });
                        };

                        for (uint32_t ci = 0; ci + 8u <= ln; ci++)
                        {
                            DsBtn btn;
                            if (!asDsBtn(chars[ci], btn) || !isBoundary(ci)) continue;
                            if (matchSeq(ci + 1u, kSpButton, 7) || matchSeq(ci + 1u, kSpBUTTON, 7))
                            {
                                recordSlot(ci, btn);
                            }
                            else if (ci + 13u <= ln && matchSeq(ci + 1u, kSpOrSp, 4))
                            {
                                DsBtn btn2;
                                if (asDsBtn(chars[ci + 5u], btn2) &&
                                    (matchSeq(ci + 6u, kSpButton, 7) || matchSeq(ci + 6u, kSpBUTTON, 7)))
                                {
                                    recordSlot(ci, btn);
                                }
                            }
                        }
                    }
                }
            }
        }

        // 5. Pokedex bottom bar (a/0/6/8[4] NCGR + a/0/6/8[5, 6, 71] NSCRs, LZ10, HG & SS identical)
        {
            NarcTable nt;
            if (openNarc("a/0/6/8", nt) && nt.members.size() > 71)
            {
                auto loadLzMember = [&](uint32_t idx, uint32_t& outOff, uint32_t& outLen, std::vector<uint8_t>& outDec, const char* magic) -> bool {
                    const uint32_t ms = nt.gmifBase + nt.members[idx].first;
                    const uint32_t ml = nt.members[idx].second - nt.members[idx].first;
                    if (ml < 16 || ml >= 65536) return false;
                    std::vector<uint8_t> raw(ml);
                    read(ms, ml, raw.data());
                    if (!Lz10Decompress(raw.data(), raw.size(), outDec) || outDec.size() < 48 ||
                        memcmp(outDec.data(), magic, 4) != 0)
                        return false;
                    outOff = ms;
                    outLen = ml;
                    return true;
                };
                uint32_t ncOff = 0, ncLen = 0;
                std::vector<uint8_t> ncDec;
                if (loadLzMember(4, ncOff, ncLen, ncDec, "RGCN"))
                {
                    const uint32_t charOff = ReadU16(ncDec.data() + 12) + 0x20u;
                    if (charOff + 51u * 32u <= ncDec.size())
                    {
                        static constexpr uint32_t kDexNscrIds[3] = { 5, 6, 71 };
                        bool allOk = true;
                        for (int i = 0; i < 3; i++)
                        {
                            if (!loadLzMember(kDexNscrIds[i], DexNscrOff[i], DexNscrLen[i], DexNscrOrig[i], "RCSN"))
                                allOk = false;
                        }
                        if (allOk)
                        {
                            DexNcgrOrig = std::move(ncDec);
                            DexNcgrOff = ncOff;
                            DexNcgrLen = ncLen;
                        }
                        else
                        {
                            for (int i = 0; i < 3; i++) DexNscrOrig[i].clear();
                        }
                    }
                }
            }
        }

        // 6. Pokegear Town Map 6 skins (a/1/4/4[26..31] NCGR + a/1/4/4[32..37] NSCR, uncompressed)
        {
            NarcTable nt;
            if (openNarc("a/1/4/4", nt) && nt.members.size() >= 38)
            {
                for (uint32_t s = 0; s < 6; s++)
                {
                    const uint32_t ngOff = nt.gmifBase + nt.members[26 + s].first;
                    const uint32_t ngLen = nt.members[26 + s].second - nt.members[26 + s].first;
                    const uint32_t nsOff = nt.gmifBase + nt.members[32 + s].first;
                    const uint32_t nsLen = nt.members[32 + s].second - nt.members[32 + s].first;
                    if (ngLen < 0x30 + 64 * 32 || nsLen < 0x24 + 32 * 40 * 2) continue;
                    std::vector<uint8_t> ng(ngLen), ns(nsLen);
                    read(ngOff, ngLen, ng.data());
                    read(nsOff, nsLen, ns.data());
                    if (memcmp(ng.data(), "RGCN", 4) != 0 || memcmp(ns.data(), "RCSN", 4) != 0) continue;
                    const uint32_t charOff = ReadU16(ng.data() + 12) + 0x20u;
                    const uint32_t scOff = ReadU16(ns.data() + 12) + 0x14u;
                    if (charOff >= ngLen || scOff + 32u * 40u * 2u > nsLen) continue;
                    GearSkinSlot gs;
                    gs.ncgrOff = ngOff;
                    gs.nscrOff = nsOff;
                    gs.charOff = charOff;
                    gs.scOff = scOff;
                    gs.ncgrOrig = std::move(ng);
                    gs.nscrOrig = std::move(ns);
                    GearSkins.push_back(std::move(gs));
                }
            }
        }

        Initialized = !A014Orig.empty() || !UncompIcons.empty() || !FontSpans.empty() ||
                      !DexNcgrOrig.empty() || !GearSkins.empty();
        if (Initialized)
            RebuildSpans(read, byLabel);
        fprintf(stderr, "[vita-prompts] ready: a014=%d icons=%u fonts=%u text=%u dex=%d gear=%u spans=%u byLabel=%d\n",
                A014Orig.empty() ? 0 : 1,
                (unsigned)UncompIcons.size(),
                (unsigned)(FontSpans.size() / 2),
                (unsigned)TextSlots.size(),
                DexPatched ? 1 : 0,
                (unsigned)GearSkins.size(),
                (unsigned)Spans.size(),
                byLabel ? 1 : 0);
        return Initialized;
    }

    void SetByLabel(const ReadFn& read, bool byLabel)
    {
        if (!Initialized || byLabel == ByLabel) return;
        RebuildSpans(read, byLabel);
    }

    void Apply(size_t offset, size_t len, uint8_t* dst) const
    {
        if (Spans.empty() || len == 0) return;
        const uint64_t rStart = (uint64_t)offset;
        const uint64_t rEnd = rStart + (uint64_t)len;
        // Binary search first span whose end > rStart
        auto it = std::lower_bound(Spans.begin(), Spans.end(), rStart,
            [](const PatchSpan& s, uint64_t key) {
                return (uint64_t)s.off + (uint64_t)s.data.size() <= key;
            });
        for (; it != Spans.end() && (uint64_t)it->off < rEnd; ++it)
        {
            const uint64_t sStart = (uint64_t)it->off;
            const uint64_t sEnd = sStart + (uint64_t)it->data.size();
            const uint64_t ovStart = std::max(rStart, sStart);
            const uint64_t ovEnd = std::min(rEnd, sEnd);
            if (ovStart < ovEnd)
                memcpy(dst + (ovStart - rStart), it->data.data() + (ovStart - sStart), (size_t)(ovEnd - ovStart));
        }
    }

    bool Active() const { return !Spans.empty(); }
    bool HasDexPatch() const { return DexPatched; }
    size_t SpanCount() const { return Spans.size(); }

private:
    struct GearSkinSlot
    {
        uint32_t ncgrOff = 0, nscrOff = 0;
        uint32_t charOff = 0, scOff = 0;
        std::vector<uint8_t> ncgrOrig, nscrOrig;
    };
    std::vector<PatchSpan> Spans;
    std::vector<uint8_t> A014Orig;
    uint32_t A014RomOff = 0;
    uint32_t A014RawLen = 0;
    std::vector<uint8_t> DexNcgrOrig;
    uint32_t DexNcgrOff = 0, DexNcgrLen = 0;
    std::vector<uint8_t> DexNscrOrig[3];
    uint32_t DexNscrOff[3] = {}, DexNscrLen[3] = {};
    bool DexPatched = false;
    std::vector<GearSkinSlot> GearSkins;
    std::vector<UncompIconSlot> UncompIcons;
    std::vector<PatchSpan> FontSpans;
    std::vector<TextPatchSlot> TextSlots;
    bool Initialized = false;
    bool ByLabel = true;

    static uint16_t ReadU16(const uint8_t* p)
    {
        return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
    }
    static uint32_t ReadU32(const uint8_t* p)
    {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }

    static bool Check4bppRow(const uint8_t* pixBase, uint32_t tileId, uint32_t row, uint8_t b0, uint8_t b1, uint8_t b2)
    {
        const uint8_t* p = pixBase + tileId * 32u + row * 4u;
        return p[0] == b0 && p[1] == b1 && p[2] == b2;
    }

    static void Patch4bppIcon(uint8_t* pixBase, const uint16_t tiles[4], uint8_t bx, uint8_t by,
                              uint8_t bgCol, uint8_t fgTop, uint8_t fgMid, uint8_t fgBot, PsBtn ps)
    {
        const uint8_t* bm = kIconBitmap[(int)ps];
        for (int dy = 0; dy < 8; dy++)
        {
            const uint8_t fg = (dy <= 2) ? fgTop : (dy <= 4 ? fgMid : fgBot);
            const uint8_t bits = bm[dy];
            const int y = (int)by + dy;
            const int ty = y >> 3, py = y & 7;
            for (int dx = 0; dx < 8; dx++)
            {
                const uint8_t col = (bits & (0x80u >> dx)) ? fg : bgCol;
                const int x = (int)bx + dx;
                const int tx = x >> 3, px = x & 7;
                const uint16_t tid = tiles[ty * 2 + tx];
                uint8_t& byte = pixBase[(uint32_t)tid * 32u + (uint32_t)py * 4u + (uint32_t)(px >> 1)];
                if (px & 1) byte = (uint8_t)((byte & 0x0Fu) | (col << 4));
                else        byte = (uint8_t)((byte & 0xF0u) | (col & 0x0Fu));
            }
        }
    }

    static void EncodeFontGlyph(const uint8_t bm[8], uint8_t out64[64])
    {
        // Build 16x16 2bpp pixel buffer: 0=transparent, 1=fg, 2=drop shadow, 3=bg inside width 0..9
        uint8_t px[16][16];
        memset(px, 0, sizeof(px));
        for (int y = 3; y <= 12; y++)
            for (int x = 0; x < 10; x++)
                px[y][x] = 3;
        // Drop shadow at (+1, 0), (0, +1), (+1, +1)
        for (int dy = 0; dy < 8; dy++)
        {
            for (int dx = 0; dx < 8; dx++)
            {
                if (!(bm[dy] & (0x80u >> dx))) continue;
                const int x = dx, y = 4 + dy;
                px[y][x + 1] = 2;
                px[y + 1][x] = 2;
                px[y + 1][x + 1] = 2;
            }
        }
        // Foreground ink
        for (int dy = 0; dy < 8; dy++)
        {
            for (int dx = 0; dx < 8; dx++)
            {
                if (!(bm[dy] & (0x80u >> dx))) continue;
                px[4 + dy][dx] = 1;
            }
        }
        // Pack into 4 8x8 2bpp tiles (u16 LE per row, MSB-first pixel 0 at bits 14..15)
        for (int ty = 0; ty < 2; ty++)
        {
            for (int tx = 0; tx < 2; tx++)
            {
                uint8_t* tdst = out64 + (ty * 2 + tx) * 16;
                for (int y = 0; y < 8; y++)
                {
                    uint16_t v = 0;
                    for (int x = 0; x < 8; x++)
                        v |= (uint16_t)((px[ty * 8 + y][tx * 8 + x] & 3u) << (14 - 2 * x));
                    tdst[y * 2 + 0] = (uint8_t)(v & 0xFFu);
                    tdst[y * 2 + 1] = (uint8_t)(v >> 8);
                }
            }
        }
    }

    static bool Lz10Decompress(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out)
    {
        if (srcLen < 4 || src[0] != 0x10) return false;
        const uint32_t outLen = (uint32_t)src[1] | ((uint32_t)src[2] << 8) | ((uint32_t)src[3] << 16);
        if (outLen == 0 || outLen > 1024 * 1024) return false;
        out.clear();
        out.reserve(outLen);
        size_t p = 4;
        while (out.size() < outLen && p < srcLen)
        {
            const uint8_t flags = src[p++];
            for (int bit = 0; bit < 8 && out.size() < outLen; bit++)
            {
                if (flags & (0x80u >> bit))
                {
                    if (p + 2 > srcLen) return false;
                    const uint8_t b1 = src[p++], b2 = src[p++];
                    const uint32_t len = (uint32_t)(b1 >> 4) + 3u;
                    const uint32_t disp = (uint32_t)(((b1 & 0x0Fu) << 8) | b2) + 1u;
                    if (disp > out.size()) return false;
                    for (uint32_t k = 0; k < len && out.size() < outLen; k++)
                        out.push_back(out[out.size() - disp]);
                }
                else
                {
                    if (p >= srcLen) return false;
                    out.push_back(src[p++]);
                }
            }
        }
        return out.size() == outLen;
    }

    static std::vector<uint8_t> Lz10Compress(const uint8_t* src, size_t len, bool vramSafe = true)
    {
        // Optimal-parse VRAM-safe LZ10 (minDisp = 2, maxDisp = 4096, matchLen = 3..18).
        // Each literal costs 9 bits (1 flag + 8 data); each match costs 17 bits (1 flag + 16 ref).
        std::vector<uint32_t> dp(len + 1, 0x3FFFFFFFu);
        std::vector<uint8_t> bestLen(len, 0);
        std::vector<uint16_t> bestDisp(len, 0);
        dp[len] = 0;

        // 2-byte hash chain for O(1) average match search across 4 KB window
        std::vector<int> head(65536, -1);
        std::vector<int> prev(len, -1);
        for (size_t i = 0; i + 1 < len; i++)
        {
            const uint32_t h = ((uint32_t)src[i] << 8) | src[i + 1];
            prev[i] = head[h];
            head[h] = (int)i;
        }

        // Precompute best match at each position (for lengths 3..18)
        // Store per-position matches? No: just scan backwards from len-1..0 using prev[] chains!
        // Since prev[] only points backwards (q < i), scanning i from len-1 down to 0 works directly!
        for (size_t i = len; i-- > 0; )
        {
            uint32_t cost = dp[i + 1] + 9u;
            uint8_t bl = 0;
            uint16_t bd = 0;
            const size_t maxL = std::min<size_t>(18, len - i);
            if (maxL >= 3 && i >= 2)
            {
                const int minQ = (i > 4096) ? (int)(i - 4096) : 0;
                uint8_t bestLAt = 0;
                for (int q = prev[i]; q >= minQ; q = prev[q])
                {
                    const size_t disp = i - (size_t)q;
                    if (vramSafe && disp < 2) continue; // VRAM-safe minDisp = 2
                    if (src[q + 2] != src[i + 2]) continue;
                    size_t l = 3;
                    while (l < maxL && src[q + l] == src[i + l]) l++;
                    if (l > bestLAt)
                    {
                        for (size_t k = std::max<size_t>(3, bestLAt + 1); k <= l; k++)
                        {
                            const uint32_t mc = dp[i + k] + 17u;
                            if (mc < cost)
                            {
                                cost = mc;
                                bl = (uint8_t)k;
                                bd = (uint16_t)disp;
                            }
                        }
                        bestLAt = (uint8_t)l;
                        if (bestLAt == maxL) break;
                    }
                }
            }
            dp[i] = cost;
            bestLen[i] = bl;
            bestDisp[i] = bd;
        }

        std::vector<uint8_t> out;
        out.reserve(len / 2 + 16);
        out.push_back(0x10);
        out.push_back((uint8_t)(len & 0xFFu));
        out.push_back((uint8_t)((len >> 8) & 0xFFu));
        out.push_back((uint8_t)((len >> 16) & 0xFFu));

        size_t p = 0;
        while (p < len)
        {
            const size_t flagPos = out.size();
            out.push_back(0);
            uint8_t flags = 0;
            for (int bit = 0; bit < 8 && p < len; bit++)
            {
                if (bestLen[p] >= 3)
                {
                    flags |= (uint8_t)(0x80u >> bit);
                    const uint32_t d = (uint32_t)(bestDisp[p] - 1u);
                    out.push_back((uint8_t)((((uint32_t)bestLen[p] - 3u) << 4) | ((d >> 8) & 0x0Fu)));
                    out.push_back((uint8_t)(d & 0xFFu));
                    p += bestLen[p];
                }
                else
                {
                    out.push_back(src[p++]);
                }
            }
            out[flagPos] = flags;
        }
        return out;
    }

    void RebuildSpans(const ReadFn& read, bool byLabel)
    {
        ByLabel = byLabel;
        Spans.clear();

        // 1. a/0/1/4[70]
        if (!A014Orig.empty())
        {
            std::vector<uint8_t> mod = A014Orig;
            const uint32_t charOff = ReadU16(mod.data() + 12) + 0x20u;
            uint8_t* pix = mod.data() + charOff;
            static constexpr uint16_t kYNorm[4]  = { 10, 11, 12, 13 };
            static constexpr uint16_t kYPress[4] = { 30, 31, 32, 33 };
            static constexpr uint16_t kANorm[4]  = { 202, 203, 206, 207 };
            static constexpr uint16_t kAPress[4] = { 244, 245, 248, 249 };
            static constexpr uint16_t kXMenu[4]  = { 292, 293, 294, 295 };
            Patch4bppIcon(pix, kYNorm,  7, 4, 0x8, 0xF, 0xE, 0xD, MapDsToPs(DS_BTN_Y, byLabel));
            Patch4bppIcon(pix, kYPress, 7, 4, 0x8, 0xF, 0xE, 0xD, MapDsToPs(DS_BTN_Y, byLabel));
            Patch4bppIcon(pix, kANorm,  7, 4, 0xC, 0xF, 0xE, 0xD, MapDsToPs(DS_BTN_A, byLabel));
            Patch4bppIcon(pix, kAPress, 7, 4, 0xC, 0xF, 0xE, 0xD, MapDsToPs(DS_BTN_A, byLabel));
            Patch4bppIcon(pix, kXMenu,  4, 4, 0x5, 0xF, 0xE, 0xD, MapDsToPs(DS_BTN_X, byLabel));

            std::vector<uint8_t> comp = Lz10Compress(mod.data(), mod.size());
            if (comp.size() <= A014RawLen)
            {
                comp.resize(A014RawLen, 0);
                Spans.push_back({ A014RomOff, std::move(comp) });
            }
            else
            {
                fprintf(stderr, "[vita-prompts] WARNING: a/0/1/4[70] LZ10 %u > %u, skipping\n",
                        (unsigned)comp.size(), (unsigned)A014RawLen);
            }
        }

        // 2. Uncompressed NCGR badges
        for (const UncompIconSlot& s : UncompIcons)
        {
            uint8_t tilesBuf[128];
            for (int k = 0; k < 4; k++)
                read(s.romBase + (uint32_t)s.tiles[k] * 32u, 32, tilesBuf + k * 32);
            static constexpr uint16_t kLocal[4] = { 0, 1, 2, 3 };
            Patch4bppIcon(tilesBuf, kLocal, s.bx, s.by, s.bgCol, s.fgTop, s.fgMid, s.fgBot, MapDsToPs(s.dsBtn, byLabel));
            // Contiguous 4 tiles -> 1 span; non-contiguous -> 4 spans
            if (s.tiles[1] == s.tiles[0] + 1 && s.tiles[2] == s.tiles[0] + 2 && s.tiles[3] == s.tiles[0] + 3)
            {
                Spans.push_back({ s.romBase + (uint32_t)s.tiles[0] * 32u, std::vector<uint8_t>(tilesBuf, tilesBuf + 128) });
            }
            else
            {
                for (int k = 0; k < 4; k++)
                    Spans.push_back({ s.romBase + (uint32_t)s.tiles[k] * 32u, std::vector<uint8_t>(tilesBuf + k * 32, tilesBuf + (k + 1) * 32) });
            }
        }

        // 3. Font glyph overlays
        for (const PatchSpan& fs : FontSpans)
            Spans.push_back(fs);

        // 4. Dialogue text character overlays (2 bytes each, same length/offsets!)
        for (const TextPatchSlot& ts : TextSlots)
        {
            const uint16_t enc = (uint16_t)(PsCharCode(MapDsToPs(ts.dsBtn, byLabel)) ^ ts.xorKey);
            Spans.push_back({ ts.romOff, { (uint8_t)(enc & 0xFFu), (uint8_t)(enc >> 8) } });
        }

        // 5. Pokedex bottom bar (a/0/6/8[4] NCGR + a/0/6/8[5, 6, 71] NSCRs)
        DexPatched = false;
        if (!DexNcgrOrig.empty())
        {
            auto set4bpp = [](uint8_t* pixBase, uint32_t tid, int x, int y, uint8_t col) {
                uint8_t& byte = pixBase[tid * 32u + (uint32_t)y * 4u + (uint32_t)(x >> 1)];
                if (x & 1) byte = (uint8_t)((byte & 0x0Fu) | ((col & 0x0Fu) << 4));
                else       byte = (uint8_t)((byte & 0xF0u) | (col & 0x0Fu));
            };
            std::vector<uint8_t> mod = DexNcgrOrig;
            const uint32_t charOff = ReadU16(mod.data() + 12) + 0x20u;
            uint8_t* pix = mod.data() + charOff;

            // Y (Search): tiles [15X, 15 / 17, 18] — write right half into 15 (mirrored to 15X) and bottom into 17, 18
            {
                const uint8_t* bm = kIconBitmap[(int)MapDsToPs(DS_BTN_Y, byLabel)];
                for (int dy = 0; dy < 8; dy++)
                {
                    const uint8_t fg = (dy <= 2) ? 0xF : (dy <= 4 ? 0xE : 0xD);
                    const uint8_t bits = bm[dy];
                    if (dy < 3)
                    {
                        for (int dx = 4; dx < 8; dx++)
                            set4bpp(pix, 15, dx - 4, 5 + dy, (bits & (0x80u >> dx)) ? fg : 0x3);
                    }
                    else
                    {
                        for (int dx = 0; dx < 8; dx++)
                        {
                            const uint8_t col = (bits & (0x80u >> dx)) ? fg : 0x3;
                            const uint32_t tid = (dx < 4) ? 17u : 18u;
                            set4bpp(pix, tid, (dx < 4) ? (4 + dx) : (dx - 4), dy - 3, col);
                        }
                    }
                }
            }
            // X (List): tiles [14, 14X / 50, 50X] — symmetric left half into 14 & 50
            {
                const uint8_t* bm = kIconBitmap[(int)MapDsToPs(DS_BTN_X, byLabel)];
                for (int dy = 0; dy < 8; dy++)
                {
                    const uint8_t fg = (dy <= 2) ? 0xF : (dy <= 4 ? 0xE : 0xD);
                    const uint8_t bits = bm[dy];
                    for (int dx = 0; dx < 4; dx++)
                    {
                        const uint8_t col = (bits & (0x80u >> dx)) ? fg : 0x3;
                        if (dy < 3) set4bpp(pix, 14, 4 + dx, 5 + dy, col);
                        else        set4bpp(pix, 50, 4 + dx, dy - 3, col);
                    }
                }
            }
            // A (Check): tiles [3, 4 / 8, 9] at (4, 5)
            {
                static constexpr uint16_t kDexA[4] = { 3, 4, 8, 9 };
                Patch4bppIcon(pix, kDexA, 4, 5, 0x3, 0xF, 0xE, 0xD, MapDsToPs(DS_BTN_A, byLabel));
            }
            // B (Back/Quit): tiles [19, 20 / 23, 24] at (4, 3) (preserves rows 3..7 of 23,24)
            {
                static constexpr uint16_t kDexB[4] = { 19, 20, 23, 24 };
                Patch4bppIcon(pix, kDexB, 4, 3, 0x3, 0xF, 0xE, 0xD, MapDsToPs(DS_BTN_B, byLabel));
            }

            std::vector<uint8_t> compNcgr = Lz10Compress(mod.data(), mod.size());
            std::vector<uint8_t> compNscr[3];
            bool allFit = compNcgr.size() <= DexNcgrLen;
            for (int i = 0; i < 3 && allFit; i++)
            {
                std::vector<uint8_t> ns = DexNscrOrig[i];
                const uint32_t scOff = ReadU16(ns.data() + 12) + 0x14u;
                // Slot 0 top-left is at (r0, c2): remap tile 14 -> 15X (preserving palette bits)
                if (scOff + 6u <= ns.size())
                {
                    const uint16_t e = ReadU16(ns.data() + scOff + 4u);
                    if ((e & 0x3FFu) == 14u)
                    {
                        const uint16_t ne = (uint16_t)((e & 0xF000u) | 0x0400u | 15u);
                        ns[scOff + 4u] = (uint8_t)(ne & 0xFFu);
                        ns[scOff + 5u] = (uint8_t)(ne >> 8);
                    }
                }
                compNscr[i] = Lz10Compress(ns.data(), ns.size(), false);
                if (compNscr[i].size() > DexNscrLen[i]) allFit = false;
            }
            if (allFit)
            {
                compNcgr.resize(DexNcgrLen, 0);
                Spans.push_back({ DexNcgrOff, std::move(compNcgr) });
                for (int i = 0; i < 3; i++)
                {
                    compNscr[i].resize(DexNscrLen[i], 0);
                    Spans.push_back({ DexNscrOff[i], std::move(compNscr[i]) });
                }
                DexPatched = true;
            }
            else
            {
                fprintf(stderr, "[vita-prompts] WARNING: Pokedex LZ10 overflow (ncgr %u/%u), skipping\n",
                        (unsigned)compNcgr.size(), (unsigned)DexNcgrLen);
            }
        }

        // 6. Pokegear Town Map 6 skins (a/1/4/4[26..31] NCGR + a/1/4/4[32..37] NSCR, uncompressed)
        for (const GearSkinSlot& gs : GearSkins)
        {
            std::vector<uint8_t> ng = gs.ncgrOrig;
            std::vector<uint8_t> ns = gs.nscrOrig;
            uint8_t* pix = ng.data() + gs.charOff;
            const uint32_t ntiles = (uint32_t)(ng.size() - gs.charOff) / 32u;
            std::vector<uint8_t> used(ntiles, 0);
            for (uint32_t i = 0; i < 32u * 40u; i++)
            {
                const uint16_t tid = ReadU16(ns.data() + gs.scOff + i * 2u) & 0x3FFu;
                if (tid < ntiles) used[tid] = 1;
            }
            auto allocUnused = [&]() -> uint16_t {
                for (uint32_t t = 1; t < ntiles; t++)
                {
                    if (!used[t]) { used[t] = 1; return (uint16_t)t; }
                }
                return 0;
            };
            auto get4bpp = [&](uint32_t tid, int x, int y) -> uint8_t {
                const uint8_t byte = pix[tid * 32u + (uint32_t)y * 4u + (uint32_t)(x >> 1)];
                return (x & 1) ? (uint8_t)(byte >> 4) : (uint8_t)(byte & 0x0Fu);
            };
            auto set4bpp = [&](uint32_t tid, int x, int y, uint8_t col) {
                uint8_t& byte = pix[tid * 32u + (uint32_t)y * 4u + (uint32_t)(x >> 1)];
                if (x & 1) byte = (uint8_t)((byte & 0x0Fu) | ((col & 0x0Fu) << 4));
                else       byte = (uint8_t)((byte & 0xF0u) | (col & 0x0Fu));
            };
            auto cellAt = [&](int r, int c) -> uint16_t {
                return ReadU16(ns.data() + gs.scOff + (uint32_t)(r * 32 + c) * 2u);
            };
            auto setCell = [&](int r, int c, uint16_t v) {
                const uint32_t off = gs.scOff + (uint32_t)(r * 32 + c) * 2u;
                ns[off] = (uint8_t)(v & 0xFFu);
                ns[off + 1] = (uint8_t)(v >> 8);
            };

            // Patch (Y) badge: left half is (rMid, c) & (rBot, c) (mirrored horizontally at c+1)
            auto patchGearY = [&](int rMid, int rBot, int c) {
                const uint16_t tMid = cellAt(rMid, c) & 0x3FFu;
                const uint16_t tBot = cellAt(rBot, c) & 0x3FFu;
                if (tMid >= ntiles || tBot >= ntiles) return;
                const uint8_t bgCol = get4bpp(tMid, 4, 0);
                const uint8_t fgCol = get4bpp(tMid, 7, 4);
                const uint8_t* bm = kIconBitmap[(int)MapDsToPs(DS_BTN_Y, byLabel)];
                for (int dy = 0; dy < 8; dy++)
                {
                    const uint8_t bits = bm[dy];
                    for (int dx = 0; dx < 4; dx++)
                    {
                        const uint8_t col = (bits & (0x80u >> dx)) ? fgCol : bgCol;
                        if (dy < 7) set4bpp(tMid, 4 + dx, 1 + dy, col);
                        else        set4bpp(tBot, 4 + dx, 0, col);
                    }
                }
            };
            // Patch (X) badge: left half is (rTop, c) & (rBot, c); split shared flipY tile so triangle is upright!
            auto patchGearX = [&](int rTop, int rBot, int c) {
                const uint16_t eTop = cellAt(rTop, c);
                const uint16_t eBot = cellAt(rBot, c);
                const uint16_t tTop = eTop & 0x3FFu;
                uint16_t tBot = eBot & 0x3FFu;
                if (tTop >= ntiles || tBot >= ntiles) return;
                if (tBot == tTop && (eBot & 0x0800u))
                {
                    const uint16_t fresh = allocUnused();
                    if (!fresh) return;
                    for (int y = 0; y < 8; y++)
                        for (int x = 0; x < 8; x++)
                            set4bpp(fresh, x, y, get4bpp(tTop, x, 7 - y));
                    const uint16_t pal = eBot & 0xF000u;
                    setCell(rBot, c, (uint16_t)(pal | fresh));
                    setCell(rBot, c + 1, (uint16_t)(pal | 0x0400u | fresh));
                    tBot = fresh;
                }
                const uint8_t bgCol = get4bpp(tTop, 4, 2);
                const uint8_t fgCol = get4bpp(tTop, 7, 7);
                const uint8_t* bm = kIconBitmap[(int)MapDsToPs(DS_BTN_X, byLabel)];
                for (int dy = 0; dy < 8; dy++)
                {
                    const uint8_t bits = bm[dy];
                    for (int dx = 0; dx < 4; dx++)
                    {
                        const uint8_t col = (bits & (0x80u >> dx)) ? fgCol : bgCol;
                        if (dy < 4) set4bpp(tTop, 4 + dx, 4 + dy, col);
                        else        set4bpp(tBot, 4 + dx, dy - 4, col);
                    }
                }
            };

            const uint16_t yNormMid = cellAt(3, 28) & 0x3FFu;
            const uint16_t yPresMid = cellAt(22, 8) & 0x3FFu;
            patchGearY(3, 4, 28);
            if (yPresMid != yNormMid) patchGearY(22, 23, 8);

            const uint16_t xNormTop = cellAt(12, 28) & 0x3FFu;
            const uint16_t xPresTop = cellAt(22, 26) & 0x3FFu;
            patchGearX(12, 13, 28);
            if (xPresTop != xNormTop) patchGearX(22, 23, 26);

            Spans.push_back({ gs.ncgrOff, std::move(ng) });
            Spans.push_back({ gs.nscrOff, std::move(ns) });
        }

        std::sort(Spans.begin(), Spans.end(),
            [](const PatchSpan& a, const PatchSpan& b) { return a.off < b.off; });
    }
};

} // namespace VitaButtonPrompts
