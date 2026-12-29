// Type display interface adapted from PokeDaisy (GPL-3.0).
// Based on PokeDaisy by Lidor Itzhari - https://github.com/lidor30/pokedaisy
// Reference commit: 52f959770de4085bacfda16e6d77be7e91134bc4
// Modified 2026 for the PS Vita port: load type names and effectiveness chart
// dynamically from the player's ROM at runtime (no bundled game data tables).
#pragma once
#include <array>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace CompanionTypes
{
constexpr int None = -1;
inline bool& Type9EnabledStorage()
{
    static bool enabled = false;
    return enabled;
}
inline bool HasType9() { return Type9EnabledStorage(); }
inline bool Valid(int type) { return type >= 0 && type < 18 && (type != 9 || Type9EnabledStorage()); }

inline std::array<std::string, 18>& NamesStorage()
{
    static std::array<std::string, 18> names{};
    return names;
}
inline std::array<std::array<int16_t, 18>, 18>& ChartStorage()
{
    static std::array<std::array<int16_t, 18>, 18> chart{};
    return chart;
}
inline bool& ChartLoadedStorage()
{
    static bool loaded = false;
    return loaded;
}

inline void Reset()
{
    auto& names = NamesStorage();
    for (auto& s : names) s.clear();
    auto& chart = ChartStorage();
    for (auto& row : chart) row.fill(-1);
    ChartLoadedStorage() = false;
    Type9EnabledStorage() = false;
}

inline void LoadFromRom(const std::vector<std::string>& romNames, const int16_t (*romChart)[18], bool hasChart, bool hasType9 = false)
{
    Reset();
    bool enable9 = hasType9;
    if (!enable9 && romNames.size() > 9 && !romNames[9].empty())
    {
        std::string t9 = romNames[9];
        for (char& ch : t9) ch = (char)std::toupper((unsigned char)ch);
        if (t9.find('?') == std::string::npos && t9.find('-') == std::string::npos)
            enable9 = true;
    }
    Type9EnabledStorage() = enable9;
    auto& names = NamesStorage();
    for (int i = 0; i < 18 && i < (int)romNames.size(); i++)
    {
        if (!Valid(i) || romNames[i].empty()) continue;
        std::string up = romNames[i];
        for (char& ch : up) ch = (char)std::toupper((unsigned char)ch);
        names[i] = std::move(up);
    }
    if (hasChart && romChart)
    {
        auto& chart = ChartStorage();
        for (int a = 0; a < 18; a++)
            for (int d = 0; d < 18; d++)
                chart[a][d] = romChart[a][d];
        ChartLoadedStorage() = true;
    }
}

inline const char* Name(int type)
{
    if (!Valid(type)) return "NONE";
    const auto& names = NamesStorage();
    if (!names[type].empty()) return names[type].c_str();
    static const char* labels[] = { "TYPE 0", "TYPE 1", "TYPE 2", "TYPE 3", "TYPE 4",
        "TYPE 5", "TYPE 6", "TYPE 7", "TYPE 8", "TYPE 9", "TYPE 10", "TYPE 11",
        "TYPE 12", "TYPE 13", "TYPE 14", "TYPE 15", "TYPE 16", "TYPE 17" };
    return labels[type];
}
inline int Cycle(int type, int direction, bool allowNone = false)
{
    do { type = (type + (direction < 0 ? -1 : 1) + 19) % 19; }
    while ((type == 9 && !Type9EnabledStorage()) || (!allowNone && type == 18));
    return type == 18 ? None : type;
}
// A negative result means the matchup is unavailable, not neutral.
inline int Single(int atk, int def)
{
    if (!ChartLoadedStorage() || !Valid(atk) || !Valid(def)) return -1;
    return ChartStorage()[atk][def];
}
inline int Multiplier(int atk, int def1, int def2 = None)
{
    const int m1 = Single(atk, def1);
    if (m1 < 0) return -1;
    if (def2 == None || def2 == def1 || !Valid(def2)) return m1;
    const int m2 = Single(atk, def2);
    if (m2 < 0) return -1;
    return (m1 * m2) / 100;
}
inline const char* Label(int pct)
{
    switch (pct) { case 0: return "IMMUNE 0X"; case 25: return "RESISTED 0.25X";
        case 50: return "RESISTED 0.5X"; case 100: return "NEUTRAL 1X";
        case 200: return "SUPER 2X"; case 400: return "SUPER 4X";
        default: return "NO MATCHUP DATA"; }
}
}
