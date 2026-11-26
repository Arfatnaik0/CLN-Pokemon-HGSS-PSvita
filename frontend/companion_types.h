// Type display interface adapted from PokeDaisy (GPL-3.0).
// Based on PokeDaisy by Lidor Itzhari - https://github.com/lidor30/pokedaisy
// Reference commit: 52f959770de4085bacfda16e6d77be7e91134bc4
// Modified 2026 for the PS Vita port: do not bundle type names or matchup data.
#pragma once
#include <string>

namespace CompanionTypes
{
constexpr int None = -1;
inline bool Valid(int type) { return type >= 0 && type < 18 && type != 9; }
inline const char* Name(int type)
{
    if (!Valid(type)) return "NONE";
    static const char* labels[] = { "TYPE 0", "TYPE 1", "TYPE 2", "TYPE 3", "TYPE 4",
        "TYPE 5", "TYPE 6", "TYPE 7", "TYPE 8", "TYPE 9", "TYPE 10", "TYPE 11",
        "TYPE 12", "TYPE 13", "TYPE 14", "TYPE 15", "TYPE 16", "TYPE 17" };
    return labels[type];
}
inline int Cycle(int type, int direction, bool allowNone = false)
{
    do { type = (type + (direction < 0 ? -1 : 1) + 19) % 19; }
    while (type == 9 || (!allowNone && type == 18));
    return type == 18 ? None : type;
}
// A negative result means the matchup is unavailable, not neutral.
inline int Single(int, int) { return -1; }
inline int Multiplier(int, int, int = None) { return -1; }
inline const char* Label(int pct)
{
    switch (pct) { case 0: return "IMMUNE 0X"; case 25: return "RESISTED 0.25X";
        case 50: return "RESISTED 0.5X"; case 100: return "NEUTRAL 1X";
        case 200: return "SUPER 2X"; case 400: return "SUPER 4X";
        default: return "NO MATCHUP DATA"; }
}
}
