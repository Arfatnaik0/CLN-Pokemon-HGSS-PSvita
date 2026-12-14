#pragma once

// The watchdog reads only these atomics; it never inspects live emulator objects.
#include <atomic>
#include <cstdint>

namespace VitaDiag
{
inline std::atomic<uint32_t> active{0}, progress{0}, frame{0}, stage{0}, paused{0};
inline std::atomic<uint32_t> pc{0}, event{0}, detail{0}, renderThread{0};
inline std::atomic<uint32_t> wideThread[4]{}, wideState[4]{}, wideRemaining{0};
inline std::atomic<uint32_t> pipelineKicks{0}, pipelineCompletions{0}, pipelinePhase{0};
}
