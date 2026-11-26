#pragma once
// Guide entry interface for the optional Companion panel.
// Originally adapted from PokeDaisy by Lidor Itzhari (GPL-3.0):
// https://github.com/lidor30/pokedaisy
// No built-in third-party game guides or walkthrough text are bundled in this port.
// Modified 2026 for the PS Vita port: remove bundled guide content.
#include <string>
#include <vector>

namespace Companion
{
struct GuideEntry
{
    const char* title;
    const char* hint;
    const char* answer;
};

inline std::vector<GuideEntry> GuideFor(const std::string&)
{
    return {};
}
} // namespace Companion
