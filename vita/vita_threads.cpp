// Modified 2026-11-28 for battle worker scheduling.
// PS Vita multi-core thread creation and CPU affinity scheduler.
#ifdef __vita__
#include "vita_platform.h"
#include "vita_diag.h"

#include <atomic>
#include <cstdio>
#include <pthread.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr.h>

namespace
{
struct EmuTrampolineArg
{
    void (*fn)(void*);
    void* user;
};

bool g_emuStarted = false;
pthread_t g_emuThread = {};
EmuTrampolineArg g_emuArg = {};
pthread_t g_watchThread = {};
std::atomic<bool> g_watchRunning{false};
std::atomic<SceUID> g_emuId{-1}, g_mainId{-1};
std::atomic<bool> g_hasCore3{false};
std::atomic<int> g_probeCpu{-1};

int core3_probe_entry(SceSize, void*)
{
    g_probeCpu.store(sceKernelGetCpuId(), std::memory_order_release);
    return 0;
}

void configure_thread(const char* name, SceUID thread, int mask, int priority)
{
    const int maskResult = sceKernelChangeThreadCpuAffinityMask(thread, mask);
    const int priorityResult = priority ? sceKernelChangeThreadPriority(thread, priority) : 0;
    SceKernelThreadInfo info{};
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(thread, &info) == 0)
        fprintf(stderr, "[vita] %s thread mask=0x%x core=%d prio=%d (requested mask=0x%x, affinity=0x%08x, priority=0x%08x)\n",
                name, (unsigned)info.currentCpuAffinityMask, info.currentCpuId, info.currentPriority,
                (unsigned)mask, (unsigned)maskResult, (unsigned)priorityResult);
    else
        fprintf(stderr, "[vita] %s thread requested mask=0x%x (affinity=0x%08x, priority=0x%08x)\n",
                name, (unsigned)mask, (unsigned)maskResult, (unsigned)priorityResult);
}

void* watch_thread_entry(void*)
{
    const SceUID self = sceKernelGetThreadId();
    const int watchMask = g_hasCore3.load(std::memory_order_relaxed)
        ? (SCE_KERNEL_CPU_MASK_USER_2 | SCE_KERNEL_CPU_MASK_SYSTEM)
        : (SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2);
    sceKernelChangeThreadCpuAffinityMask(self, watchMask);
    sceKernelChangeThreadPriority(self, 144);
    uint32_t previous = 0;
    unsigned unchanged = 0;
    bool observedProgress = false;
    while (g_watchRunning.load(std::memory_order_relaxed))
    {
        sceKernelDelayThread(1000000);
        const uint32_t progress = VitaDiag::progress.load(std::memory_order_relaxed);
        observedProgress |= progress != 0;
        if (!observedProgress || progress != previous || VitaDiag::paused.load(std::memory_order_relaxed) != 0)
            unchanged = 0;
        else if (++unchanged == 3 || (unchanged > 3 && unchanged % 5 == 0))
        {
            SceKernelThreadInfo emu{}, main{}, render{};
            emu.size = sizeof(emu); main.size = sizeof(main); render.size = sizeof(render);
            const int er = sceKernelGetThreadInfo(g_emuId.load(std::memory_order_relaxed), &emu);
            const int mr = sceKernelGetThreadInfo(g_mainId.load(std::memory_order_relaxed), &main);
            const int rr = sceKernelGetThreadInfo((SceUID)VitaDiag::renderThread.load(std::memory_order_relaxed), &render);
            fprintf(stderr, "[vita-hang] active=%u frame=%u stage=%u event=%u detail=%u pc=%08x progress=%u emu=%x/%x/%x(%x) main=%x/%x/%x(%x) render=%x/%x/%x(%x)\n",
                VitaDiag::active.load(), VitaDiag::frame.load(), VitaDiag::stage.load(), VitaDiag::event.load(), VitaDiag::detail.load(), VitaDiag::pc.load(), progress,
                emu.status, emu.waitType, emu.waitId, er, main.status, main.waitType, main.waitId, mr,
                render.status, render.waitType, render.waitId, rr);
            fprintf(stderr, "[vita-hang] wide remaining=%u", VitaDiag::wideRemaining.load());
            for (int i = 0; i < 4; ++i)
            {
                SceKernelThreadInfo info{}; info.size = sizeof(info);
                const SceUID id = (SceUID)VitaDiag::wideThread[i].load();
                const int rc = id ? sceKernelGetThreadInfo(id, &info) : -1;
                fprintf(stderr, " worker%d=%x:%u/%x/%x/%x(%x)", i, (unsigned)id,
                    VitaDiag::wideState[i].load(), info.status, info.waitType, (unsigned)info.waitId, (unsigned)rc);
            }
            fprintf(stderr, "\n");
            fprintf(stderr, "[vita-hang] pipeline kicks=%u completions=%u workerPhase=%u\n",
                VitaDiag::pipelineKicks.load(), VitaDiag::pipelineCompletions.load(), VitaDiag::pipelinePhase.load());
            fflush(stderr);
        }
        previous = progress;
    }
    return nullptr;
}

void* emu_thread_entry(void*)
{
    // Pin ARM9 C++ game loop to Core 0 while retaining full VitaSDK pthread TLS.
    // Note: VitaSDK pthread_create starts threads at priority 191 (lowest); set explicit priority 96.
    const SceUID self = sceKernelGetThreadId();
    g_emuId = self;
    configure_thread("ARM9", self, SCE_KERNEL_CPU_MASK_USER_0, 96);
    if (g_emuArg.fn) g_emuArg.fn(g_emuArg.user);
    return nullptr;
}
} // namespace

namespace VitaPlatform
{
bool StartThread(void (*entry)(void*), void* arg)
{
    if (g_emuStarted) return true;
    g_emuArg.fn = entry;
    g_emuArg.user = arg;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);

    const int rc = pthread_create(&g_emuThread, &attr, emu_thread_entry, nullptr);
    pthread_attr_destroy(&attr);
    if (rc != 0)
    {
        fprintf(stderr, "[vita] pthread_create(hgss_arm9_emu) failed: %d\n", rc);
        return false;
    }
    g_emuStarted = true;
    g_watchRunning.store(true, std::memory_order_relaxed);
    if (pthread_create(&g_watchThread, nullptr, watch_thread_entry, nullptr) != 0)
    {
        g_watchRunning.store(false, std::memory_order_relaxed);
        fprintf(stderr, "[vita] failed to start hang watchdog\n");
    }
    return true;
}

void JoinThread()
{
    if (!g_emuStarted) return;
    pthread_join(g_emuThread, nullptr);
    if (g_watchRunning.exchange(false, std::memory_order_relaxed)) pthread_join(g_watchThread, nullptr);
    g_emuStarted = false;
}

bool ProbeCore3()
{
    g_probeCpu.store(-1, std::memory_order_relaxed);
    const SceUID thid = sceKernelCreateThread(
        "hgss_core3_probe", core3_probe_entry, 128, 0x2000, 0,
        SCE_KERNEL_CPU_MASK_SYSTEM, nullptr);
    bool ok = false;
    if (thid >= 0)
    {
        if (sceKernelStartThread(thid, 0, nullptr) == 0)
        {
            SceUInt timeoutUs = 20000;
            int stat = 0;
            const int wrc = sceKernelWaitThreadEnd(thid, &stat, &timeoutUs);
            if (wrc == 0 && g_probeCpu.load(std::memory_order_acquire) == 3)
                ok = true;
        }
        sceKernelDeleteThread(thid);
    }
    g_hasCore3.store(ok, std::memory_order_release);
    fprintf(stderr, "[vita] Core 3 (0x%x) probe: %s (cpu=%d thid=0x%x)\n",
            (unsigned)SCE_KERNEL_CPU_MASK_SYSTEM, ok ? "UNLOCKED" : "unavailable",
            g_probeCpu.load(std::memory_order_relaxed), (unsigned)thid);
    return ok;
}

bool HasCore3()
{
    return g_hasCore3.load(std::memory_order_acquire);
}

void MoveMainThread()
{
    // Keep SDL2/GXM UI main thread off Core 0 so ARM9 execution has zero contention.
    // Run at priority 100 (above SPU=112, 3D w2=124, wide raster=128) so the UI thread
    // wakes up immediately when emuThread signals FrameDone instead of starving behind
    // wide raster workers; it sleeps in emuThread.Wait() most of each frame, yielding Core 2.
    const SceUID self = sceKernelGetThreadId();
    g_mainId = self;
    configure_thread("UI", self, SCE_KERNEL_CPU_MASK_USER_2, 100);
}

void PinHelperThread(int role)
{
    const SceUID self = sceKernelGetThreadId();
    const bool c3 = HasCore3();
    const int workerMask = SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2 |
        (c3 ? SCE_KERNEL_CPU_MASK_SYSTEM : 0);

    if (role == 0)
    {
        VitaDiag::renderThread.store((uint32_t)self, std::memory_order_relaxed);
        // Primary DS 3D GX rasterizer runs on Core 1 at priority 89 (above 2D B=90, 3D geom=91,
        // wide lists=92; below SPU=86). Completely idle in overworld (ws=1), and prevents
        // 56-90 ms Core 1 preemption starvation whenever SoftRenderer is active (battle swirls,
        // transitions, or first Title frame).
        configure_thread("3D", self, SCE_KERNEL_CPU_MASK_USER_1, 89);
        return;
    }
    if (role == 4)
    {
        // Secondary DS 3D strip worker runs on unlocked Core 3 at priority 89 (above 2D A=90,
        // which blocks inside SoftRenderer::GetLine() waiting for 3D scanlines anyway).
        const int mask = c3 ? SCE_KERNEL_CPU_MASK_SYSTEM : (SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2);
        configure_thread("3D w1", self, mask, 89);
        return;
    }
    if (role == 8)
    {
        // 3rd DS 3D strip worker on Core 2 at priority 108 (below UI prio 100) so it never
        // preempts BattleWide / GpuCompositor / emuThread.Wait wakeup on Core 2, while still
        // running freely on Core 2 whenever UI sleeps waiting for the next frame.
        configure_thread("3D w2", self, SCE_KERNEL_CPU_MASK_USER_2, 108);
        return;
    }
    if (role == 9)
    {
        // Pass 37: Keep BattleWide STRICTLY OFF Core 2 (Core 1 | Core 3 when Core 3 is unlocked)
        // at prio 93 — below 3D geom=87, 3D=89, 2D A/B=90, and wide lists=91 so it never preempts
        // 2D/3D workers, and off Core 2 so UI compose (prio 100) is 100% uncontended!
        const int mask = SCE_KERNEL_CPU_MASK_USER_1 | (c3 ? SCE_KERNEL_CPU_MASK_SYSTEM : SCE_KERNEL_CPU_MASK_USER_2);
        configure_thread("battle wide", self, mask, 93);
        return;
    }
    if (role == 5)
    {
        // Async SPU decode/mix/blip worker (~0.8 ms/frame): run at high priority (86) across
        // worker cores 1|2|3 (never Core 0) so UI/3D/BattleWide never starve SPU::EndFrame().
        configure_thread("SPU", self, workerMask, 86);
        return;
    }
    if (role == 6)
    {
        // Async 2D Engine A worker on Core 3 (fallback Cores 1|2), above 3D w1 (96) so
        // FinishFrame/PpuJoinEngine on Core 0 never stalls waiting behind 3D rasterization.
        const int mask = c3 ? SCE_KERNEL_CPU_MASK_SYSTEM : (SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2);
        configure_thread("2D A", self, mask, 90);
        return;
    }
    if (role == 7)
    {
        // Async 2D Engine B worker on Core 1 | Core 3 (fallback Core 1 | Core 2), above 3D (96).
        const int mask = SCE_KERNEL_CPU_MASK_USER_1 | (c3 ? SCE_KERNEL_CPU_MASK_SYSTEM : SCE_KERNEL_CPU_MASK_USER_2);
        configure_thread("2D B", self, mask, 90);
        return;
    }
    if (role == -3)
    {
        // Pass 36: Async GPU3D geometry worker on Core 1 ONLY at prio 87 (above 3D=89, 2D B=90,
        // wide lists=91, battle wide=94; below only SPU=86) — guarantees Core 0 ARM9 SyncAsyncGeom
        // never stalls behind lower-priority work on Core 1 (fixes Goldenrod 49->60 FPS!).
        configure_thread("3D geom", self, SCE_KERNEL_CPU_MASK_USER_1, 87);
        return;
    }
    if (role == -1)
    {
        // Pass 36: Pin wide lists + direct BuildSceneFromRaw strictly to Core 3 (when unlocked)
        // at prio 91 (below 2D A=90, never touching Core 1 where 3D geom runs uncontended).
        VitaDiag::wideThread[3].store((uint32_t)self, std::memory_order_relaxed);
        const int mask = c3 ? SCE_KERNEL_CPU_MASK_SYSTEM : SCE_KERNEL_CPU_MASK_USER_1;
        configure_thread("wide lists", self, mask, 91);
        return;
    }

    if (role > 0 && role <= 3)
        VitaDiag::wideThread[role - 1].store((uint32_t)self, std::memory_order_relaxed);
    // Widescreen raster workers stay strictly off Core 0 (never touch 0x10000),
    // prioritized above UI thread (160) so wide frames finish without starving.
    configure_thread("wide raster", self, workerMask, 128);
}
} // namespace VitaPlatform
#endif
