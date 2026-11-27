// SPDX-License-Identifier: GPL-3.0-or-later
// Modified 2026 for PS Vita port (adapted from Grarak/DSVita, GPLv3).
/*
    HLE ARM7 + Nitro Sound Driver for DS titles (adapted from Grarak/DSVita GPLv3).
    Eliminates ARM7TDMI interpreter overhead while preserving cycle-accurate
    melonDS SPU hardware mixing, RTC, Touch, Flash Save IO, Firmware, and IPC.
*/
#ifndef ARM7HLE_H
#define ARM7HLE_H

#include "types.h"
#include <array>
#include <deque>
#include <cstdint>

namespace melonDS
{
class NDS;
class Savestate;

enum class IpcFifoTag : u8
{
    Ex = 0,
    User0 = 1,
    User1 = 2,
    System = 3,
    Nvram = 4,
    Rtc = 5,
    Touchpanel = 6,
    Sound = 7,
    PowerManager = 8,
    Mic = 9,
    WirelessManager = 10,
    Filesystem = 11,
    Os = 12,
    Cartridge = 13,
    Card = 14,
    ControlDrivingWirelessLib = 15,
    CartridgeEx = 16,
    Max = 32
};

class ARM7HLE
{
public:
    explicit ARM7HLE(NDS& nds);
    ~ARM7HLE();

    void Reset();
    void DoSavestate(Savestate* file);

    void OnIPCSync();
    void OnIPCRecv();
    void OnScanline(u16 vcount);
    void OnFrame();

    u32 NextTouchScanline(u32 afterVCount, u32 limit) const noexcept
    {
        u32 best = limit;
        if (!TsNumSamples) return best;
        for (u16 i = 0; i < TsNumSamples && i < 4; i++)
        {
            const u32 p = TsSamplePos[i];
            if (p > afterVCount && p < best) best = p;
        }
        return best;
    }

    void OnSoundCmdEvent(u32 param);
    void OnSoundAlarmEvent(u32 param);
    void OnWifiScanEvent(u32 param);
    void OnMicSampleEvent(u32 param);

private:
    NDS& NDSHost;

    // Fast MainRAM / fallback ARM7 memory accessors
    u8 Read8(u32 addr) const;
    u16 Read16(u32 addr) const;
    u32 Read32(u32 addr) const;
    void Write8(u32 addr, u8 val);
    void Write16(u32 addr, u16 val);
    void Write32(u32 addr, u32 val);

    void SendIPCSync(u8 val);
    void SendIPCFifo(IpcFifoTag tag, u32 data, bool err = false);

    // Subsystems
    // Firmware NVRAM HLE
    std::array<u16, 16> FirmwareData {};
    void FirmwareIPCRecv(u32 data);

    // RTC HLE
    void RtcIPCRecv(u32 data);

    // Touchscreen HLE
    s32 TsStatus = 0;
    std::array<u16, 16> TsData {};
    u16 TsNumSamples = 0;
    std::array<u16, 4> TsSamplePos {};
    void TsSample();
    void TsIPCRecv(u32 data);

    // PowerManager HLE
    std::array<u16, 16> PmData {};
    void PmIPCRecv(u32 data);

    // Cart Save HLE
    u32 CartCmd = 0;
    u32 CartDataPos = 0;
    u32 CartBuffer = 0;
    void CartIPCRecv(u32 data);

    // Mic HLE
    std::array<u16, 16> MicData {};
    u8 MicSampleFlags = 0;
    u32 MicSampleBuf = 0;
    u32 MicSampleSize = 0;
    u32 MicSampleMaxCount = 0;
    u32 MicSampleCount = 0;
    void MicIPCRecv(u32 data);

    // Wireless Manager Stub HLE
    u32 WmMsgPtr = 0;
    u32 WmStatusPtr = 0;
    u32 WmFifo7to9Ptr = 0;
    u16 WmScanChannel = 0;
    void WmReply(u16 apiId, u16 status);
    void WmIPCRecv(u32 data);

    // Sound / Nitro Sound Driver HLE
    struct NitroChannel
    {
        u8 id = 0;
        u8 typ = 0;
        u8 volRampPhase = 0;
        u8 statusFlags = 0; // bit0:active, 1:start, 2:auto_sweep, 3:sync_start, 4:sync_stop, 5:sync_timer, 6:sync_volume, 7:sync_pan
        u8 panBase1 = 127;
        u8 freqBase1 = 60;
        s16 volBase1 = 0;
        u8 freqBase2 = 60;
        u8 volBase2 = 127;
        s8 panBase2 = 0;
        s8 panBase3 = 0;
        s16 volBase3 = 0;
        s16 freqBase3 = 0;
        s32 baseVolume = -92544;
        s32 freqRampPos = 0;
        s32 freqRampLen = 0;
        u8 attackRate = 0;
        u8 sustainRate = 127;
        u16 decayRate = 0;
        u16 releaseRate = 0;
        u8 priority = 0;
        u8 pan = 64;
        u8 volume = 127;
        u8 volumeDiv = 0;
        u16 frequency = 0;
        u8 modType = 0;
        u8 modSpeed = 16;
        u8 modDepth = 0;
        u8 modRange = 1;
        u16 modDelay = 0;
        u16 modCount1 = 0;
        u16 modCount2 = 0;
        s16 freqRampTarget = 0;
        s32 noteLength = 0;
        u8 dataFormat = 0;
        u8 repeat = 0;
        u16 sampleRate = 0;
        u16 swavFrequency = 0;
        u16 loopPos = 0;
        u32 length = 0;
        u32 dataAddrDutyCycle = 0;
        s16 linkedTrack = -1;
        s16 next = -1;
    };

    struct NitroSequence
    {
        u8 statusFlags = 0; // bit0:active, 1:prepared, 2:paused
        u8 id = 0;
        u8 prio = 64;
        u8 volume = 127;
        s16 seqUnk06 = 0;
        std::array<u8, 16> tracks {};
        u16 tempo = 0x78;
        u16 tempoRatio = 0x100;
        u16 tickCounter = 240;
        u32 sbnkAddr = 0;
    };

    struct NitroTrack
    {
        u8 statusFlags = 0; // bit0:active, 1:note_wait, 2:muted, 3:tie, 4:note_finish_wait, 5:portamento, 6:cmp, 7:channel_mask
        u8 trackUnk01 = 127;
        u16 instrIndex = 0;
        u8 volume = 127;
        u8 expression = 127;
        s8 pitchBend = 0;
        u8 pitchBendRange = 2;
        s8 pan = 0;
        s8 trackUnk09 = 0;
        s16 trackUnk0a = 0;
        s16 frequency = 0;
        u8 attackRate = 255;
        u8 decayRate = 255;
        u8 sustainRate = 255;
        u8 releaseRate = 255;
        u8 priority = 64;
        s8 transpose = 0;
        u8 trackUnk14 = 60;
        u8 portamentoTime = 0;
        s16 sweepPitch = 0;
        u8 modType = 0;
        u8 modSpeed = 16;
        u8 modDepth = 0;
        u8 modRange = 1;
        u16 modDelay = 0;
        u16 channelMask = 0xFFFF;
        s32 restCounter = 0;
        u32 noteBuffer = 0;
        u32 curNoteAddr = 0;
        std::array<u32, 3> loopAddr {};
        std::array<u8, 3> loopCount {};
        u8 loopLevel = 0;
        s16 chanList = -1;

        void Init();
    };

    struct NitroAlarm
    {
        bool active = false;
        u8 id = 0;
        u32 delay = 0;
        u32 repeat = 0;
        u64 nextDue = 0;
    };

    s8 SndEngine = -1;
    std::deque<u32> SndCmdQueue;
    u32 SndCounter = 0;
    std::array<NitroChannel, 16> SndChannels {};
    std::array<NitroSequence, 16> SndSequences {};
    std::array<NitroTrack, 32> SndTracks {};
    std::array<NitroAlarm, 8> SndAlarms {};
    std::array<u8, 16> SndChanVol {};
    std::array<u8, 16> SndChanPan {};
    s32 SndMasterPan = -1;
    s32 SndSurroundDecay = 0;
    u32 SndSharedMem = 0;
    u16 SndLockedMask = 0;
    u16 SndWeakLockedMask = 0;
    u32 SndCmdOffset = 0xFFFFFFFFu;
    bool SndCmdTranslate = false;

    void SoundIPCRecv(u32 data);
    void NitroReset();
    void NitroIPCRecv(u32 data);
    void NitroRescheduleAlarms();
    void NitroStopChannel(int chanId, bool hold);
    bool NitroIsChannelPlaying(int chanId) const;
    bool NitroIsCapturePlaying(int capId) const;
    s32 NitroCalcChannelVol(s32 vol, s32 pan) const;
    void NitroSetupWave(int ch, u32 sad, u8 fmt, u8 rep, u16 pnt, u32 len, s32 vol, u8 volDiv, u16 freq, s32 pan);
    void NitroSetupPsg(int ch, u8 duty, s32 vol, u8 volDiv, u16 freq, s32 pan);
    void NitroSetupNoise(int ch, s32 vol, u8 volDiv, u16 freq, s32 pan);
    void NitroSetFreq(int ch, u16 freq);
    void NitroSetVol(int ch, s32 vol, u8 volDiv);
    void NitroSetPan(int ch, s32 pan);
    static s32 NitroCalcRate(s32 rate);
    void NitroSetAttack(int ch, u8 rate);
    void NitroSetDecay(int ch, s32 rate);
    void NitroSetSustain(int ch, u8 rate);
    void NitroSetRelease(int ch, s32 rate);
    void NitroUpdateHardwareChannels();
    void NitroReleaseTrack(u8 trackId, u8 seqId, bool flag);
    void NitroFinishTrack(u8 trackId, u8 seqId, s32 rate);
    void NitroUnlinkTrackChannels(u8 trackId);
    s16 NitroAllocateFreeTrack();
    s16 NitroGetSeqTrackId(u8 seqId, u8 id) const;
    void NitroFinishSeqTrack(u8 seqId, u8 id);
    void NitroInitSeq(u8 seqId, u32 sbnk);
    void NitroFinishSeq(u8 seqId);
    void NitroPrepareSeq(u8 seqId, u32 noteData, u32 noteOffset, u32 sbnk);
    void NitroStartSeq(u8 seqId);
    void NitroPauseSeq(u8 seqId, bool paused);
    void NitroLockChannel(u16 mask, bool weak);
    void NitroUnlockChannel(u16 mask, bool weak);
    void NitroProcessCmds();
    bool NitroReadInstrument(u32 sbnk, s32 index, u8 tune, u8 out[16]) const;
    void NitroInitInstrChannel(int ch, s32 len);
    bool NitroSetupInstrument(int ch, u8 tune, u8 speed, s32 len, u32 sbnk, const u8 data[16]);
    s16 NitroAllocateChannel(u16 mask, u8 prio, bool flag, u8 trackId);
    void NitroTrackKeyOn(u8 trackId, u8 seqId, u8 tune, u8 speed, s32 len);
    u32 NitroGetNoteParamAddr(u8 seqId, u8 idx) const;
    u32 NitroReadNoteOpParam(u8 trackId, u8 seqId, int typ);
    s32 NitroUpdateTrack(u8 trackId, u8 seqId, u8 id, bool process);
    bool NitroUpdateSeqTracks(u8 seqId, bool process);
    void NitroUpdateSeq(u8 seqId);
    void NitroProcessSeqs(bool update);
    void NitroUnlinkChannel(int ch, bool unlink);
    s32 NitroVolRamp(int ch, bool update);
    s32 NitroFreqRamp(int ch, bool update);
    s32 NitroModulation(int ch, bool update);
    static u16 NitroCalcVolume(s32 vol);
    static u16 NitroCalcFreq(u32 swavFreq, s32 freq);
    void NitroUpdateChannels(bool updateRamps);
    void NitroReportStatus();
    u16 NitroUpdateCounter();
    void NitroProcess(bool tick);
};

}
#endif
