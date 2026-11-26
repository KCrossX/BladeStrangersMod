# Blade Strangers reverse-engineering notes

All addresses are **RVAs** (offset from image base). The unpacked exe
(`analysis\game.exe.unpacked.exe`) has base `0x400000`, so VA = RVA + 0x400000
in dumpbin output. The running game is ASLR-relocated; use `mod::GameRva()`.

Tools: `tools\rtti.ps1` (vtables -> `analysis\vtables.tsv`, `vfuncs.tsv`),
`tools\dis.ps1 <rva> -Len <n>` (annotated dumpbin disassembly), probes in
`game\bsmod.ini` (call counts / thread / this / caller, logged every 300 frames).

## Main loop (verified at runtime, all on one thread, 1 call per frame)

| RVA | What | Notes |
|---|---|---|
| `0x2B3C30` | `RAppBase::v4` run loop | Loops forever; per iteration calls `g_adapter->v25`. Exits when `app->v11` returns true. |
| `0x5F371C` | global `RWglAdapter*` (data) | Frame driver / GL window. |
| `0x302F70` | `RWglAdapter::v25` tick | Calls callback fn ptr at `[adapter+0x20]`. |
| `0x2B38F0` | frame callback (`this` = adapter) | Timing, then update, then present. |
| `0x2B2830` | **app update** (`this` = app) | Called with time scale in xmm1. Runs managers via globals `0x5F370C`, `0x5F3710`, `0x5F36D8`. Candidate sim step. |
| `0x302DF0` | `RWglAdapter::v23` present | Calls the draw callback. |
| `0x2B3520` | draw callback | |
| `0x302B50` | swap wrapper | Calls GDI32!SwapBuffers. |

Frame callback details (`0x2B38F0`):
- `[app+0x44]` = time scale: `1.0f` unless `[app+0xB9]` (variable-timestep flag) is set.
- After `appUpdate`, it stores the update's duration in `[app+0xB0]` (float) - a free cost metric.
- `[app+0x08]` = adapter; it calls `adapter->v23` (present).

## Game modes

`LMode` vtable has 10 slots. `0x08A280` is an empty stub shared by most slots.
Overrides vs `LMode`/`LGameMode`:

| slot | LMode | battle | title | start_training |
|---|---|---|---|---|
| 0 | stub | `0x0DA290` | `0x14AE90` | `0x145EC0` |
| 1 | stub | `0x0DB850` | stub | `0x0D9CD0` |
| 4 | `0x0A6DE0` | `0x0DBC50` | `0x14B840` | `0x1463C0` |
| 7 | `0x0A6D20` | `0x0D8530` (LGameMode) | same | same |
| 8 | `0x0A6D20` | `0x0D8550` (LGameMode) | same | same |
| 9 | `0x0A6D40` | `0x0D5B60` | `0x0D4BC0` | `0x0D5350` |

`LGameMode_battle` vtable RVA `0x5441C4`; constructor references it at `0x0D3FAF`.
**Slot 4 (`0x0DBC50`) is the battle per-frame update - confirmed in training:
exactly 1.00 call/frame, called from `0x091A8E`.** Signature: thiscall, no
stack args, int result (`call [vtbl+0x10]; cmp eax,1`). Hooked in
`src/mod/battle.cpp`.

Call chain (stack scan inside the hook):
`appUpdate 0x2B2830` -> `0x2B2D24` -> fn containing `0x0917DC` -> mode dispatcher
(`call [vtbl+0x10]` at `0x091A8C`) -> `battle::v4`. Current mode object is the
global at RVA `0x5F0878`. Return value 1 = mode finished (caller then calls
mode `v1` and `v9` and switches modes); 0 = keep running.

Cost: battle update averages **115-195 us/frame** in training (game-measured
whole appUpdate `[app+0xB0]` reads ~500-2500, likely us). Re-simulating 8
frames of battle update fits easily in a 16.7 ms frame.

## Input latch

`RInput::update` at `0x2CA560`, `void __thiscall(this)`, one call per RInput
object per frame, from `appUpdate` at `0x2B2BB8` - **before** the mode update
(`0x2B2D24`). Other callers: `0x1970BB`, `0x197154`, `0x197239` (unexplored).

RInput layout (partial):

| Offset | Meaning |
|---|---|
| `+0x14` | buttons newly pressed this update (`cur & (cur ^ prev)`) |
| `+0x18` | buttons released this update |
| `+0x1C`, `+0x20` | auto-repeat / hold-timer bits |
| `+0x2C...` | per-button repeat counters (two arrays, +0x80 apart) |
| `+0x1B4` | current state, 0x34 bytes: dword button bitmask, then analog floats |

Update flow: copy previous state -> poll device (`0x2CA770`) -> `v14`
(`[vtbl+0x38]`, a no-op for `RDefaultInput`, overridden by `RNetInput` at
`0x2F7DF0` to substitute network input) -> compute edges.

`RDefaultInput::v12` (`0x300420`, `ret 4`) is the raw pad/keyboard read that
fills a state struct: button bits `0x1..0x80000000`, analog at `+8..+0x1C`.

**Rule for rollback / frame stepping:** the latch must run exactly once per
simulated battle frame. Skipping sim frames without skipping the latch loses
press edges (found via F6/F7: held button showed in input history but no
attack came out). `src/mod/battle.cpp` gates the latch with the battle step.

**Observed 1-frame input delay (2026-11-26, verified in training):** with the
gate in place, a button held while paused shows up in the input history *and*
the attack comes out on the **second** F7 step, not the first. So the battle
acts on input one sim frame after the latch picks it up. Likely the game's
native 1f input buffer (input latched at sim frame N is consumed at N+1), but
not yet proven - the other latch callers (`0x1970BB`, `0x197154`, `0x197239`)
could also run after the battle update. For rollback this only needs to be
consistent: input for frame N must always be latched before step N, and
saved/restored with the state, including whatever 1f buffer holds it.

## Memory (F4 one-frame diff, training mode)

- 1.83 GB writable committed, ~1360-1600 regions. Biggest: an 850 MB private
  block (game heap arena?) and a 98 MB private block.
- Per frame only **~7.5-8 MB (1900-2000 pages) changes, in ~75 regions**. Much of
  that is driver/overlay/audio (nvoglv32, gameoverlayrenderer, mapped GPU
  buffers, two 4 MB blocks with 130 and 617 dirty pages).
- Game-heap dirty pages per frame: ~500 in the 850 MB block, ~120 in the 98 MB
  block, plus game.exe .data (~9 pages).
- Conclusion: a blind full snapshot is ~GB-sized - too big. Savestate must
  target the game heap(s) + .data, ideally only the battle-related allocations.

## RNG

During battle, a global `RRandomXor32` in `.data` at RVA `0x5E2428` gets
`v11` (`0x34F790`) called 25-40x per frame from `0x2DA460`. A second instance at
`0x5E243C` is used rarely. Both must be part of any savestate.

## Other classes of interest

| Class | vtable RVA |
|---|---|
| ObjectManager | `0x55C460` |
| LObject | `0x55BEAC` |
| LCharacter (283 vfuncs) | `0x556460` |
| RRandomXor32 | `0x564828` |
| RInput | `0x564860` |
| RNetInput | `0x565F50` |
| NetPlayManager (primary) | `0x5563F0` |
| RHeap / RFreeSizeHeap | `0x563AC8` / `0x566444` |
| RTask | `0x565EEC` |
