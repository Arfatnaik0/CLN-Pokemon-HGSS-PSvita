#pragma once
// Keeps the sound continuous when the emulation runs slower than a DS (Black 2 on a Switch
// without the JIT): the samples of each frame are stretched to the time the frame really
// took, at their own pitch, instead of running out between frames (which crackles and
// stutters). The method is WSOLA: the output is made of overlapping pieces of the input,
// each taken from near where it ideally belongs, at the offset where it best continues the
// piece before it, and cross-faded with it.
//
// At full speed nothing is stretched: the samples pass through as they are, with no added
// delay. Stretching starts when the frames take clearly longer than a DS frame and ends,
// seamlessly, once they no longer do.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#if defined(__vita__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

class AudioStretch
{
public:
    AudioStretch()
    {
        for (int i = 0; i < W; i++) Win[i] = 0.5f - 0.5f * std::cos(2.0f * 3.14159265f * i / W);
    }

    // in: n stereo samples (interleaved, 16-bit). slowdown: how much longer than a DS frame
    // the frames are taking (1 at full speed), with the queue correction already in it.
    // The result is appended to out.
    void Process(const int16_t* in, int n, double slowdown, std::vector<int16_t>& out)
    {
        if (!Active)
        {
            if (slowdown < StartAt)
            {
                // Keep the last H stereo samples so activating WSOLA on a sudden dip
                // starts emitting stretched audio immediately without swallowing 2 frames.
                if (n >= H)
                {
                    std::copy_n(in + (n - H) * 2, H * 2, Tail);
                    TailLen = H;
                }
                else if (n > 0)
                {
                    const int keep = std::min(TailLen, H - n);
                    if (keep > 0 && TailLen > keep)
                        std::copy_n(Tail + (TailLen - keep) * 2, keep * 2, Tail);
                    std::copy_n(in, n * 2, Tail + keep * 2);
                    TailLen = keep + n;
                }
                out.insert(out.end(), in, in + n * 2);
                return;
            }
            // Start: seed with the passthrough tail so WSOLA continues seamlessly.
            Active = true;
            Buf.clear();
            if (TailLen > 0)
                Buf.insert(Buf.end(), Tail, Tail + TailLen * 2);
            Prev = TailLen - H;
            Pos = (double)TailLen;
            CalmFrames = 0;
            SilentSamples = 0;
        }
        const bool chunkSilent = std::all_of(in, in + n * 2, [](int16_t v) { return v == 0; });
        SilentSamples = chunkSilent ? std::min(SilentSamples, Samples()) + n : 0;
        Buf.insert(Buf.end(), in, in + n * 2);
        const double ratio = std::min(std::max(slowdown, 1.0), 4.5);
        CalmFrames = slowdown < StopAt ? CalmFrames + 1 : 0;
        Run(ratio, out);
        if (CalmFrames >= 30)
        {
            // Back to full speed for half a second: the rest of the input as it is, then
            // straight through again. (After the last piece the input continues at Prev + H.)
            const int from = Prev + H;
            if (from >= 0 && from * 2 < (int)Buf.size()) out.insert(out.end(), Buf.begin() + from * 2, Buf.end());
            Buf.clear();
            Active = false;
            SilentSamples = 0;
        }
    }

    // A speed/timeline change must not carry pieces of the previous stream into the new one.
    void Reset()
    {
        Buf.clear();
        Prev = 0;
        Pos = 0;
        Active = false;
        CalmFrames = 0;
        SilentSamples = 0;
        TailLen = 0;
    }

    bool Stretching() const { return Active; }

private:
    static constexpr int W = 1024;       // piece length (21 ms at 48 kHz)
    static constexpr int H = W / 2;      // output step: pieces overlap by half
    static constexpr int D = 384;        // how far a piece may move from its ideal place
    static constexpr double StartAt = 1.08, StopAt = 1.03;

    float Win[W];
    std::vector<int16_t> Buf; // input not used up yet (stereo, interleaved)
    int Prev = 0;             // where the last piece started, in Buf
    double Pos = 0;           // where the next piece ideally starts, in Buf
    bool Active = false;
    int CalmFrames = 0;
    int SilentSamples = 0;
    int16_t Tail[H * 2] = {};
    int TailLen = 0;

    int Samples() const { return (int)Buf.size() / 2; }
    float Mono(int i) const { return (float)Buf[i * 2] + (float)Buf[i * 2 + 1]; }

    void Run(double ratio, std::vector<int16_t>& out)
    {
        for (;;)
        {
            const int ideal = (int)std::lround(Pos);
            // Everything a step can look at must be there: the candidates and the rest of
            // the previous piece.
            if (ideal + D + W > Samples() || Prev + W > Samples()) break;
            if (SilentSamples >= Samples())
            {
                out.resize(out.size() + H * 2, 0);
                Prev = ideal;
                Pos += H / ratio;
                const int keep = std::min(Prev, (int)std::lround(Pos) - D) - 1;
                if (keep > 4096)
                {
                    Buf.erase(Buf.begin(), Buf.begin() + keep * 2);
                    Prev -= keep;
                    Pos -= keep;
                }
                continue;
            }
            const int next = Prev + H; // where the previous piece's sound naturally goes on
            const int best = Search(next, std::max(0, ideal - D), ideal + D);
            const size_t base = out.size();
            out.resize(base + H * 2);
            int16_t* dst = out.data() + base;
            const int16_t* srcB = &Buf[best * 2];
            if (best == next)
                std::copy_n(srcB, H * 2, dst);
            else if (next >= 0)
            {
                const int16_t* srcA = &Buf[next * 2];
                for (int i = 0; i < H; i++)
                {
                    const float wa = Win[H + i], wb = Win[i];
                    const float v0 = srcA[i * 2] * wa + srcB[i * 2] * wb;
                    const float v1 = srcA[i * 2 + 1] * wa + srcB[i * 2 + 1] * wb;
                    const int s0 = (int)(v0 + (v0 >= 0.0f ? 0.5f : -0.5f));
                    const int s1 = (int)(v1 + (v1 >= 0.0f ? 0.5f : -0.5f));
                    dst[i * 2] = (int16_t)(s0 < -32768 ? -32768 : (s0 > 32767 ? 32767 : s0));
                    dst[i * 2 + 1] = (int16_t)(s1 < -32768 ? -32768 : (s1 > 32767 ? 32767 : s1));
                }
            }
            else
            {
                for (int i = 0; i < H; i++)
                {
                    const float wa = Win[H + i], wb = Win[i];
                    const int ni = next + i;
                    const float a0 = ni >= 0 ? (float)Buf[ni * 2] : 0.0f;
                    const float a1 = ni >= 0 ? (float)Buf[ni * 2 + 1] : 0.0f;
                    const float v0 = a0 * wa + srcB[i * 2] * wb;
                    const float v1 = a1 * wa + srcB[i * 2 + 1] * wb;
                    const int s0 = (int)(v0 + (v0 >= 0.0f ? 0.5f : -0.5f));
                    const int s1 = (int)(v1 + (v1 >= 0.0f ? 0.5f : -0.5f));
                    dst[i * 2] = (int16_t)(s0 < -32768 ? -32768 : (s0 > 32767 ? 32767 : s0));
                    dst[i * 2 + 1] = (int16_t)(s1 < -32768 ? -32768 : (s1 > 32767 ? 32767 : s1));
                }
            }
            Prev = best;
            Pos += H / ratio;
            // Drop the input no later step can reach.
            const int keep = std::min(Prev, (int)std::lround(Pos) - D) - 1;
            if (keep > 4096)
            {
                Buf.erase(Buf.begin(), Buf.begin() + keep * 2);
                Prev -= keep;
                Pos -= keep;
            }
        }
    }

    // The start in [lo, hi] whose first H samples are most like the samples at `next` (the
    // natural continuation), by normalised correlation of the two channels summed: first
    // every 6th start on every 8th sample, then the starts around the best one on every
    // 2nd sample. The natural continuation itself wins unless something is clearly
    // better: at full speed that reproduces the input exactly.
    int Search(int next, int lo, int hi) const
    {
        if (next < 0) return lo <= 0 && 0 <= hi ? 0 : lo;
        if (next >= lo && next <= hi) return next; // exact match at zero offset
        float ref[H / 2];
        float re = 1e-3f, reStep8 = 1e-3f;
        for (int i = 0; i < H / 2; i++)
        {
            const float r = Mono(next + i * 2);
            ref[i] = r;
            re += r * r;
            if (i % 4 == 0) reStep8 += r * r;
        }
        // Silence fast-path: any candidate yields silence anyway
        if (re <= 16.0f)
            return next >= lo && next <= hi ? next : lo;
        auto score = [&](int p, int step, float refEnergy) {
            float c = 0, e = 1e-3f;
            const int stride = step / 2;
            const int16_t* bp = &Buf[p * 2];
#if defined(__vita__) && defined(__ARM_NEON)
            if (stride == 1)
            {
                float32x4_t dots = vdupq_n_f32(0), energies = vdupq_n_f32(0);
                for (int i = 0; i < H / 2; i += 4)
                {
                    const int16x4x4_t q = vld4_s16(bp + i * 4);
                    const float32x4_t v = vcvtq_f32_s32(vaddl_s16(q.val[0], q.val[1]));
                    dots = vmlaq_f32(dots, v, vld1q_f32(ref + i));
                    energies = vmlaq_f32(energies, v, v);
                }
                const float32x2_t dp = vadd_f32(vget_low_f32(dots), vget_high_f32(dots));
                const float32x2_t ep = vadd_f32(vget_low_f32(energies), vget_high_f32(energies));
                c = vget_lane_f32(vpadd_f32(dp, dp), 0);
                e = vget_lane_f32(vpadd_f32(ep, ep), 0) + 1e-3f;
                return (c * std::abs(c)) / (e * refEnergy);
            }
#endif
            for (int i = 0; i < H / 2; i += stride)
            {
                const int off = i * 4;
                const float v = (float)bp[off] + (float)bp[off + 1];
                const float r = ref[i];
                c += v * r;
                e += v * v;
            }
            return (c * std::abs(c)) / (e * refEnergy);
        };
        int coarse = lo;
        float coarseScore = -2;
#if defined(__vita__) && defined(__ARM_NEON)
        // Coarse offsets are all even relative to lo. Group the four possible
        // offsets modulo eight to turn the search into contiguous NEON loads.
        float coarseRef[H / 8];
        for (int i = 0; i < H / 8; ++i) coarseRef[i] = ref[i * 4];
        float candidates[4][(2 * D + H) / 8];
        const int candidateLength = (hi - lo + H + 7) / 8;
        for (int phase = 0; phase < 4; ++phase)
            for (int i = 0; i < candidateLength; ++i)
                candidates[phase][i] = Mono(lo + phase * 2 + i * 8);
#endif
        for (int p = lo; p <= hi; p += 6)
        {
#if defined(__vita__) && defined(__ARM_NEON)
            const int offset = p - lo;
            const float* candidate = candidates[(offset % 8) / 2] + offset / 8;
            float32x4_t dots = vdupq_n_f32(0), energies = vdupq_n_f32(0);
            for (int i = 0; i < H / 8; i += 4)
            {
                const float32x4_t values = vld1q_f32(candidate + i);
                dots = vmlaq_f32(dots, values, vld1q_f32(coarseRef + i));
                energies = vmlaq_f32(energies, values, values);
            }
            const float32x2_t dotPairs = vadd_f32(vget_low_f32(dots), vget_high_f32(dots));
            const float32x2_t energyPairs = vadd_f32(vget_low_f32(energies), vget_high_f32(energies));
            const float dot = vget_lane_f32(vpadd_f32(dotPairs, dotPairs), 0);
            const float energy = vget_lane_f32(vpadd_f32(energyPairs, energyPairs), 0) + 1e-3f;
            const float sc = (dot * std::abs(dot)) / (energy * reStep8);
#else
            const float sc = score(p, 8, reStep8);
#endif
            if (sc > coarseScore)
            {
                coarseScore = sc;
                coarse = p;
            }
        }
        int best = next >= lo && next <= hi ? next : coarse;
        float bestScore = score(best, 2, re) + 0.02f;
        for (int p = std::max(lo, coarse - 4); p <= std::min(hi, coarse + 4); p++)
        {
            const float sc = score(p, 2, re);
            if (sc > bestScore)
            {
                bestScore = sc;
                best = p;
            }
        }
        return best;
    }
};

// Queue feedback must also be able to START stretching. Applying it only once stretching
// is active leaves a full-speed stream unable to recover from a short or empty queue.
inline double AudioQueueSlowdown(double frameSlowdown, int queuedSamples, double target = 4800.0)
{
    return frameSlowdown * (1.0 + 0.5 * (target - std::max(0, queuedSamples)) / target);
}
