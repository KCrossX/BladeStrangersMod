#pragma once
#include <stdint.h>

// Known game.exe RVAs (see docs/re-notes.md). Valid for the current Steam
// build of game.exe only (PE timestamp 1617093048).
namespace mod::rva {

constexpr uint32_t kAppRunLoop = 0x2B3C30;      // RAppBase::v4
constexpr uint32_t kAdapterGlobal = 0x5F371C;   // RWglAdapter* (data)
constexpr uint32_t kFrameCallback = 0x2B38F0;   // update + present for one frame
constexpr uint32_t kAppUpdate = 0x2B2830;       // app update (thiscall, time scale in xmm1)
constexpr uint32_t kAdapterPresent = 0x302DF0;  // RWglAdapter::v23
constexpr uint32_t kDrawCallback = 0x2B3520;
constexpr uint32_t kSwapWrapper = 0x302B50;

constexpr uint32_t kCurrentModeGlobal = 0x5F0878;  // LMode* of the running game mode (data)
constexpr uint32_t kInputUpdate = 0x2CA560;     // RInput::update latch, void __thiscall(this)
constexpr uint32_t kBattleUpdate = 0x0DBC50;    // LGameMode_battle::v4
constexpr uint32_t kBattleVtable = 0x5441C4;

constexpr uint32_t kRandomGlobalA = 0x5E2428;   // RRandomXor32 in .data, hot during battle
constexpr uint32_t kRandomGlobalB = 0x5E243C;   // RRandomXor32 in .data

}  // namespace mod::rva
