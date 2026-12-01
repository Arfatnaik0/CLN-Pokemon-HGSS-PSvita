#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>

// Measured in interleaved stereo frames at 48 kHz. SDL serializes the callback
// with producer operations protected by SDL_LockAudioDevice.
class VitaAudioQueue
{
public:
    static constexpr int Target = 5760;
    static constexpr int Prime = 4800;
    static constexpr int Reprime = 1536;
    static constexpr int SoftFloor = 4320;
    static constexpr int Capacity = 16384;

    int Queued() const { return size; }
    bool Playing() const { return playing; }
    bool Recovering() const { return recoverySamples > 0; }
    int TargetFrames() const { return Target + (Recovering() ? 1024 : 0); }
    // Spend a small cushion on isolated long frames, then smoothly stretch before
    // the queue runs dry. Never overfill past TargetFrames() + 960.
    double Slowdown(double frameRatio) const
    {
        if (!playing && !Recovering()) return 1.0;
        const int target = TargetFrames();
        if (size >= target + 960) return 1.0;
        if (!Recovering() && size >= SoftFloor && frameRatio <= 1.06) return 1.0;
        const double qBoost = size < target
            ? (1.0 + 0.65 * double(target - size) / double(target))
            : 1.0;
        return std::min(3.5, std::max(1.0, frameRatio) * qBoost);
    }
    unsigned Underruns() const { return underruns; }

    void Reset()
    {
        read = size = attack = release = recoverySamples = 0;
        last[0] = last[1] = 0;
        playing = false;
        hasPlayed = false;
    }

    int Push(const int16_t* src, int frames)
    {
        const int count = std::min(frames, Capacity - size);
        const int write = (read + size) % Capacity;
        const int first = std::min(count, Capacity - write);
        std::memcpy(pcm + 2 * write, src, first * 4);
        std::memcpy(pcm, src + first * 2, (count - first) * 4);
        size += count;
        return count;
    }

    void Pull(int16_t* dst, int frames)
    {
        const int startThresh = hasPlayed ? Reprime : Prime;
        if (!playing && !release && size >= startThresh)
        {
            playing = true;
            hasPlayed = true;
            attack = Fade;
        }
        const int count = playing ? std::min(frames, size) : 0;
        if (count)
        {
            const int first = std::min(count, Capacity - read);
            std::memcpy(dst, pcm + read * 2, first * 4);
            std::memcpy(dst + first * 2, pcm, (count - first) * 4);
            read = (read + count) % Capacity;
            size -= count;
            for (int i = 0; attack && i < count; ++i)
            {
                const int gain = Fade - --attack;
                dst[i * 2] = dst[i * 2] * gain / Fade;
                dst[i * 2 + 1] = dst[i * 2 + 1] * gain / Fade;
            }
            last[0] = dst[count * 2 - 2];
            last[1] = dst[count * 2 - 1];
        }
        recoverySamples = std::max(0, recoverySamples - count);
        if (count == frames) return;
        if (playing)
        {
            playing = false;
            release = Fade;
            // Refill promptly after a stall with modest headroom (2s recovery window).
            recoverySamples = 48000 * 2;
            ++underruns;
        }
        int i = count;
        for (; release && i < frames; ++i)
        {
            --release;
            dst[2 * i] = last[0] * release / Fade;
            dst[2 * i + 1] = last[1] * release / Fade;
        }
        std::memset(dst + 2 * i, 0, (frames - i) * 4);
    }

private:
    static constexpr int Fade = 128;
    int16_t pcm[Capacity * 2];
    int16_t last[2] = {};
    int read = 0, size = 0, attack = 0, release = 0, recoverySamples = 0;
    unsigned underruns = 0;
    bool playing = false;
    bool hasPlayed = false;
};
