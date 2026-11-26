#pragma once
// Optional in-memory DS evolution adjustment using the player's ROM data.
// The ROM file on disk is not modified.
// Modified 2026 for the PS Vita port: remove game-specific GBA signatures.
#include <cstdint>
#include <string>
#include <vector>

namespace TradeEvolutions
{
// A DS game (Diamond, Pearl, Platinum, HeartGold, SoulSilver, Black, White, Black 2, White 2):
// the evolutions changed (0: not one of those games, or none found). `log` says which.
int PatchNds(std::vector<uint8_t>& rom, std::string& log);
int PatchNds(uint8_t* rom, size_t size, std::string& log);

// Unavailable for GBA: returns zero and explains this in `log`.
int PatchGba(uint8_t* rom, size_t size, std::string& log);
}
