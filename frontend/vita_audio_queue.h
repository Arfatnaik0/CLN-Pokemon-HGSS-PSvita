#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>

// Measured in interleaved stereo frames at 48 kHz. SDL serializes the callback
// with producer operations protected by SDL_LockAudioDevice.
class VitaAudioQueue
{
public:
    static constexpr int Target = 7680;
    static constexpr int Prime = 6144;
    static constexpr int Capacity = 16384;

    int Queued() const { return size; }
    bool Playing() const { return playing; }
    bool Recovering() const { return recoverySamples > 0; }
    int TargetFrames() const { return Target + (Recovering() ? 2048 : 0); }
    // Spend the buffered audio on isolated long frames before stretching a
    // song. Resume queue correction below the startup reserve or during recovery.
    double Slowdown(double frameRatio) const
    {
        if (!playing && !Recovering()) return 1.0;
        if (!Recovering() && size >= Prime) return 1.0;
        return std::max(1.0, frameRatio) *
            (1.0 + 0.5 * (TargetFrames() - size) / TargetFrames());
    }
    unsigned Underruns() const { return underruns; }

    void Reset()
    {
        read = size = attack = release = recoverySamples = 0;
        last[0] = last[1] = 0;
        playing = false;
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
        if (!playing && !release && size >= Prime)
        {
            playing = true;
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
            // Refill promptly after a stall and keep a little extra headroom
            // for transitions close together. Count actual playback samples.
            recoverySamples = 48000 * 3;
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
};
