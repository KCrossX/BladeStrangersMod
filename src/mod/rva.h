#pragma once
#include <stdint.h>

// Known game.exe RVAs (see docs/re-notes.md). Valid for the current Steam
// build of game.exe only (PE timestamp 1617093048).
namespace mod::rva {

constexpr uint32_t kAppRunLoop = 0x2B3C30;      // RAppBase::v4
constexpr uint32_t kRunLoopReturn = 0x29BA85;   // return address of the run-loop call in the startup function
constexpr uint32_t kAdapterGlobal = 0x5F371C;   // RWglAdapter* (data)
constexpr uint32_t kFrameCallback = 0x2B38F0;   // update + present for one frame
constexpr uint32_t kAppUpdate = 0x2B2830;       // app update (thiscall, time scale in xmm1)
constexpr uint32_t kAdapterPresent = 0x302DF0;  // RWglAdapter::v23
constexpr uint32_t kDrawCallback = 0x2B3520;
constexpr uint32_t kSwapWrapper = 0x302B50;

constexpr uint32_t kCurrentModeGlobal = 0x5F0878;  // LMode* of the running game mode (data)
constexpr uint32_t kInputQueuePop = 0x2CA770;  // bool thiscall(queue, State* out) ret 4; 5-slot ring, 0x34-byte states
constexpr uint32_t kInputUpdate = 0x2CA560;     // RInput::update latch, void __thiscall(this)
constexpr uint32_t kBattleUpdate = 0x0DBC50;    // LGameMode_battle::v4
constexpr uint32_t kBattleVtable = 0x5441C4;

constexpr uint32_t kTaskPump = 0x3407C0;  // run queued tasks for a thread, thiscall(threadRecord)

constexpr uint32_t kArenaAlloc = 0x2ED8B0;  // __fastcall(size): GlobalAlloc(0, size+0x84), 128-aligned, raw at [p-4]

constexpr uint32_t kGameTimer = 0x2C9EE0;  // microseconds since start (QPC based), uint64 cdecl()

constexpr uint32_t kCrtMalloc = 0x3FA430;  // CRT malloc (operator new's fallback when no heap is set)
constexpr uint32_t kCrtFree = 0x3FA42B;    // CRT free (operator delete frees [p-4] for pointers outside the heap)
constexpr uint32_t kCrtAbort = 0x3FEFF5;  // CRT abort() -> __fastfail(7); called by TLSF integrity checks

constexpr uint32_t kPacerGlobal = 0x5F36AC;          // frame pacer: +0x20 mode (2 timer, 1 vsync), +0x60 fps
constexpr uint32_t kSleepWrapper = 0x2C9DB0;         // __fastcall(ms) -> Sleep
constexpr uint32_t kFramePacingSleepRet = 0x2B3999;   // return address of the frame-pacing sleep call
constexpr uint32_t kFramePacingSleepRet2 = 0x2B3A1A;  // same, clamped-wait branch

constexpr uint32_t kHeapContextGlobal = 0x5F3718;  // -> {bool enabled; RHeap* current; ...}
constexpr uint32_t kAudioManagerGlobal = 0x5F3710; // audio manager*, 32 channels at +0x88, CRITICAL_SECTION at +0x108
constexpr uint32_t kAudioChannelStop = 0x2FE590;   // channel stop, thiscall(ch, unused) ret 4
constexpr uint32_t kAudioBehaviorList = 0x5EA7E8; // active RAudioBehavior list: head, tail (+4), count (+8)
constexpr uint32_t kSoundDataLock = 0x61DEF0;     // CRITICAL_SECTION guarding RSoundData reference counts ([obj+4])
constexpr uint32_t kSoundInstanceLock = 0x61F040; // CRITICAL_SECTION guarding RSoundData playing-instance counters (+0x3C, +0x40)
constexpr uint32_t kAudioPlay = 0x2F5D50;          // play on channel: thiscall(mgr, idx, RSoundData*, ?, ?) ret 0x10, floats in xmm2/xmm3
constexpr uint32_t kOperatorNew = 0x29CAF0;     // __fastcall(size)
constexpr uint32_t kOperatorDelete = 0x29CB50;  // __fastcall(ptr)
constexpr uint32_t kHeapAlloc = 0x2FF6D0;       // RFixedSizeHeap::v1 thiscall(size, align)
constexpr uint32_t kHeapFree = 0x2FF780;        // RFixedSizeHeap::v2 thiscall(ptr)
constexpr uint32_t kHeapRealloc = 0x2FF7F0;     // RFixedSizeHeap::v3 thiscall(ptr, size, align)
constexpr uint32_t kTlsfCreate = 0x359CE0;      // __fastcall(mem, bytes) -> tlsf
constexpr uint32_t kTlsfMalloc = 0x359DD0;      // __fastcall(tlsf, size)
constexpr uint32_t kTlsfMemalign = 0x359B70;    // __fastcall(tlsf, align, size)
constexpr uint32_t kTlsfFree = 0x35A0C0;        // __fastcall(tlsf, ptr)

constexpr uint32_t kFixedSizeHeapVtable = 0x566400;  // RFixedSizeHeap (Main/Device/BGM/RANI)
constexpr uint32_t kFreeSizeHeapVtable = 0x566444;   // RFreeSizeHeap ("Secret/PC-Only")
constexpr uint32_t kHeapInit = 0x2FF5A0;             // RFixedSizeHeap::init(id, base, size)

constexpr uint32_t kRandomGlobalA = 0x5E2428;   // RRandomXor32 in .data, hot during battle
constexpr uint32_t kRandomGlobalB = 0x5E243C;   // RRandomXor32 in .data

}  // namespace mod::rva
