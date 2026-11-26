#pragma once

#include "vita_platform.h"
#include "vita_diag.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <utility>
#include <psp2/kernel/error.h>
#include <psp2/kernel/threadmgr.h>

// A work semaphore queues exactly one frame. A separate, persistent completion
// flag supports repeated Wait/WaitFor calls without consuming another thread's wake.
class EmuThread
{
public:
    ~EmuThread() { Stop(); }

    bool Start(std::function<void()> job)
    {
        if (Running) return true;
        WorkReady = sceKernelCreateSema("hg-emu-work", 0, 0, 1, nullptr);
        FrameDone = sceKernelCreateEventFlag("hg-emu-done", SCE_EVENT_WAITMULTIPLE, 1, nullptr);
        if (WorkReady < 0 || FrameDone < 0)
        {
            ReleaseSignals();
            return false;
        }
        Job = std::move(job);
        Quit.store(false, std::memory_order_relaxed);
        Completed.store(true, std::memory_order_relaxed);
        if (!VitaPlatform::StartThread(Entry, this))
        {
            ReleaseSignals();
            return false;
        }
        Running = true;
        return true;
    }

    void Kick()
    {
        Check("clear completion", sceKernelClearEventFlag(FrameDone, ~1u));
        Completed.store(false, std::memory_order_relaxed);
        WorkGeneration.fetch_add(1, std::memory_order_release);
        VitaDiag::pipelineKicks.fetch_add(1, std::memory_order_relaxed);
        Check("queue work", sceKernelSignalSema(WorkReady, 1));
    }

    void Wait()
    {
        unsigned bits = 0;
        Check("wait completion", sceKernelWaitEventFlag(FrameDone, 1, SCE_EVENT_WAITAND, &bits, nullptr));
        Completed.load(std::memory_order_acquire);
    }

    bool WaitFor(double seconds)
    {
        unsigned bits = 0;
        int result;
        if (seconds <= 0)
            result = sceKernelPollEventFlag(FrameDone, 1, SCE_EVENT_WAITAND, &bits);
        else
        {
            SceUInt timeout = static_cast<SceUInt>(std::clamp(seconds * 1000000.0, 1.0, double(UINT_MAX)));
            result = sceKernelWaitEventFlag(FrameDone, 1, SCE_EVENT_WAITAND, &bits, &timeout);
        }
        if (static_cast<unsigned>(result) == SCE_KERNEL_ERROR_WAIT_TIMEOUT ||
            static_cast<unsigned>(result) == SCE_KERNEL_ERROR_EVF_COND)
            return false;
        Check("timed completion", result);
        return Completed.load(std::memory_order_acquire);
    }

    template <typename F> void WaitServicing(F service)
    {
        while (!WaitFor(0.00025)) service();
    }

    void Stop()
    {
        if (!Running) return;
        Wait();
        Quit.store(true, std::memory_order_release);
        Check("stop", sceKernelSignalSema(WorkReady, 1));
        VitaPlatform::JoinThread();
        ReleaseSignals();
        Running = false;
    }

    bool IsRunning() const { return Running; }

private:
    static void Check(const char* operation, int result)
    {
        if (result >= 0) return;
        fprintf(stderr, "[vita] emulation pipeline %s failed: %08x\n", operation, static_cast<unsigned>(result));
        std::abort();
    }

    void ReleaseSignals()
    {
        if (WorkReady >= 0) sceKernelDeleteSema(WorkReady);
        if (FrameDone >= 0) sceKernelDeleteEventFlag(FrameDone);
        WorkReady = FrameDone = -1;
    }

    static void Entry(void* self) { static_cast<EmuThread*>(self)->Loop(); }

    void Loop()
    {
        for (;;)
        {
            VitaDiag::pipelinePhase.store(1, std::memory_order_relaxed);
            Check("wait work", sceKernelWaitSema(WorkReady, 1, nullptr));
            if (Quit.load(std::memory_order_acquire)) return;
            WorkGeneration.load(std::memory_order_acquire);
            VitaDiag::pipelinePhase.store(2, std::memory_order_relaxed);
            Job();
            Completed.store(true, std::memory_order_release);
            VitaDiag::pipelineCompletions.fetch_add(1, std::memory_order_relaxed);
            VitaDiag::pipelinePhase.store(3, std::memory_order_relaxed);
            Check("complete frame", sceKernelSetEventFlag(FrameDone, 1));
        }
    }

    std::function<void()> Job;
    SceUID WorkReady = -1, FrameDone = -1;
    std::atomic<bool> Quit{false}, Completed{true};
    std::atomic<unsigned> WorkGeneration{0};
    bool Running = false;
};
