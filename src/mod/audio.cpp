#include "audio.h"

#include <intrin.h>
#include <stdint.h>
#include <string.h>

#include "allocprof.h"
#include "battle.h"
#include "hooks.h"
#include "log.h"
#include "rollback.h"
#include "rva.h"

// Play-sound thunk target (naked thunk below jumps here).
extern "C" void* g_audioPlayOrig = nullptr;
extern "C" int __cdecl AudioNotePlay(uintptr_t mgr, int idx, uintptr_t data, uintptr_t ret);

namespace mod {
namespace {
// thiscall(channel, unused) - callers push a dummy argument; ret 4.
using ChannelStopFn = void(__fastcall*)(void* ch, int edx, int unused);

BYTE* Manager() { return *static_cast<BYTE**>(GameRva(rva::kAudioManagerGlobal)); }

// ---- audio probe (design input for rollback audio) --------------------------------------
// Counts sound starts (0x2F5D50, play on channel) and channel stops (0x2FE590)
// by caller, channel and where in the frame they happen, per fight.
struct AudioSite {
    uint8_t kind;    // 0 play, 1 stop
    uint8_t phase;   // RollbackFramePhase(): 1 v7, 2 v8, 0 elsewhere
    uint8_t inStep, resim, mod;
    int8_t channel;
    uint32_t caller;
    unsigned count;
};
constexpr int kSites = 96;
AudioSite g_sites[kSites];
int g_numSites = 0;
bool g_modStop = false;  // AudioStopAll is running
uintptr_t g_base = 0;
ChannelStopFn g_stopOrig = nullptr;

void Note(int kind, int channel, uintptr_t ret) {
    if (!g_base) g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uint32_t caller = (uint32_t)((ret >= g_base && ret < g_base + 0x800000) ? ret - g_base : ret);
    uint8_t phase = (uint8_t)RollbackFramePhase(), inStep = BattleInStep(), resim = RollbackInResim(),
            mod = g_modStop;
    for (int i = 0; i < g_numSites; ++i) {
        AudioSite& s = g_sites[i];
        if (s.kind == kind && s.phase == phase && s.inStep == inStep && s.resim == resim && s.mod == mod &&
            s.channel == channel && s.caller == caller) {
            ++s.count;
            return;
        }
    }
    if (g_numSites < kSites)
        g_sites[g_numSites++] = {(uint8_t)kind, phase, inStep, resim, mod, (int8_t)channel, caller, 1};
}

int ChannelIndex(void* ch) {
    BYTE* mgr = Manager();
    if (!mgr) return -1;
    for (int i = 0; i < 32; ++i)
        if (*reinterpret_cast<void**>(mgr + 0x88 + 4 * i) == ch) return i;
    return -1;
}

void __fastcall Hook_ChannelStop(void* ch, int edx, int unused) {
    // Only count stops of a channel that is actually playing.
    if (ch && *reinterpret_cast<void**>(static_cast<BYTE*>(ch) + 0x28))
        Note(1, ChannelIndex(ch), reinterpret_cast<uintptr_t>(_ReturnAddress()));
    g_stopOrig(ch, edx, unused);
}
}  // namespace
}  // namespace mod

namespace mod {
namespace {
// ---- audio state kept live across loads ------------------------------------------------
// The manager (pointer arrays at +0x08/+0x88, lock at +0x108) and its 16
// channel objects (0x34 bytes each) are locals of the startup function, in
// the snapshotted stack frame; the per-sound objects are outside Main (see
// allocprof.cpp). A load keeps their current bytes, so sounds keep playing
// through it. Sound data objects (RSoundData) are game data in Main, but
// each playback holds a reference ([data+4]); their counts are kept live too.
constexpr int kMaxSoundData = 1024;
uintptr_t g_soundData[kMaxSoundData];
volatile LONG g_numSoundData = 0;
struct KeptRange {
    BYTE* p;
    size_t n;
    BYTE* save;  // points into g_keptBuf
};
constexpr int kMaxKept = 4 + kMaxSoundData;
KeptRange g_kept[kMaxKept];
int g_numKept = 0;
BYTE g_keptBuf[0x120 + 16 * 0x34 + 64 + kMaxSoundData * 4];

void NoteSoundData(uintptr_t data) {
    if (!data) return;
    LONG n = g_numSoundData;
    for (LONG i = 0; i < n; ++i)
        if (g_soundData[i] == data) return;
    LONG i = InterlockedIncrement(&g_numSoundData) - 1;
    if (i < kMaxSoundData) g_soundData[i] = data;
    else InterlockedDecrement(&g_numSoundData);
}
}  // namespace
}  // namespace mod

namespace mod {
extern int g_epoch;
extern int g_chanStamp[32];
bool AudioTakeOver(uintptr_t data);  // below
void RecordPlay(int idx, uintptr_t data);
void AudioClearChannelForResim(int idx);
extern uintptr_t g_chanData[32];
}  // namespace mod

// Returns 1 to skip the play (re-simulation: that sound is already playing).
extern "C" int __cdecl AudioNotePlay(uintptr_t mgr, int idx, uintptr_t data, uintptr_t ret) {
    (void)mgr;
    mod::NoteSoundData(data);
    if (idx < 0 || idx >= 32) return 0;
    if (mod::AudioTakeOver(data)) {
        mod::Note(2, idx, ret);
        return 1;
    }
    mod::AudioClearChannelForResim(idx);
    mod::g_chanStamp[idx] = mod::g_epoch;  // started after the latest save
    mod::g_chanData[idx] = data;
    mod::RecordPlay(idx, data);
    mod::Note(0, idx, ret);
    return 0;
}

// thiscall(mgr, channel, soundData, ?, ?) ret 0x10, returns bool, plus floats
// in xmm2/xmm3: save xmm0-3 and all registers, note the call, then jump on -
// or return true without playing when AudioNotePlay says skip.
extern "C" __declspec(naked) void AudioPlayThunk() {
    __asm {
        sub esp, 64
        movdqu [esp], xmm0
        movdqu [esp + 16], xmm1
        movdqu [esp + 32], xmm2
        movdqu [esp + 48], xmm3
        pushad
        // [esp+96] = return address, [esp+100] = channel, [esp+104] = sound data
        push dword ptr [esp + 96]
        push dword ptr [esp + 108]
        push dword ptr [esp + 108]
        push ecx
        call AudioNotePlay
        add esp, 16
        test eax, eax
        jnz skip_play
        popad
        movdqu xmm0, [esp]
        movdqu xmm1, [esp + 16]
        movdqu xmm2, [esp + 32]
        movdqu xmm3, [esp + 48]
        add esp, 64
        jmp dword ptr [g_audioPlayOrig]
    skip_play:
        popad
        movdqu xmm0, [esp]
        movdqu xmm1, [esp + 16]
        movdqu xmm2, [esp + 32]
        movdqu xmm3, [esp + 48]
        add esp, 64
        mov eax, 1
        ret 10h
    }
}

namespace mod {

CRITICAL_SECTION* AudioLock() {
    BYTE* mgr = Manager();
    return mgr ? reinterpret_cast<CRITICAL_SECTION*>(mgr + 0x108) : nullptr;
}

int AudioStopAll() {
    BYTE* mgr = Manager();
    if (!mgr) return 0;
    auto stop = reinterpret_cast<ChannelStopFn>(GameRva(rva::kAudioChannelStop));
    int stopped = 0;
    g_modStop = true;
    for (int i = 0; i < 32; ++i) {
        BYTE* ch = *reinterpret_cast<BYTE**>(mgr + 0x88 + 4 * i);
        if (!ch || !*reinterpret_cast<void**>(ch + 0x28)) continue;
        stop(ch, 0, 0);
        ++stopped;
    }
    g_modStop = false;
    return stopped;
}

void AudioProbeInstall() {
    HookGame(rva::kAudioPlay, reinterpret_cast<void*>(&AudioPlayThunk), &g_audioPlayOrig, "audio play (probe)");
    HookGame(rva::kAudioChannelStop, &Hook_ChannelStop, &g_stopOrig, "audio channel stop (probe)");
}

void AudioKeepCapture() {
    g_numKept = 0;
    BYTE* mgr = Manager();
    if (!mgr) return;
    BYTE* buf = g_keptBuf;
    auto add = [&](BYTE* p, size_t n) {
        if (g_numKept >= kMaxKept || buf + n > g_keptBuf + sizeof(g_keptBuf)) return;
        memcpy(buf, p, n);
        g_kept[g_numKept++] = {p, n, buf};
        buf += n;
    };
    add(mgr, 0x120);  // pointer arrays and lock
    BYTE *lo = nullptr, *hi = nullptr;
    for (int i = 0; i < 32; ++i) {
        BYTE* ch = *reinterpret_cast<BYTE**>(mgr + 0x08 + 4 * i);
        if (!ch) continue;
        if (!lo || ch < lo) lo = ch;
        if (!hi || ch > hi) hi = ch;
    }
    if (lo && hi - lo <= 15 * 0x34) add(lo, (hi - lo) + 0x34);  // the 16 channel objects, contiguous
    // The list of active audio behaviours (RAudioBehavior_fade/_stop; objects
    // allocated under the audio lock, so outside Main): head, tail and count
    // are .data globals that appUpdate walks every frame. Restoring them
    // pointed the list at behaviours already finished and freed (crash at
    // 0x2B2A40).
    add(static_cast<BYTE*>(GameRva(rva::kAudioBehaviorList)), 12);
    // Sound-data reference counts are NOT kept live: writing a live count back
    // to an object that did not exist at the save corrupted the heap (first
    // test). Instead, sounds started after the target save are stopped before
    // the load (AudioStopNewerThan), so every sound still playing afterwards
    // was already playing at the save and its reference is in the restored count.
}

// ---- which sounds survive a load ----------------------------------------------------
// Every save advances g_epoch; every sound start is stamped with the epoch it
// started in. Loading save T keeps sounds stamped before T (music, sounds
// already playing at the save) and stops the rest: in the restored timeline
// they have not started yet.
int g_epoch = 1;
int g_chanStamp[32];
extern uintptr_t g_chanData[32];
bool ChannelPlaying(int idx);

// What was playing at each save: a sound that finishes after the save
// releases its sound data live, but a load restores the count from before
// that release, so the data is never freed. The fight creates sound data per
// play (0x298240) and its voices apparently wait for those to go: after a
// few dozen rollbacks characters stopped speaking. Loads replay the lost
// releases (AudioAfterLoad).
//
// Two kinds of object outside the restored memory hold a reference to a
// sound's data: the channel ([ch+4], with the playing-instance counters) and
// the channel's XAudio2 voice object ([ch+0x28], vtable 0x566390; it holds
// [impl+4] from its creation, kept across later plays on that channel until
// the channel is stopped, 0x2FDE10). References these holders dropped between
// the save and the load come back with the restored counts, so each save
// lists every holder, and a load gives back the ones no longer held. Only
// the channel's was handled before: each rollback that stopped a voice object
// left its first sound's data (and the character's whole voice bank, 17.5 MB)
// with one reference nobody held - out of memory around the 9th fight.
struct Holder {
    uintptr_t data;
    uint8_t kind;  // 0 channel (reference + instance counters), 1 voice object (reference)
};
constexpr int kMaxHolders = 64;
struct Holders {
    int n;
    Holder h[kMaxHolders];
};
struct SaveSet {
    int epoch;
    int n;
    uintptr_t data[32];
    int8_t ch[32];
    Holders held;
};
SaveSet g_saveSets[16];  // by epoch % 16
Holder g_toRelease[kMaxHolders];
int g_numToRelease = 0;
int g_loadTarget = -1;  // epoch of the save being loaded (set before the load's copy)
unsigned g_statReleased = 0, g_statReleaseBad = 0, g_statRestartedAtSave = 0, g_statImplReleased = 0,
         g_statHeldNew = 0;
Holders g_heldAtCopy;
bool g_haveHeldAtCopy = false;

// Every sound-data reference the channels and their voice objects hold now.
// Reads only (no locks): also runs while the other threads are suspended.
bool IsSoundCopy(uintptr_t p);  // below
void CaptureHolders(Holders& out) {
    out.n = 0;
    BYTE* mgr = Manager();
    if (!mgr) return;
    static uintptr_t implVt = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + 0x566390;
    BYTE* seen[32];
    int nSeen = 0;
    for (int i = 0; i < 32; ++i) {
        BYTE* ch = *reinterpret_cast<BYTE**>(mgr + 0x08 + 4 * i);
        if (!ch) continue;
        bool dup = false;
        for (int k = 0; k < nSeen; ++k) dup |= seen[k] == ch;
        if (dup) continue;
        seen[nSeen++] = ch;
        uintptr_t d = *reinterpret_cast<uintptr_t*>(ch + 4);
        if (d && !IsSoundCopy(d) && out.n < kMaxHolders) out.h[out.n++] = {d, 0};
        BYTE* impl = *reinterpret_cast<BYTE**>(ch + 0x28);
        if (impl && *reinterpret_cast<uintptr_t*>(impl) == implVt) {
            uintptr_t di = *reinterpret_cast<uintptr_t*>(impl + 4);
            if (di && !IsSoundCopy(di) && out.n < kMaxHolders) out.h[out.n++] = {di, 1};
        }
    }
}

// Sound data a channel is playing ([ch+4]), or 0.
uintptr_t ChannelData(int idx) {
    BYTE* mgr = Manager();
    if (!mgr || !ChannelPlaying(idx)) return 0;
    BYTE* ch = *reinterpret_cast<BYTE**>(mgr + 0x08 + 4 * idx);
    return *reinterpret_cast<uintptr_t*>(ch + 4);
}

void AudioOnSave() {
    ++g_epoch;
    SaveSet& s = g_saveSets[g_epoch % 16];
    s.epoch = g_epoch;
    s.n = 0;
    for (int i = 0; i < 32; ++i) {
        uintptr_t d = ChannelData(i);
        if (!d) continue;
        s.ch[s.n] = (int8_t)i;
        s.data[s.n++] = d;
    }
    // The holders as the save's copy saw them (AudioHoldersAtCopy, audio lock
    // held - the end of a sound changes them under that lock).
    if (g_haveHeldAtCopy) s.held = g_heldAtCopy;
    else CaptureHolders(s.held);
    g_haveHeldAtCopy = false;
}

void AudioHoldersAtCopy() {
    CaptureHolders(g_heldAtCopy);
    g_haveHeldAtCopy = true;
}

void CollectReleases(int target);
void AudioHoldersAtLoad() {
    if (g_loadTarget < 0) return;
    CollectReleases(g_loadTarget);
    g_loadTarget = -1;
}

// During a load's copy (other threads suspended, after AudioStopNewerThan
// stopped the newer sounds): every reference held at the target save that is
// not held now was dropped since - by a sound that ended, a stopped channel
// or a destroyed voice object - and the restore brought it back. The same data
// held again since (the stage music: one sound data, stopped and played again
// each round) counts as held only if that newer play survived the stops.
void CollectReleases(int target) {
    g_numToRelease = 0;
    const SaveSet& s = g_saveSets[target % 16];
    if (s.epoch != target) return;
    Holders now;
    CaptureHolders(now);
    bool used[kMaxHolders] = {};
    for (int k = 0; k < s.held.n; ++k) {
        const Holder& h = s.held.h[k];
        bool still = false;
        for (int j = 0; j < now.n && !still; ++j) {
            if (!used[j] && now.h[j].data == h.data && now.h[j].kind == h.kind) used[j] = still = true;
        }
        if (still) continue;
        if (g_numToRelease < kMaxHolders) g_toRelease[g_numToRelease++] = h;
    }
    // Held now but not at the save: a newer play that was not stopped (should
    // not happen - AudioStopNewerThan stops those). Counted only.
    for (int j = 0; j < now.n; ++j)
        if (!used[j]) ++g_statHeldNew;
}

// Replays, on the restored sound data, what a channel's end does to it: the
// channel cleanup (0x2FEA10) decrements the playing-instance counters at
// +0x3C and +0x40 (if above zero, under lock 0x61F040) - the voice system
// waits for these, so losing them silenced characters for good - and then the
// reference is released (as at the end of play, 0x2F5E07).
int AudioAfterLoad() {
    static uintptr_t vt = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + 0x565270;  // RSoundData
    auto lock = static_cast<CRITICAL_SECTION*>(GameRva(rva::kSoundDataLock));
    auto instLock = static_cast<CRITICAL_SECTION*>(GameRva(rva::kSoundInstanceLock));
    int done = 0;
    for (int k = 0; k < g_numToRelease; ++k) {
        uintptr_t obj = g_toRelease[k].data;
        if (*reinterpret_cast<uintptr_t*>(obj) != vt || *reinterpret_cast<LONG*>(obj + 4) <= 0) {
            ++g_statReleaseBad;
            continue;
        }
        if (g_toRelease[k].kind == 0) {  // a channel's: its end also decrements the instance counters
            EnterCriticalSection(instLock);
            for (int off = 0x3C; off <= 0x40; off += 4) {
                LONG* c = reinterpret_cast<LONG*>(obj + off);
                if (*c > 0) --*c;
            }
            LeaveCriticalSection(instLock);
        } else {
            ++g_statImplReleased;
        }
        // The game's own release (as at the end of play, 0x2F5E07).
        EnterCriticalSection(lock);
        LONG left = --*reinterpret_cast<LONG*>(obj + 4);
        LeaveCriticalSection(lock);
        if (left == 0) {
            using DelFn = void(__fastcall*)(void* self, void* edx, int flags);
            (*reinterpret_cast<DelFn**>(obj))[0](reinterpret_cast<void*>(obj), nullptr, 1);
        }
        ++done;
    }
    g_numToRelease = 0;
    g_statReleased += done;
    return done;
}

int AudioStopNewerThan(int back) {
    BYTE* mgr = Manager();
    int target = g_epoch - back;
    g_numToRelease = 0;
    g_loadTarget = target;  // releases are collected in the load's copy (AudioKeepCapture)
    int stopped = 0;
    if (mgr) {
        auto stop = reinterpret_cast<ChannelStopFn>(GameRva(rva::kAudioChannelStop));
        g_modStop = true;
        for (int i = 0; i < 32; ++i) {
            BYTE* ch = *reinterpret_cast<BYTE**>(mgr + 0x08 + 4 * i);
            if (!ch || !*reinterpret_cast<void**>(ch + 0x28) || g_chanStamp[i] < target ||
                IsSoundCopy(*reinterpret_cast<uintptr_t*>(ch + 4)))
                continue;
            stop(ch, 0, 0);
            ++stopped;
        }
        g_modStop = false;
    }
    g_epoch = target;
    return stopped;
}

// ---- rollback: sounds keep playing through a rewind -----------------------------------------
// A rollback used to stop every sound started since the save and let the
// re-run start it again: sounds of rewound frames restarted audibly. Now
// ([savestate] audio_keep_newer) they play on:
//
// 1. Before the load, each channel playing such a sound is pointed at a
//    private copy of the sound's RSoundData (and of the two small objects it
//    points to): the originals are per-play objects in the restored heap and
//    are gone after the load. The samples themselves are in banks loaded at
//    the fight start, so the voice can play on. (Keeping the original
//    pointers corrupted the heap when the sound ended.)
// 2. A re-simulated play of the same samples takes the sound over: the channel
//    gets the new RSoundData with the references and counters a normal start
//    gives it. If the sound has already ended, the play is dropped.
// 3. What the corrected frames never started is stopped (AudioRollbackDone).
//
// The copies are only in use between the load and AudioRollbackDone. "Same
// sound" = same sample data and length, whatever the frame: an effect that
// moves by a frame or two is not started again.
constexpr uint32_t kSoundDataVt = 0x565270;  // RSoundData vtable RVA
uintptr_t g_chanData[32];                    // sound data of the latest start per channel
struct SoundKey {
    uintptr_t samples;  // start of the sample data in its bank
    uint32_t length;    // [data+0x24]
};
struct PlayRec {
    SoundKey key;
    uintptr_t data;  // RSoundData (0 = this entry is free)
    int idx;         // channel
    int epoch;       // save period it started in (as g_chanStamp)
    unsigned frame;
};
constexpr int kPlayRecs = 64;
PlayRec g_plays[kPlayRecs];  // latest sound starts, live or re-simulated
int g_playNext = 0;

struct SoundCopy {
    BYTE data[0x60], slice[2][0x40];
};
struct Orphan {
    PlayRec rec;
    int copy;    // g_copies index, or -1: had ended before the load
    bool taken;  // a re-simulated play took it over
};
SoundCopy g_copies[32];
Orphan g_orphans[kPlayRecs];
int g_numOrphans = 0;
unsigned g_unkeptLogs = 0;
unsigned g_statTaken = 0, g_statDropped = 0, g_statStopped = 0, g_statNew = 0, g_statUnkept = 0;

BYTE* Channel(int idx) {
    BYTE* mgr = Manager();
    return mgr ? *reinterpret_cast<BYTE**>(mgr + 0x08 + 4 * idx) : nullptr;
}

bool ChannelPlaying(int idx) {
    BYTE* ch = Channel(idx);
    return ch && *reinterpret_cast<void**>(ch + 0x28);
}

bool IsSoundCopy(uintptr_t p) {
    return p >= reinterpret_cast<uintptr_t>(g_copies) && p < reinterpret_cast<uintptr_t>(g_copies + 32);
}

bool KeyOf(uintptr_t data, SoundKey* k) {
    static uintptr_t vt = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + kSoundDataVt;
    __try {
        if (*reinterpret_cast<uintptr_t*>(data) != vt) return false;
        uintptr_t slice = *reinterpret_cast<uintptr_t*>(data + 0x10);
        if (!slice) return false;
        k->samples = *reinterpret_cast<uintptr_t*>(slice + 0x10);
        k->length = *reinterpret_cast<uint32_t*>(data + 0x24);
        return k->samples != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void RecordPlay(int idx, uintptr_t data) {
    SoundKey k;
    if (!RollbackActive() || !KeyOf(data, &k)) return;
    g_plays[g_playNext++ % kPlayRecs] = {k, data, idx, g_epoch, RollbackCurrentFrame()};
}

// Audio lock held. Points the channel at a private copy of its sound data.
bool MakeOrphanCopy(BYTE* ch, uintptr_t data, int n) {
    SoundCopy& c = g_copies[n];
    __try {
        memcpy(c.data, reinterpret_cast<void*>(data), sizeof(c.data));
        for (int i = 0; i < 2; ++i) {
            uintptr_t s = *reinterpret_cast<uintptr_t*>(data + 0x0C + 4 * i);
            if (!s) continue;
            memcpy(c.slice[i], reinterpret_cast<void*>(s), sizeof(c.slice[i]));
            *reinterpret_cast<LONG*>(c.slice[i] + 4) = 0x40000000;  // never deleted by the game
            *reinterpret_cast<BYTE**>(c.data + 0x0C + 4 * i) = c.slice[i];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    *reinterpret_cast<LONG*>(c.data + 4) = 0x40000000;
    BYTE* impl = *reinterpret_cast<BYTE**>(ch + 0x28);
    *reinterpret_cast<BYTE**>(ch + 4) = c.data;
    if (*reinterpret_cast<uintptr_t*>(ch + 8) == data + 0x0C) *reinterpret_cast<BYTE**>(ch + 8) = c.data + 0x0C;
    *reinterpret_cast<BYTE**>(impl + 4) = c.data;
    return true;
}

// Replaces AudioStopNewerThan for a rollback.
int AudioRollbackLoad(int back) {
    int target = g_epoch - back;
    AudioRollbackDone();  // (left over from an aborted replay)
    CRITICAL_SECTION* lock = AudioLock();
    if (lock) EnterCriticalSection(lock);
    int copies = 0;
    for (int k = 0; k < kPlayRecs; ++k) {
        PlayRec& p = g_plays[(g_playNext + k) % kPlayRecs];  // oldest first
        if (!p.data || p.epoch < target) continue;
        BYTE* ch = Channel(p.idx);
        BYTE* impl = ch ? *reinterpret_cast<BYTE**>(ch + 0x28) : nullptr;
        bool playing = impl && *reinterpret_cast<uintptr_t*>(ch + 4) == p.data && g_chanData[p.idx] == p.data &&
                       g_chanStamp[p.idx] == p.epoch;
        int copy = -1;
        if (playing) {
            int why = copies == 32 ? 1 : *reinterpret_cast<uintptr_t*>(impl + 4) != p.data ? 2 : 3;
            if (why < 3 || !MakeOrphanCopy(ch, p.data, copies)) {
                if (DiagOn() || g_unkeptLogs++ < 6)
                    Log("audio: sound on channel %d not kept through a rollback (%s), data %08X, voice object's %08X", p.idx,
                        why == 1 ? "too many" : why == 2 ? "voice object has another" :
                        "unreadable", (unsigned)p.data, *reinterpret_cast<uint32_t*>(impl + 4));
                ++g_statUnkept;
                p.data = 0;
                continue;  // AudioStopNewerThan stops it
            }
            copy = copies++;
        }
        g_orphans[g_numOrphans++] = {p, copy, false};
        p.data = 0;  // the corrected timeline has not started it (yet)
    }
    if (lock) LeaveCriticalSection(lock);
    return AudioStopNewerThan(back);  // the rest; leaves channels on a private copy alone
}

// A re-simulated play: takes over the same sound if it was already started
// before the rollback. True = handled, the game's start must not run (the
// caller's reference on `data`, passed by value, is released here).
bool AudioTakeOver(uintptr_t data) {
    if (!g_numOrphans || !RollbackInResim()) return false;
    SoundKey k;
    if (!KeyOf(data, &k)) return false;
    Orphan* best = nullptr;
    unsigned f = RollbackCurrentFrame(), bestDist = ~0u;
    for (int i = 0; i < g_numOrphans; ++i) {
        Orphan& o = g_orphans[i];
        if (o.taken || o.rec.key.samples != k.samples || o.rec.key.length != k.length) continue;
        unsigned d = f > o.rec.frame ? f - o.rec.frame : o.rec.frame - f;
        if (d < bestDist) best = &o, bestDist = d;
    }
    if (!best) {
        ++g_statNew;
        return false;
    }
    best->taken = true;
    CRITICAL_SECTION* lock = AudioLock();
    auto refLock = static_cast<CRITICAL_SECTION*>(GameRva(rva::kSoundDataLock));
    auto instLock = static_cast<CRITICAL_SECTION*>(GameRva(rva::kSoundInstanceLock));
    int idx = best->rec.idx;
    LONG refs = -1;  // the by-value argument
    if (lock) EnterCriticalSection(lock);
    BYTE* ch = Channel(idx);
    BYTE* copy = best->copy >= 0 ? g_copies[best->copy].data : nullptr;
    if (copy && ch && *reinterpret_cast<BYTE**>(ch + 4) == copy) {
        *reinterpret_cast<uintptr_t*>(ch + 4) = data;
        ++refs;
        if (*reinterpret_cast<BYTE**>(ch + 8) == copy + 0x0C) *reinterpret_cast<uintptr_t*>(ch + 8) = data + 0x0C;
        BYTE* impl = *reinterpret_cast<BYTE**>(ch + 0x28);
        if (impl && *reinterpret_cast<BYTE**>(impl + 4) == copy) {
            *reinterpret_cast<uintptr_t*>(impl + 4) = data;
            ++refs;
        }
        EnterCriticalSection(instLock);
        // One play = one on each counter (start 0x2FDE70, end 0x2FEA10). Hit effects
        // share one object between several plays, so add, never copy.
        for (int off = 0x3C; off <= 0x40; off += 4) ++*reinterpret_cast<LONG*>(data + off);
        LeaveCriticalSection(instLock);
        g_chanStamp[idx] = g_epoch;
        g_chanData[idx] = data;
        ++g_statTaken;
    } else {
        ++g_statDropped;  // it has ended: heard already
    }
    EnterCriticalSection(refLock);
    LONG left = *reinterpret_cast<LONG*>(data + 4) += refs;
    LeaveCriticalSection(refLock);
    if (lock) LeaveCriticalSection(lock);
    g_plays[g_playNext++ % kPlayRecs] = {k, data, idx, g_epoch, f};
    if (left == 0) {  // (the caller still holds one, so this should not happen)
        using DelFn = void(__fastcall*)(void* self, void* edx, int flags);
        (*reinterpret_cast<DelFn**>(data))[0](reinterpret_cast<void*>(data), nullptr, 1);
    }
    return true;
}

// A re-simulated play on a channel that is still playing: stop that sound
// first. Played over, its voice kept running with no channel pointing at it
// and kept its sound data (fight music, up to 40 MB of the 64 MB music heap).
unsigned g_statResimReplaced = 0;
void AudioClearChannelForResim(int idx) {
    if (!RollbackInResim() || !ChannelPlaying(idx)) return;
    auto stop = reinterpret_cast<ChannelStopFn>(GameRva(rva::kAudioChannelStop));
    g_modStop = true;
    stop(Channel(idx), 0, 0);
    g_modStop = false;
    ++g_statResimReplaced;
}

// After the re-run: stops the kept sounds nothing took over. No channel uses a
// private copy after this.
int AudioRollbackDone() {
    if (!g_numOrphans) return 0;
    auto stop = reinterpret_cast<ChannelStopFn>(GameRva(rva::kAudioChannelStop));
    int stopped = 0;
    g_modStop = true;
    for (int i = 0; i < g_numOrphans; ++i) {
        const Orphan& o = g_orphans[i];
        BYTE* ch = Channel(o.rec.idx);
        if (o.copy < 0 || !ch || *reinterpret_cast<BYTE**>(ch + 4) != g_copies[o.copy].data) continue;
        stop(ch, 0, 0);
        ++stopped;
    }
    g_modStop = false;
    g_numOrphans = 0;
    g_statStopped += stopped;
    return stopped;
}

int AudioKeepRestore() {
    for (int i = 0; i < g_numKept; ++i) memcpy(g_kept[i].p, g_kept[i].save, g_kept[i].n);
    return g_numKept;
}

// Where the audio manager and the objects its two pointer arrays (+0x08 used
// by play, +0x88 used by stop) point to live: startup stack frame, Main heap,
// or elsewhere. Decides what has to be kept live across loads.
void AudioDumpLayout() {
    BYTE* mgr = Manager();
    if (!mgr) return;
    auto tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    auto where = [&](const void* p) -> const char* {
        if (p >= tib->StackLimit && p < tib->StackBase) return "stack";
        if (AllocProfInMain(p)) return "Main";
        return "other";
    };
    Log("audio layout: manager %p (%s), render-thread stack %p..%p", mgr, where(mgr), tib->StackLimit, tib->StackBase);
    for (int arr = 0; arr < 2; ++arr) {
        int off = arr ? 0x88 : 0x08, n = 0, stack = 0, main = 0, other = 0;
        void *lo = nullptr, *hi = nullptr;
        for (int i = 0; i < 32; ++i) {
            void* p = *reinterpret_cast<void**>(mgr + off + 4 * i);
            if (!p) continue;
            ++n;
            const char* w = where(p);
            stack += w[0] == 's';
            main += w[0] == 'M';
            other += w[0] == 'o';
            if (!lo || p < lo) lo = p;
            if (!hi || p > hi) hi = p;
        }
        Log("  array +0x%02X: %d set (%d stack, %d Main, %d other), %p..%p", off, n, stack, main, other, lo, hi);
    }
    // First entries of each, to see the stride / object size.
    for (int i = 0; i < 4; ++i)
        Log("  [%d] +0x08 -> %p   +0x88 -> %p", i, *reinterpret_cast<void**>(mgr + 0x08 + 4 * i),
            *reinterpret_cast<void**>(mgr + 0x88 + 4 * i));
}

void AudioProbeReport(const char* what) {
    AllocProfAudioReport();
    if (g_statReleased || g_statReleaseBad) {
        Log("audio through loads: %u sound-data releases replayed (sounds that ended between save and load), %u "
            "skipped (not sound data any more)",
            g_statReleased, g_statReleaseBad);
        g_statReleased = g_statReleaseBad = 0;
    }
    if (g_statImplReleased || g_statHeldNew) {
        Log("audio through loads: %u of those were voice objects' references (destroyed since the save), %u "
            "references held now but not at the save (left alone)",
            g_statImplReleased, g_statHeldNew);
        g_statImplReleased = g_statHeldNew = 0;
    }
    if (g_statRestartedAtSave) {
        Log("audio through loads: %u of those were sounds playing at the save and started again since "
            "(stage music restarted)",
            g_statRestartedAtSave);
        g_statRestartedAtSave = 0;
    }
    if (g_statTaken || g_statDropped || g_statStopped || g_statNew || g_statUnkept) {
        Log("audio through rollbacks: of the re-simulated sound starts, %u went on playing, %u had already been heard to "
            "the end, %u were new; %u sounds stopped (never started in the corrected frames), %u not kept",
            g_statTaken, g_statDropped, g_statNew, g_statStopped, g_statUnkept);
        g_statTaken = g_statDropped = g_statStopped = g_statNew = g_statUnkept = 0;
    }
    if (g_statResimReplaced) {
        Log("audio through rollbacks: %u re-simulated plays on a channel still playing (old sound stopped first)",
            g_statResimReplaced);
        g_statResimReplaced = 0;
    }
    static bool dumped = false;
    if (!dumped && DiagOn()) {
        dumped = true;
        AudioDumpLayout();
    }
    if (!g_numSites || !DiagOn()) {
        g_numSites = 0;
        return;
    }
    static const char* const kPhase[] = {"outside the frame update", "in GameApp::v7", "in GameApp::v8"};
    Log("audio probe (%s): sound starts and channel stops by caller", what);
    for (int i = 0; i < g_numSites; ++i) {
        const AudioSite& s = g_sites[i];
        Log("    %-5s ch %2d  %6u x  from 0x%06X  %s%s%s%s", s.kind == 2 ? "SKIP" : s.kind ? "stop" : "play", s.channel,
            s.count, s.caller,
            kPhase[s.phase < 3 ? s.phase : 0], s.inStep ? ", in battle step" : "", s.resim ? ", RE-SIMULATION" : "",
            s.mod ? ", by the mod (save/load quarantine)" : "");
    }
    g_numSites = 0;
}

}  // namespace mod
