# Blade Strangers reverse-engineering notes

Reference tables and raw findings. For the narrative (what was built, why,
and what went wrong), see [development-history.md](development-history.md).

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

## The game's own netplay (Phase 6 research, 2026-11-27)

Static analysis only (no online match observed yet). Online play is
**delay-based with stalls**, on Steam lobbies plus Steam P2P:

- **Transport and matchmaking:** `RMatchmaker` (Steam lobbies: `LobbyCreated_t`,
  `LobbyMatchList_t`, `LobbyEnter_t`, `GameLobbyJoinRequested_t` invites),
  `RSessionManager` (`SteamP2PSession`, `P2PSessionRequest_t`,
  `P2PSessionConnectFail_t`; threads `Receiver`, `PingSender`, `PingHandler`,
  `RequestHandler`, `SessionHandler`). steam_api.dll is a delay-load import;
  interfaces come from `SteamInternal_CreateInterface`.
- **Netplay object:** built at `0x08F2A2` (ctor `0x195380`), pointer in
  globals `0x5F091C` and `0x5F0920` (0 when not online).
- **Per frame:** `GameApp::v7` (`0x091720`) checks `[0x5F091C]`. If set, it
  calls the netplay tick `0x1979F0` **before** the mode update `0x091800`, so
  in the same unit our rollback hooks.
- **Stall:** when the tick returns false (remote input missing), v7 sets the
  global update mask `0x61F78C` to `0xFF000002`, and the mode update runs with
  every object frozen. Readers test `[obj+0x70] & mask`, e.g. `0x0CBDB0`. The
  normal masks (pause, hit-stop) are `0x5F369C` and `0x5E234C`. The mask is
  reset to 0 after the mode update.
- **Input:** the tick calls `0x196CC0` (from `0x1982D7`), which loops over 4
  slots. Slot i is an `RNetInput` at `net+0x1774+i*0x378`. The function:
  - writes the slot's 0x34-byte state at `+0x318`;
  - calls `RInput::update` (`0x2CA560`) on it. These are the unexplored latch
    callers `0x1970BB`, `0x197154` and `0x197239`.

  `+0x374` = 2 means two states are latched in one tick (a catch-up). The
  local raw state lives at `net+0x2DC0`. Button bits are remapped by
  `0x196C60` through the table at `0x49108C`.
- **`RNetInput` (vtable `0x565F50`, size 0x378, ctor `0x2F7D10`):**
  - v14 `0x2F7DF0` copies `+0x318` (0x34 bytes) into the poll result instead
    of reading a pad;
  - v10 `0x2F7DC0` clears it.

**For the mod:** don't reuse this path. It stalls the whole game on late
input, and its frame/ack bookkeeping (`net+0x2558`, `+0x2560`, `+0x5BF0`)
would fight our rollback. Plan: run the offline versus mode (already
deterministic and rollback-tested) and substitute the remote player's input
at the latch. Steam lobbies and P2P are worth reusing *as a transport*
(NAT traversal, relay, friend invites) through our own steam_api calls.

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

## Heaps

Created as locals of the startup function (render/main thread stack, around
`0x29AF59`). Arenas come from `0x2ED8B0(size)` (malloc-like, 128-byte aligned),
then `RFixedSizeHeap::init(id, base, size)` at `0x2FF5A0`. The allocator control
data (TLSF-like, `0x208` overhead check) lives **inside** each arena.

| id | name | size | per-frame dirty pages in battle |
|---|---|---|---|
| 0 | Main | 96 MB (`0x06000000`) | ~120 |
| 1 | Device Heap | 832 MB (`0x34000000`) | ~500 |
| 2 | BGM | 64 MB | - |
| 3 | RANI Anime Data | 384 MB (`0x18000000`) | - |
| - | "Secret/PC-Only" (`RFreeSizeHeap`, vtable `0x566444`) | no arena | ? |

`RFixedSizeHeap` (vtable `0x566400`): `+0x08` CRITICAL_SECTION (alloc lock),
`+0x30` id, `+0x34` arena base, `+0x38` arena size. Found at runtime by
scanning the render thread stack (`src/mod/savestate.cpp`).

Globals set up in the same function: `0x5F370C`, `0x5F36D8` (app object),
`0x5F3718`.

## Savestate v1 (`src/mod/savestate.cpp`)

Snapshot = Main arena (96 MB) + game.exe `.data`/`.bss` (~400 KB), copied under
the Main heap lock, between frames, battle only. CRITICAL_SECTIONs found inside
the snapshot are kept live on load (restoring stale lock state could deadlock).
Not included yet: Device Heap, other heaps, CRT/process heap, heap objects.

`RFixedSizeHeap` alloc (`0x2FF6D0`, vfunc 1, `ret 8` = (size, align)): takes
the heap lock, calls TLSF (`0x359DD0` for align <= 8, else `0x359B70`) with the
control block at `[heap+0x3C]`; **if allocation fails it loops `Sleep(100)`
forever while holding the lock**. Any allocator corruption after a load shows
up as a silent freeze, not a crash.

Bug history:
1. Lock scan used one `VirtualQuery` per candidate pointer -> minutes-long
   freeze on F1. Fixed with a readable-page bitmap.
2. A loose "CRITICAL_SECTION with DebugInfo == -1" heuristic matched ~2,100
   spots in the Main arena (TLSF bitmaps/list heads). Keeping those live on
   load mixed allocator states: first a call into freed memory (`0xDDDDDDDD`),
   then a permanent freeze in alloc.
3. "Strong" matches (DebugInfo->CriticalSection == cs) were 1,638 doubly-linked
   list nodes (`next->prev == self` has the same shape) -> crash on F2 again.
   Now nothing is trusted by shape: a candidate keeps its live bytes only if
   the live or the snapshot copy looks held by a thread that exists in the
   process (Toolhelp thread list) and isn't the render thread.

4. With locks fixed, F2 crashes in **audio**: XAudio2's thread
   (`XAudio2_7.dll+0x2CC02`, null read) and the render thread in the audio
   channel update (`appUpdate 0x2B2AB6` -> `0x2FE910` -> `0x358630`, `inc
   [null+0x3C]`). Root cause: Main holds live audio state (manager, 32
   channels, per-sound objects) that XAudio2 - outside the snapshot - points
   into. Rolling Main back desyncs the two.

## Allocation model (allocprof F5 report, training, 2026-11-26)

- `operator new` `0x29CAF0` (`__fastcall size`): if heap context `[0x5F3718]`
  is enabled, `ctx->current->v1(size, 4)`, else CRT malloc. `operator delete`
  `0x29CB50`: frees via current heap if in its range, else CRT free.
  Heap context also holds an array of heaps: `[ctx + idx*4 + 4]`.
- `RFixedSizeHeap` v1 alloc `0x2FF6D0` (size, align), v2 free `0x2FF780`,
  v3 realloc `0x2FF7F0` (ptr, size, align); TLSF create `0x359CE0`, malloc
  `0x359DD0`, memalign `0x359B70`, free `0x35A0C0` (all `__fastcall`, tlsf
  control first).
- **Per-class fixed-size object pools**: descriptors in `.data` (34 found by
  `tools\pools.ps1`), grown by `0x29CE30`: `+0x00` CRITICAL_SECTION, `+0x1C`
  heap index, `+0x20` chunk list, `+0x24` align, `+0x28` element size, `+0x2C`
  per chunk, `+0x30` total, `+0x3C` free list. Chunks come from Main at boot
  (24.5 MB, caller `0x29CED8`).
- One 60-frame window of battle steps wrote only **~247 KB of distinct Main**
  memory, ~24 MB of which spans boot-time pool chunks (biggest: `0x616128`
  12 KB x 1024, `0x61ED68` 4344 B x 2048). Battle-time `new` from inside the
  step: ~495 live blocks / 1.3 MB.
- **The battle step allocates/frees from shared engine pools**, including
  `RSceneNode` (`0x61EDD0`), `RMesh` (`0x61DFE8`), `RNode` (`0x61E978`) and
  `RSoundData` (`0x61EFD8`) - their free-list heads are in the step's `.data`
  write set. A few allocations inside the step hold the audio lock
  (callers `0x2FE096`, `0x2FE8C1`, `0x2FE430`). Game logic, scene graph and
  audio are intertwined: there is no separable "sim-only" object set.
- `.data` written by the step: ~50 small ranges (~2.5 KB), mostly pool
  descriptor heads plus per-player-looking blocks at `0x5FB500` and
  `0x602104` (similar layouts), RNG at `0x5E242C`.
- Churn: ~160 Main allocs/frame outside the step (render), ~60 inside.

## Frame pacing and latency (2026-11-26)

- Pacer object: global `0x5F36AC`. `+0x20` mode (1 = rely on V-sync, no
  sleep; 2 = timer), `+0x30`/`+0x58` last frame timestamps (us), `+0x60`
  target fps (60). The game starts in mode 1 and switches to mode 2 after
  boot.
- Mode 2 sleeps in `frameCallback` before the update:
  `Sleep((int)(16.67 ms - elapsed))` via the wrapper `0x2C9DB0`
  (`__fastcall ms`), call sites returning to `0x2B3999` and `0x2B3A1A`
  (clamped branch). Integer ms sleeps -> frame start jitter.
- Timer: `0x2C9EE0` returns microseconds (QPC based).
- The game runs **windowed (1280x720)**, swap interval 1 (V-sync on), but
  `SwapBuffers` returns in ~0.4 ms: DWM composes the window and V-sync does
  not hold frames. **Forcing pacer mode 1 in a window made the game run at
  ~1000 fps** (game logic would run ~16x fast) - V-sync pacing is only safe
  fullscreen, and the mod refuses it when windowed and falls back if frames
  come faster than 15 ms.
- CPU cost is tiny: input read -> SwapBuffers call ~2-3 ms; whole update
  0.3-0.7 ms; battle step ~0.1 ms. Sluggishness is display-pipeline latency
  (DWM composition + V-sync queueing + the game's 1-frame input buffer), not
  performance.
- Measured in fullscreen (player switched in game options): frame interval
  p95 ~19 ms (vs ~22.5 ms windowed). Fullscreen + glFinish: p95 16.8 ms,
  i.e. glFinish blocks until vblank there (V-sync really holds frames), but
  5-9 doubled frames per 300 from the game's timer drifting against the
  refresh - which V-sync pacing (mode 2) removes. glFinish **windowed** made
  pacing worse (10-57 missed of 300): keep it off when windowed.
- Fullscreen + V-sync pacing + glFinish, once settled in battle: exactly
  16.67 ms/frame, p95 ~17.0 ms, 0-2 missed of 300 - the best result. But in
  the first minute it missed 37-69 refreshes per 300 (~50 fps, so the game
  ran ~15-20% slow). V-sync pacing ties game speed to refresh hits, so the
  mod now checks every 60 frames and falls back to precise if the average
  leaves 16.0-17.3 ms. F9/F10 beep to report the mode.
- The game boots windowed even when fullscreen is selected; the mod re-checks
  the window on every pacing mode change.
- Mod options (`src/mod/pacing.cpp`, `src/mod/latency.cpp`): `[pacing]
  mode` 0 game / 1 precise timer (exact 16.667 ms schedule) / 2 V-sync
  (fullscreen only), F10 cycles; `[latency] finish=1` glFinish after swap, F9
  toggles. Latency stats every 300 frames in `bsmod.log`.

## Audio

- Audio manager: global `RVA 0x5F3710`. `CRITICAL_SECTION` at `+0x108`, taken
  by every audio method (`0x2FDxxx`-`0x2FExxx`). 32 channel pointers at
  `+0x88`, updated each frame from `appUpdate` (`0x2B2AB0` loop) via
  `0x2FE910`.
- `XAudio2Implementer` (vtable `0x566390`, built at `0x2FE0B1`) implements
  `IXAudio2VoiceCallback`, so XAudio2's thread calls back into game objects.
- Per playback, a channel (`ch`) creates an `XAudio2Implementer` (0x38 bytes,
  `new` at `0x2FE091`) stored at `[ch+0x28]`; its `IXAudio2SourceVoice*` is at
  `[impl+0x10]`. XAudio2's thread calls its vfuncs 4 (`0x2FDC40`) and 6
  (`0x2FDC20`) - callbacks into Main.
- **Channel stop `0x2FE590`** (`thiscall(ch, unused)`, `ret 4`, callers push
  a dummy): under the audio lock, voice `Stop` -> `GetState` ->
  `FlushSourceBuffers` -> `DestroyVoice`, delete the callback (`0x2FDE10`),
  `[ch+0x28] = 0`, cleanup `0x2FEA10`.
- (Phase 3; replaced in Phase 5 by live audio, see "Live audio through
  saves, loads and rollbacks".) Savestate audio quarantine (`src/mod/audio.cpp`): stop all 32 channels
  before every save and every load, and hold the audio lock (taken before
  heap locks, matching the game's order) during the copy; the audio lock's
  own bytes are always kept live.
- Game-side sound classes: `RSoundData`, `RAudioBehavior` (`_fade`, `_stop`),
  `OggPacketStreamerForOggFile@sound@rr`.

5. With audio quarantined, the second load died with `0xC0000409` (fast
   fail): CRT `abort()` (`0x3FEFF5`), whose callers are mostly TLSF integrity
   checks (`0x358B..0x35A6`). Cause: Main objects own blocks in the other
   heaps; an object destroyed after the save frees its block there, the load
   resurrects the object, and its next free is a double free. Now all four
   heaps are snapshotted, heaps 1-3 only up to their high-water mark (tracked
   in the `RFixedSizeHeap` alloc/realloc hooks) plus the arena's last page
   (TLSF end sentinel). `abort()` is hooked to log its call chain.
   Scope measured: ~776 MB (Main 96, Device 538, BGM 22, RANI 119); save
   ~190 ms, load ~170 ms.
6. Next load: `C0000264` (STATUS_RESOURCE_NOT_OWNED) in the game's busy
   worker thread (`0x301B84` -> `0x3404AF` -> `0x340824`, the thread that
   burns ~1 core): it took a job-system lock in `.data` (~`0x61F514`) *during*
   the copy, which then wrote the saved "unlocked" bytes over it. Now every
   other thread is suspended (after taking the audio + heap locks) for the
   duration of each save/load copy.

7. With threads suspended, loads restore the sim correctly (user-verified:
   projectile state comes back). Visual bug: a projectile restored *after* it
   had died was invisible but still hit. Cause: render objects hold OpenGL
   object names; the game deleted them when the projectile died and memory
   restore can't bring GPU objects back. Fix: GL object journal
   (`src/mod/gljournal.cpp`) - while a savestate exists, `glDelete*` is
   deferred; save executes deferred deletes, load revives them and deletes
   GL objects created after the save; dropped when the battle ends.
   GL 1.1 `glGen/DeleteTextures` are IAT-hooked; the GLEW extension pointers
   (`glGen/Delete{Buffers,VertexArrays,Framebuffers,Renderbuffers}` + ARB/EXT)
   are found by value in `.data` and redirected (one each). Known gap: GL
   object *contents* changed after a save (sub-uploads) are not restored.

8. User-verified: projectiles render correctly after F2 with the GL journal.
   New crash: F1 pressed in the middle of training mode's **restart** (1,857
   GL deletes pending at that save), then F2 -> render thread read
   `0xCCCCCCCC` at `0x30C64D` (chain through `0x0D1B47` -> `0x1B4CFB` ->
   `0x238D98` -> `0x1EAFEB` -> alloc/CRT code). A snapshot of a half-done
   transition is not restorable. Fix: `src/mod/stability.cpp` refuses save and
   load for 30 frames after any frame with heap allocations from non-render
   threads, > 40 GL objects created/deleted, or > 1500 heap allocations (one
   low beep + log line with the reason).

9. User test of the stability gate: transitions refused as intended (restart:
   "2376 heap allocations in one frame"), but the GL threshold of 40 also
   refused ordinary moves (~96 GL objects/frame) -> raised to 250. Crash after
   two loads 200 ms apart: battle step (`... 0x0D1B47 -> 0x1B4CFB -> 0x238D98
   -> 0x1EAFF9 -> 0x0CD245 -> 0x0CD946`) read a data blob in Main whose table
   offset was garbage (`0x61005010`). Likely cause: an engine task suspended
   halfway. Task system: threads run their queued tasks via `0x3407C0`
   (`thiscall(threadRecord)`, task->run at `[task+4]`, `0x3408C3`); thread
   registry lock `.data 0x61F514` with records in `[0x61F52C, 0x61F530)`,
   lookup `0x340440(tid)`. The busy worker thread is a message-pump loop
   (`0x301B70..0x301BCB`) calling `0x3407C0` nonstop. Fix: task gate
   (`src/mod/taskgate.cpp`) - every `0x3407C0` call holds an SRW lock shared,
   save/load try to take it exclusive for up to 100 ms (else refuse).

10. Load with the pause menu open -> call through null at `0x09142A`
    (`top->v5` of the sub-mode stack), from `appUpdate 0x2B2B0C`. The game
    manager holding the sub-mode stack (`+0x7AC` begin / `+0x7B0` end) was at
    `0x0077E514`: **on the render thread's stack** - the app/manager objects,
    like the heap objects, are locals of the startup function. The heaps were
    restored, the manager was not, so it still listed the pause menu. Fix:
    snapshot the startup frame = render-thread stack above the slot holding the
    run loop's return address `0x29BA85`, up to StackBase (~16 KB). Heap locks
    (in that frame, held by us during the copy) are always kept live.

11. User-verified: with the startup frame in the snapshot, loads with the pause
    menu open/closed work (a save taken with the menu open correctly restores
    the menu). Remaining: some UI text ("Combo Damage", "Max Combo Damage", an
    input-display icon) garbled after F2 - glyph/UI cache textures updated in
    place via `glTexSubImage2D`; bookkeeping restored, GPU pixels not. Fix:
    `src/mod/texbackup.cpp` IAT-hooks `glTexImage2D`/`glTexSubImage2D`
    (imported directly); while a savestate exists, the first update of an
    existing texture reads level 0 back (`glGetTexImage`, game's format/type,
    pixel-store and PBO bindings neutralized); load re-uploads backups.
    Not covered: render-to-texture via FBO, compressed/3D textures, mip levels.

12. With texture backups (4-16 textures, 20-60 MB per load - the game also
    updates sprite textures in place), the HUD once drew whole UI atlas pages
    (button icons, digits, portraits) instead of bars/text. Hypothesis: the
    game caches GL state on the CPU (bound texture etc.) and skips redundant
    calls; a load restores the cache, not the real GL state (and the texture
    restore rebinds textures). Fix: `src/mod/glstate.cpp` captures the real GL
    state at save (per-unit 2D texture bindings + enables + texcoord arrays,
    active/client-active unit, array/element buffers, VAO, program, FBO, RBO,
    blend/depth/cull/alpha/scissor/stencil/fog/lighting enables, blend funcs,
    depth func/mask, cull/front face, alpha func/ref, matrix mode, viewport,
    scissor box, vertex/normal/color client arrays) and restores it last on load.

13. User report: after F2 the HUD is garbled for ~10 frames, then correct; and
    the HP bar keeps showing the post-save (reduced) value after loading a
    full-HP state until the next hit. Hypothesis: HUD geometry lives in GL
    buffers rebuilt only when a value changes; restored HUD thinks the buffer
    holds save-time geometry. Fix: `src/mod/bufbackup.cpp` patches the GLEW
    pointers for `glBufferData`, `glBufferSubData`, `glMapBuffer`,
    `glMapBufferRange` (+ARB, one each); while a savestate exists the first
    modification of an existing buffer reads it back (`glGetBufferSubData`),
    a load re-uploads via `glBufferData` on `GL_ARRAY_BUFFER`.

    User-verified: HP bar and HUD correct after F2. ~120 buffers / ~650 KB
    restored per load.

### Savestate v1 status (2026-11-26): working in training mode

Verified by the user: sim state, projectiles (logic + rendering), pause menu,
training restart (refused mid-transition), rapid repeated loads, HUD/HP bar.
Per save: ~779 MB scope (.data, startup frame 15 KB, Main 96 MB, Device 541,
BGM 22, RANI 119), ~230 ms. Per load: ~210 ms incl. ~60 MB of textures and
~650 KB of GL buffers. Sounds cut on F1/F2 by design (audio quarantine).
Pieces, in load order: stop audio -> task gate -> audio + heap locks ->
suspend threads -> memcpy (locks held by other threads kept live) -> resume
-> GL journal -> texture backup -> buffer backup -> GL state.
Far too heavy for rollback (needs < 1-2 ms); Phase 5 must shrink it.

## Phase 4: determinism test (`src/mod/determinism.cpp`, F11)

Input record/replay at the input queue pop `0x2CA770` (`bool thiscall(queue,
State* out)`, `ret 4`; 5-slot ring of `0x34`-byte states at `queue+0x28`,
count `+0x24`, read index `+0x1C`, lock at `queue+0`, filled by another
thread). Runs: A record, B replay, C replay; page hashes of `.data`, startup
frame and Main after every battle step.

First run (120 frames, 24,683 pages): **~10 pages differ, flat for all
frames** - no divergence. B != C: `.data 0x5FA000`, two startup-frame pages,
a boot block (caller `0x08F28F`). A != B with B == C: `.data 0x617000`,
`0x61F000`, `0x620000`, a boot block (caller `0x2CCEDD`, input code). RNG
page and battle objects never differ. Next: 600-frame run with byte-level
diffs of the noisy pages.

Second run (600 frames): A != B with B == C stays <= 5 pages (save/load is
consistent), but **B != C grows from 9 to 446 pages** - two replays of the same
input diverge somewhere. Byte diffs at frame 0 show wall-clock time in memory:
a millisecond tick (`00C916xx` vs `00C94Bxx`) at `.data 0x5FA734`, in a block
from caller `0x34896D` and in the startup frame (plus other timestamps,
floats and 3-vs-2 counters there). Next run classifies every diverging page
by owner and by whether the battle step itself writes it (pre/post-step
hashes in run C).

Third run (600 frames, owner summary): 160 pages ever differed B vs C, **140
written by the battle step itself** - pool chunk (caller `0x29CED8`, 81
pages), sim allocations (`0x2A4528`, `0x2DB8B3`, `0x09B10D`, `0x08A3E4`), and
`.data` incl. the RNG page `0x5E2000`; sim pages start diverging ~frames
41-85. **The fight is not deterministic between replays.**

### Input queue vs. kernel semaphore (bug found by the determinism test)

After the test, D-pad/Start stopped working. The input queue (`0x12C` bytes:
lock, read idx `+0x1C`, write idx `+0x20`, count `+0x24`, 5x `0x34` ring at
`+0x28`) pairs with a **kernel semaphore of free slots** at `[queue+0x18]`:
producer push `0x2C27A0` does `WaitForSingleObject(sem, 0)` before writing;
pop releases. Replay skipped real pops -> semaphore drained to 0; a load then
restored the queue's memory to "empty" -> producer can never push again.
Fixes: replay still pops the real queue (into scratch); savestates always keep
the queues' live bytes (`DeterminismInputQueues`). The live `RDefaultInput`
objects (size `0x634`, vtable `0x563A88`) are 4 consecutive locals in the
startup frame.

### RNG

`RRandomXor32` = xorshift128, state at `+4..+0x10`; `v11` `0x34F790` returns a
float in [0,1) (x87); global RNG pointer `[RVA 0x5F36F0]`; generic "random in
range" helper at `0x2DA43F`. All generator slots (v2, v3, v6-v12) are traced
during the determinism test (first B/C divergence reported).

Fourth run (RNG trace): **RNG identical in all three runs** - 27,749 calls,
same callers, same states, none from other threads. D-pad/Start fine after the
test (queue fix works). Page diffs: A vs B max 34 pages, B vs C max 181 (181
written by the battle step). Run C was the slowest (it alone hashed before and
after each step) and differs from both -> hypothesis: the battle step writes
values that depend on real frame time. Next run hashes pre-step in all runs
(equal timing) and records clock reads made inside the battle step
(`src/mod/clockprobe.cpp`: game timer `0x2C9EE0`, QPC, timeGetTime,
GetTickCount, by caller).

Fifth run (equal timing in all runs + clock probe): **B vs C max 17 pages,
short-lived (5-15 frames)**, was 181. RNG identical in all runs (44,735
calls). A vs B differences with B == C: pool pages, i.e. memory released at
different frames. Clock reads inside the battle step (all three runs):

| Caller | Clock | Calls | What it is |
|---|---|---|---|
| `0x2C9EA9` | QPC | 567 | timer helper `0x2C9E90`, used by audio at sound start (`0x2FE042` stores it at `[slot+0x24]`) |
| `0x2FE454` | timeGetTime | 96 | audio channel code |
| `0x3589E4` | timeGetTime | 96 | `RAudioBehavior` ctor `0x3589C0` (vtable `0x57C49C`) stamps creation time at `+0x14` |
| `0x1A5B75`, `0x1A5BBA` | timeGetTime | ~90 each | wait loop `0x1A5B40`: stores the tick in `.data 0x5FA734`, pumps tasks / sleeps until async work is done |
| `0x3402D8`, `0x340378` | timeGetTime | 34 each | task system delays (delayed release) |

### Phase 4 conclusion (2026-11-27)

- **The fight simulation is deterministic** from a loaded state with the same
  inputs: identical RNG sequence/state over 600 frames, identical per-player
  `.data` blocks, page differences only transient and timing-related.
- Wall-clock time leaks into memory only via audio timestamps, task delays and
  a resource wait loop - affecting stored timestamps and when memory is
  released, not gameplay.
- For rollback: (1) desync detection should use the RNG state/sequence (or a
  virtual clock during the step) rather than raw memory hashes; (2) the wait
  loop `0x1A5B40` runs inside the battle step and may stall resimulation on
  async loads; (3) audio must be handled separately during resimulation.
- Side effect found and fixed: input queues pair with a kernel semaphore
  (see above) and must stay live across loads.

## Phase 5: incremental snapshots

- Arena allocator `0x2ED8B0` (`__fastcall size`) = `GlobalAlloc(GMEM_FIXED,
  size + 0x84)`, 128-aligned, raw pointer at `[result-4]`. The mod hooks it
  first thing at init (before the game creates its heaps - verified) and
  allocates the four arenas with `VirtualAlloc(MEM_WRITE_WATCH)`
  (`src/mod/arena.cpp`); `[result-4]` gets a marker.
- `src/mod/snap2.cpp`: sparse shadow of ever-written arena pages (others are
  zero), full shadows of `.data` and the startup frame; save = pages from
  `GetWriteWatch(RESET)` (arenas) or page compare (`.data`/frame), with
  before-images logged into a ring when older saves must stay reachable; load =
  revert pages dirtied since the latest save from the shadow, undo logs newest
  first, then `ResetWriteWatch`. Locks/queues kept live as before.
- F1/F2 use snap2 (ring 1) automatically when the arenas have write-watch.
- Baseline (first save of a battle): ~308k ever-written pages, 1.2 GB shadow,
  ~405 ms. Later saves: ~400-650 dirty pages per frame (96 MB Main ~230-260,
  832 MB Device ~170-400, `.data` ~8, frame ~3; BGM and RANI arenas 0).
- Bugs fixed on the way: (1) regions registered with the game's arena pointer
  (+0x80) instead of the page-aligned VirtualAlloc base - every "page"
  straddled two real pages, first F2 crashed; (2) `FindLocks` crashed when other
  threads freed memory during the ~0.5 s scan (stale readable-page map) - reads
  are now SEH-guarded and the crash logger ignores faults inside the mod.

### Rollback stress test (F12, `src/mod/rollback.cpp`)

Save into a ring of 8 every battle frame; every 60 frames load 7 saves back
and re-simulate those frames at once with their recorded input-queue pops
(saving along the way), then continue. Each frame's RNG calls are fingerprinted
(slot, caller, state) on the live run and compared on re-simulation.

**RNG is shared between sim and rendering.** First run: 222 of 259
re-simulated frames mismatched - never the first re-simulated frame, always
the ones after it. The battle step makes ~11-12 RNG calls per frame, but the
determinism test saw ~73 calls per frame in total: the rest come from outside
the step (effects/particles while drawing) on the same `RRandomXor32` object.
Live, those advance the RNG between steps; re-simulation draws nothing, so the
state drifts from the second re-simulated frame on. The F11 test could not see
this because every run rendered identically.
- Fix: while F12 is on, RNG calls made outside the battle step are redirected
  to a private copy of the object (`RollbackRngRedirect`; the RNG thunk swaps
  the saved `ecx`). `RRandomXor32` is 0x14 bytes (vtable + xorshift128 state
  `+4..+0x10`), so a copy works with the original vtable. Only one object is
  ever used outside the step (~1,700 redirected calls per 60 frames).
- Result: **0 mismatches** over 224, 280 and 287 re-simulated frames in three runs.
- Input replay now matches recorded pops per queue and hands each out once,
  in any visit order.
- For netplay: render-side randomness must stay off the sim RNG permanently
  (not only during F12), or both peers must render identically.

**Save cost** (per-frame ring save, averages):

| Step | First run | Toolhelp fix | Now |
|---|---|---|---|
| Thread list (Toolhelp snapshot of every thread on the system) | 28 ms | 0 (merged) | 0 |
| Suspend other threads | 30 ms | 1.5-1.8 ms (`NtGetNextThread`) | 0 (saves don't suspend) |
| `GetWriteWatch` x4 arenas | 4.6 ms | 1.7 ms (small buffer) | ~0.6-1 ms (high-water bound) |
| Page copy + `.data`/frame compare | 0.6 ms | 0.6 ms | 0.6-1.0 ms |
| **Total save** | **63 ms** | **4.5 ms** | **1.8 ms** (max ~6) |
| Load 7 back | 66 ms | 10-12 ms | 6-7 ms (2 ms suspend + 5 ms restore) |
| Full rollback (load + 7 re-simulated frames + saves) | 520 ms | 38 ms | **~14-20 ms** (later ~16 ms with full-frame replay) |

- **`GetWriteWatch` buffer:** each call had a ~0.75 ms fixed cost. It came from
  the output buffer, sized for every page of the largest arena (~850 KB), not
  from the reset (resetting only the changed span made no difference). Queries
  now run in chunks of 8,192 entries. What remains scales with the queried
  range (~1.2 us per MB).
- **Query range:** each arena is queried from its start up to the heap
  high-water mark + 256 KB, plus its last 16 pages (TLSF end sentinel); about
  800 of 1,376 MB in total. Things that did not work on the way:
  - "Highest page written before the baseline": nearly every arena page has
    been written once before a fight (probably cleared at startup), so it is
    always the end of the arena. Two tail sizes (16 and 256 pages) each just
    moved the last written page to below the tail.
  - "Largest never-written gap": only 10-14 pages per arena; Main has none.
  - Pages above the high-water mark were written once but are never written
    during a fight: every 120th save queries the whole arena to check this.
    0 hits over many runs. If a check ever finds one, that arena goes back to
    full queries for the session ("LIMIT TOO LOW" in the log).
- **No thread suspension on saves:** an incremental save holds the heap and
  audio locks with the task gate closed and only reads game memory, so it no
  longer suspends the other threads (`[savestate] suspend_on_save=1` brings it
  back). Query and reset are now one atomic call (`WRITE_WATCH_FLAG_RESET`):
  with threads running, a separate reset could clear a page written in
  between. Loads and the baseline still suspend. 0 mismatches over 791 and
  945 re-simulated frames, F1/F2 fine. One run showed ~730 changed pages per
  save in the 832 MB arena; with and without suspension it is ~330 in a
  comparable fight, so that was a busier fight, not other threads writing.
- **Single-pass load:** the first load reverted pages changed since the latest
  save, then undid the logs one save at a time, so a page the fight writes
  every frame was copied ~15 times in a 7-frame rollback. Now each page's
  final source is worked out first (`Region::mark`: the shadow, or the
  before-image from the oldest undone log containing it), then each page is
  written once (and its shadow, for logged pages). The list of touched pages
  is VirtualAlloc'd at baseline - loads run with threads suspended and must
  not call malloc. Load 11-15 ms -> 6-7 ms.
- **Bug: second baseline missed most of the arena (two crashes).** A baseline
  finds written pages with `GetWriteWatch(RESET)`, which only reports writes
  since the last reset. The first baseline of a session saw ~300k pages; a
  second one (F1 then F12 changes the ring size, or a new fight) saw ~7,600.
  Pages it missed counted as zero, and the first time one was reverted, zeros
  went over live objects (null vtable crashes during the battle step). These
  crashes were first blamed on the single-pass load and then on unsuspended
  saves; F12 had always been the first save of a session before. Fix:
  `snap2.cpp` keeps a per-arena "ever written" map for the session (filled
  from each snapshot's shadow slots on drop), and every baseline copies those
  pages too. A baseline that runs out of shadow memory now aborts instead of
  silently leaving pages out.
- **Faster loads:** page restores are split across this thread and 3 helper
  threads (each page is distinct), and thread suspension issues every
  `SuspendThread` first and waits (`GetThreadContext`) afterwards. Load
  ~6.5 ms -> ~4-6 ms (suspend 2.0 -> 1.2 ms; restore ~1/3 faster per page,
  memory-bound). The same helper threads run the four arenas' write-watch
  queries in parallel (1.0 -> ~0.75 ms). They are created at startup and never
  suspended by a savestate.
- **Freeze: lock restored as held.** With saves not suspending threads, a save
  can capture a critical section while another thread holds it; a load then
  restored "held" and the main thread waited forever in `EnterCriticalSection`
  (at `0x09157B`, lock at `[[0xA1F7C0]+4]+0x130`). Fix: before a load the live
  state of every lock candidate is noted; any lock that was exactly free
  (-1 / 0 / no owner) gets those three fields set back to free after the
  restore. Only those fields are written, so list nodes that look like locks
  are untouched.
- **Drawing-side RNG copy in every fight** (`[rollback] render_rng=1`): RNG
  calls outside the battle step, inside a fight, use the private copy always,
  not only under F12 (netplay needs it). Menus and character select use the
  game's generator. One fight: ~100k redirected calls.

### The rare desync: the rollback unit was too small

Symptom: about 1 rollback in 100-240 had a few re-simulated frames whose RNG
calls differed from the live run, always in the last 1-3 frames of the
window, with identical RNG state at the frame start, identical inputs and no
clock reads. Signatures seen: one extra `LCharacter` vfunc 9 call per frame
(an extra `LEffect` in the update list), an extra projectile
(`LShot_nic_quo_polar_star`, `LShot_Common02`), a character acting only in
re-simulation, 4 extra rolls (ranges 10000, 10000, 30, 1) live only.

Ruled out along the way, with diagnostics that stay in the F12 test:
- **Input:** pops are now recorded up to 64 per frame (none were lost at 16).
  ~4 extra empty pops per frame come from outside the latch (one per queue,
  right after the latch empties it, live only) - harmless.
- **Clock:** inside the step only `QueryPerformanceCounter` at `0x2C9EA9`
  (~2 per frame, same live and re-simulated) and a few `timeGetTime` reads per
  fight (audio timestamps, `0x291A2E`, `0x29209E`, `0x29246E`).
- **Training mode:** happened in Versus vs CPU too.

Found with an `LEffect` ctor/dtor trace (`0x2364A0` / `0x236690`), per-call
caller objects, and a "pages written between frames" report (pages a save
finds changed that the preceding step did not write):
- The extra RNG call came from `LDisplayAfterImage` (character `+0xCE8`): its
  tick `0x22CAE0` draws a fight random number when jitter floats `+0x23C` and
  `+0x240` are both non-zero.
- Those are zeroed by `0x22C240`, which runs ~14 times per frame **between
  frames**, from **`GameApp::v8` (`0x092400`)**: a per-object update over the
  object table (vfuncs 1 and 14 of every object) that appUpdate calls after
  the mode update.
- appUpdate (`0x2B2830`) per frame: input latch, task pump (`0x340440`,
  `0x3407C0`), **`GameApp::v7` (`0x091720`, mode update)**, `GameApp::v6`
  (`0x092340`, only a frame counter at `0x6202A0` for a power-saving
  `Sleep(2)`), **`GameApp::v8`**, then a callback pump (`[0x9EFD34]`). v7 runs
  `0x099AB0`, `0x099650`, two objects' vfunc 5 and `0x1979F0` besides the
  battle step (via `0x091800` -> battle v4).

Fix: **the rollback unit is now GameApp::v7 + v8**, not the battle step. The
F12 driver hooks v7: save before it, and each re-simulated frame replays the
recorded latch, then the whole v7 (battle step inside, RNG fingerprint taken
there), then v8 with the argument the live frame passed (`ret 4`, one float).
Task pump, callback pump, input pumping and drawing are not replayed.
Result: **0 mismatches over 861 rollbacks / 6,027 re-simulated frames** in 7
Versus fights (old rate ~1 per 150 rollbacks: ~0.3% chance by luck).
A 7-frame rollback is ~16 ms (re-simulating 7 full v7+v8 frames ~11 ms).

Still running in every F12 test (diagnostic cost ~1.5 ms per frame): RNG
call lists with callers, clock reads per step, input pop counts, `LEffect`
lifetime, afterimage reset callers, pages written between frames.
`[rollback] auto_test=1` starts the test 1 s into every fight.

### Live audio through saves, loads and rollbacks (2026-11-27)

Before: every save and load stopped all 32 channels (Phase 3 quarantine),
music included. Now (`[savestate] audio_private=1`, `audio_live=1`):

**How the fight plays sounds** (probe over normal fights, F12 off):
- `0x2F5D50` play on channel: `thiscall(mgr, idx, RSoundData*, ?, ?)`,
  `ret 0x10`, returns bool, floats in xmm2/xmm3. No handle comes back.
- Nearly all starts happen inside the battle step: `0x2988A4` (channels
  6-13, hits/effects), `0x298D75` (channels 2-5, voices); channel 0 is music
  (`0x2984C4`, stopped by `0x2E709D`). ~1 start per 6 frames.
- Stops come from the audio system itself (`0x35897C`, end of sound),
  outside the frame update.
- **`RSoundData` (vtable `0x565270`) is created per play** by the fight
  (`0x298240`, called from dozens of character sites), in Main.
- Channel start `0x2FDE70` keeps the data at `[ch+4]` and increments its
  playing-instance counters `[data+0x3C]` and `[data+0x40]`; channel cleanup
  `0x2FEA10` decrements them (only if > 0, under lock `0x61F040`). The
  reference count is `[data+4]` under lock `0x61DEF0`; release = decrement,
  at zero call vfunc 0 with 1 (`0x2F5E07`).

**Where audio state lives:**
- Audio manager: a local of the startup function (startup stack frame), at
  `ebp-0x3BCC`; pointer arrays `+0x08` (play) and `+0x88` (stop) both point
  at 16 channel objects of 0x34 bytes, also in that frame; lock `+0x108`.
- Active audio behaviours (`RAudioBehavior_fade` / `_stop`, created by
  `0x358990`): list head/tail/count are `.data` globals `0x5EA7E8..0x5EA7F0`,
  walked every frame by appUpdate (`0x2B2A31`).
- Per-sound objects (XAudio2 callback `0x2FE096`, behaviours `0x2FE430`,
  `0x2FE8C1`) are allocated with the audio lock held.

**What the mod does:**
1. Main-heap allocations made while the current thread holds the audio lock
   come from the game's CRT `malloc` (`0x3FA430`) instead, with `[p-4]` = raw
   pointer: the game's `operator delete` frees any pointer outside the heap
   with CRT `free([p-4])` (`0x29CB98`), and the heap free/realloc hooks route
   such pointers too. ~2,000-3,600 blocks per fight. Snapshots never touch them.
2. A load keeps the manager (`[mgr, +0x120)`), the 16 channels and the
   behaviour list globals live (copied before the restore, written back after).
3. Every save advances an epoch; every sound start is stamped with it. A
   load (F2, or a rollback going `back` saves) stops only sounds started
   after the target save: in the restored timeline they have not happened,
   and their per-play sound data does not exist there.
4. Sounds playing at the target save that have finished since lost their
   cleanup to the restore. After the load (threads running again) the mod
   replays it on their sound data: both instance counters decremented, then
   the reference released with the game's own logic.

Failed attempts on the way (rollbacks keep newer sounds since 2026-12-23, below):
- Keeping every sound playing and writing live reference counts back after
  the restore: heap corruption (`0x298CE1` -> ... -> heap free writing past
  the arena end) and a worker calling freed memory. Objects that did not
  exist at the save got written to.
- Stopping nothing, keeping newer sounds and giving their references back
  (vtable-checked): same crash. The per-play data is in the restored heap.
- Behaviour list not kept live: crash in appUpdate at `0x2B2A40` walking
  freed behaviours.
- Without step 4, characters' voices faded out within one or two F12 fights
  and stayed gone (voices wait for the instance counters).

Result (2026-11-27): 4 F12 fights in a row, voices 328 / 518 / 515 / 354 starts, no
crash, 0 desyncs in 603 rollbacks. **Sounds through rollbacks (2026-12-23, `[savestate] audio_keep_newer=1`):**
a sound started since the target save plays on. Before the load its channel
(`+4` data, `+8` = data `+0xC`) and voice object (`+4`) are pointed at a private
copy of the `RSoundData` and of the two objects at `+0xC` / `+0x10`; the
samples (`[[data+0x10]+0x10]`, length `+0x24`) lie in banks loaded at the fight
start. A re-simulated start of the same samples hands the channel the new
object with its references and counters (`+0x3C`, `+0x40`); one already heard
to the end is dropped; the rest is stopped after the re-run. `0x2F5D50` takes
its sound data by value: skipping it must release that reference. A channel is
free (`0x2F59C0`) when `[ch+4]` is 0.

Also: `[hotkeys] pad=1` - right stick click = save, left stick click = load
on any XInput pad.

### GPU state under rollback (2026-11-27)

The F12 ring restores GL object lifetimes (journal, per save generation) and
GL state (per ring slot), but not texture/buffer *contents*: the F1/F2
backups (`texbackup.cpp`, `bufbackup.cpp`) handle one save, and ring support
would mean reading back textures the game rewrites every frame (glyph
caches). User check of F12 fights with HUD-heavy play (combos, supers,
projectiles, damage display): **no visible glitches** - the HUD and text
rebuild whenever a value differs from what was last drawn. Nothing more is
needed for rollback.

### F12 diagnostics switch

`[rollback] diagnostics=0` (default) turns off the desync-hunt traces: caller
stack walks per RNG call, `LEffect` and afterimage traces, clock and
outside-latch input traces, and the pages-written-between-frames report.
The RNG check, save/load timings and audio stats always run. With it off:
save ~1.2-1.6 ms (max ~3-5), 7-frame rollback ~12-22 ms (re-simulating 7
full v7+v8 frames is 8.6-14 ms), 0 desyncs in 142 rollbacks.

Tools: `tools\threadsnap.ps1` suspends each thread of the running game for a
moment and prints EIP + call chain (works while the game is frozen).

## Phase 6: netplay findings (2026-11-27)

### Input path (offline versus)

- **Player → input object:** `app = [0x5F0860]`; `[app+0x9E0] != 0` means no
  input (demo/CPU); `settings = [app+0x9E4]`; slot P1 = `[settings+0x994C]`,
  P2 = `[settings+0xE7F4]`; object = `[[0x5F36D8] + 4 + slot*4]` (the
  non-online branch of `0x195170`). With a pad and a keyboard: P1 slot 1, P2
  slot 0.
- **Device read:** the input thread (`0x2C26F0`) builds each new state with
  `RDefaultInput::v12` (`0x300420`, `thiscall(this, out, prev)`, `ret 8`)
  from the last queued state, or (queue empty) from the object's current
  state `+0x1B4`. It pushes one state per poll if a slot is free
  (`WaitForSingleObject(sem, 0)`), else drops it.
- **Directions are button bits:** e.g. left `0x44000`, right `0x88000`, down
  `0x110000`; the floats at `+0x0C..+0x1C` are analog directions.
- **Queue readers:** `RInput::update` pops once per object per frame;
  another reader polls every queue each frame and keeps popping until the
  queue reports empty. A pop that always succeeds hangs the game.

### Freezing a frame

- The game's own netplay stall sets the object update mask `0x61F78C` to
  `0xFF000002` around the mode update (objects test `[obj+0x70] & mask`, e.g.
  `0x0CBDB0`); `GameApp::v7` resets it at its end (`0x0917DC`).
- Not usable for one-sided freezes: the battle step and the rest of the
  mode update still change fight state. Skipping v7 *and* v8 crashes the
  renderer (it walks last frame's draw list of released objects). Working
  freeze: no v7, and v8 replaced by the three render managers' update.
- **Render managers:** `0x2CE1D0`, `thiscall(mgr)` with the frame time in
  xmm1, plain `ret`; v8 calls it for `[0x5F8158]`, `[0x5F8154]`, `[0x5F8150]`
  with `dt = arg * [app+0x684]`. It updates the scene root (vfunc `0x84`) and
  rebuilds the draw list (vfunc `0x68`). Not fight-relevant (F12-verified),
  so re-simulated frames skip it.
- **v8 (`0x092400`) layout:** current mode vfunc `0x18`; a loop over up to
  1024 object handles (tables `0x5F1538` / `0x5F2538`) calling each object's
  late update (vfunc `0x38`, the expensive part); two sub-object arrays at
  `app+0x7EC` / `app+0x930` (vfunc `0x14`); lists at `0x5E1940` and
  `0x5E06DC`; the render managers.
- The game keeps 60 updates per second on its own: when a present is late,
  the next frame runs extra updates. Slowing a game down for time sync
  therefore has to skip whole game frames.
- **Fight end:** a battle step returning 1 makes `0x091A8E` tear the battle
  mode down at once — never let that happen inside a re-simulation.

### Background threads and loads

- Loads that rewound a lock held by a worker thread made its
  `LeaveCriticalSection` fail (`RtlpNotOwnerCriticalSection`, `0xC0000264`).
  The mod hooks game.exe's `Enter`/`TryEnter`/`LeaveCriticalSection` imports
  and keeps every lock held by another thread (now, or at the target save)
  live across a load.

### Random numbers that depend on drawing or real time

Two processes stay identical only if the fight's generator (`0x5E2428`,
`[0x5F36F0]`) is drawn the same way. These callers draw from it based on
state that follows drawing or real time, and go to a private copy in netplay:

| Caller | What | Why it differs between two games |
|---|---|---|
| `0x297B90` (from `0x298D21`) | sound variant pick (1 of up to 4) | only after `0x2F59C0` finds a free channel; channels free up in real time |
| `0x22F30C`, esi = `LEffect` (`0x55BEF8`) | effect jitter | an effect lives until the renderer drops its last reference |
| `0x22F30C`, any object | display draw (afterimage jitter, stage objects such as `LStgobj_aji` / `LStgobj_fugu`) | the afterimage trail (`char+0x90C` count, history at `+0x90F`/`+0x916`, `+0x971`/`+0x978`, shifted at `0x22FE48`) follows drawing |

- **Second generator** `0x5E243C` (`[0x5F36EC]`): voice lines. `0x1B2560`
  rolls a chance (arg = `char+0x2B48`, 1 or 2) and `0x1B2490` picks a line;
  called from move code (`0x1C52A7` and 14 others) when a move starts.
- **Range helper** `0x34F610` (`thiscall(rng, a, b)`, `ret 8`, 704 callers):
  its draws show up as coming from `0x34F670`.
- **Seeding:** the battle is built during loading, before its first update;
  holding both generators at a fixed seed outside fights makes the two games
  build it identically.
- **Characters:** `LCharacter_cop_sol` (`0x557670`), `LCharacter_nic_cul`
  (`0x559030`), base `LCharacter` (`0x556460`). Move id at `char+0x1C22`;
  `0x1B70B0` sets move `0x167` (likely a hit reaction) and rolls a voice.
- **Character input path (2026-11-28, open lead):** the character's input
  history lives at `char+0x1C60` (`0x270C50` shifts it and stores the new
  entry; `0x270B60` clears 0x850 bytes of it). Its buttons come from
  `0x1ACA30`, which (when `0x098B00` = `[app+0xC14]` is 2 and the object
  `[app+0xC2C]` is "playing", flag `+0x50` bit 1) pops them from a per-player
  queue: `[[app+0xC2C] + 0x20 + player*4]`, ring at `+0x10` (0x14-byte
  entries), write `+0x14`, read `+0x18`; `0x098810` reads, `0x0988A0`
  advances. Related code at `0x1A8030..` (NetPlayManager area). In the
  two-copy test the same button reached the history 2 frames (= the input
  delay) earlier in the game that owns that player.
  **Cause found:** that queue is the replay player (`[app+0xC2C]` = the
  selected replay, list at `+0xC1C..0xC20`); a live fight takes the other
  branch (`0x1ACF62`): `0x195170(player)` gives the RInput and `0x270910`
  builds the character's buttons from it. It ORs the bits of `+0x1B4` with a
  **direct check of the device's live key table** (`0x2CC2B0`; key bytes at
  `+0x318` present, `+0x3E7` held, `+0x4B6` pressed) found through RInput
  vfunc 13 (`+0x34`; RDefaultInput `0x300E40`). That part bypasses the input
  delay. The game's own online input (`RNetInput`, slot 13 = `0x13E7D0`)
  returns null there, so the mod now does the same for both players during a
  netplay fight (`Hook_DeviceLookup` in netplay.cpp). Result: a 7611-frame
  fight with 0 desyncs.
- **Stage props (2026-11-28):** `LStgobj_*` classes (miniufo, policecar,
  neko, puppy, taru, ...; all their code is in `0x253000..0x266000`) draw
  from the fight generator `0x5E2428`, mostly via the range helper. The game
  updates them in an order tied to their heap addresses, so the two games
  handed the same draws to different props (miniufo state machine at `+0xFEC`,
  vfunc 23 = `0x258930`; first desync at frame 141 of a fight on that stage).
  In netplay their draws now use the private generator.
- **Draw-side resource cleanup (2026-11-28):** the draw (`RAppBase`,
  `0x2B3665..0x2B38E4`) walks four lists under the lock at `0x61E0B8`
  (heads `0x5E2350` / `0x5E23C8` / `0x5E235C` / `0x5E2368`, next link `+0x0C`,
  end marker 1). An entry with refcount `[+4]` == 1 counts a byte down once
  per draw (`+0x3C` / `+0x1C` / `+0x9C` / `+0x30`) and releases its resource
  (`+0x38` / `+0x18` / `+0x98` / `+0x2C`) at 0. List 1 holds `RTexture`s
  (dtor `0x2A9380` frees the pixel buffer in the Device Heap and calls
  glDeleteTextures). Character textures are 2048x1024 (8 MB, 32 per fight
  start / round start, loaded via `0x26EC4F`/`0x26ED61` -> `0x08BA33`).
  Frames run without a draw (rollback replays, catch-up frames) left released
  textures alive; at a round end two sets were in memory, the 832 MB Device
  Heap ran out and `RFixedSizeHeap::alloc` (`0x2FF740` loop) retried forever.
  The mod now advances the countdowns by the number of skipped draws
  (`GcSkippedDraws` in rollback.cpp).
- **Lost snapshot writes (2026-11-28):** the crashes "heap corrupted right
  after a rollback load" were the snapshot's own fault: when the 16 MB log-pool
  chunk could not be allocated (32-bit address space: arenas ~1.4 GB + shadow
  ~1.3 GB + logs ~240 MB), `CommitPage` returned without updating the shadow
  after the write-watch query had already cleared the page's flag. The write
  was lost; a later load restored half of a heap change (e.g. a freed block's
  header on one page, its neighbour's footer on the next). Now: log pool in
  2 MB chunks, the shadow is always updated, and older saves are dropped when
  a before-image could not be kept (a deeper rollback then stops netplay
  cleanly).
- **Snapshot memory budget (2026-11-28):** the baseline now shadows only
  each arena up to its used end (heap high-water / dlmalloc top) plus the
  last 16 pages (-530 MB; ~1.18 GB address space left), and before-images
  that are one byte value throughout (0xDD freed heap, 0 unused) are stored
  as a marker (`kFillBase + value`). Round-end logs fell from 300-550 MB to
  ~45 MB. First full fight at simulated 150 ms + spikes with mashing:
  4973 frames, ~600 rollbacks, 0 desyncs.
- **Open (2026-11-28):** desync at a round end in the next fight (frame
  3734): one game's character ran `LCharacter` slot 154 (`0x1B8FD0`, sets
  a round-end timer, rolls the voice generator `0x5E243C` via `0x1B90B4`),
  the other's did not; character 0's input history (cleared by `0x1ACA30`
  while `[settings+0x18874]` is 2 or 3) differed before it. Round state is
  now logged per frame (`NoteRoundState`).
- **Worker threads at fight start (2026-11-28):** at frame 9 of every fight
  the game creates 4 worker threads suspended (`CreateThread` from
  `0x29D401`, start `0x29D7C0`) and resumes them later. A rollback across
  frame 9 created them again and orphaned the first set (suspended forever);
  one game then hung in the fight teardown (`0x91AB1` -> task wait around
  `0x34045A`). Fix: frames < 16 only run on confirmed input
  (`NetplayCanAdvance`), so no rollback can reach them.
- **Status 2026-11-28:** three full fights at simulated 150 ms RTT + jitter,
  2% loss and +120 ms spikes, with button mashing: 4854-5582 frames,
  470-655 rollbacks each, 0 desyncs, no crash or hang.
- **Rollback cost (2026-11-28):** saves every 2nd predicted frame
  (`save_every`); replays skip the characters' sprite pixel fill (`0x2ACF70`
  via the animation player `0x26F110`, ~75% of a replayed GameApp::v8) and
  reset the sprite caches afterwards. Replayed v8 went from 1.06 to
  ~0.1 ms/frame, netplay work per frame from ~5.7 to ~2.5 ms.
- **Locks:** locktrack now records a lock before Enter and drops it after
  Leave; the old order let a load overwrite a lock a job-system worker
  (`0x1A5D80`) held (C0000264).
- **HUD flicker (fixed 2026-11-28):** caused by frozen frames (netplay
  stalls / time-sync waits), reproduced with the replay test's scripted
  frozen frames. The mod's frozen frame skipped GameApp::v7 and ran only the
  render managers of v8; something in v8 keeps the win count / health bar
  drawn. Now frozen frames run the game's own stall: v7 and v8 under the
  update mask `0x61F78C = 0xFF000002` (`frozen_update=2`). v8 also resets the
  characters' afterimage jitter (`0x22C240`), which the next battle step
  reads before drawing a fight random number - one extra reset made the
  replay diverge (frame 3924), so afterimage on/reset calls are skipped in
  that masked v8. Result: no flicker, 4634/4634 frames matched with 815
  rollbacks and 412 frozen frames. (The battle HUD manager `0x0E7570` is
  called from inside the battle step, `LGameMode_battle` slot 4.)
  In two-copy netplay that version (`frozen_update=2`) still desynced at
  frame 4209: `LDisplayAfterImage`'s per-frame step `0x22CAE0` (thiscall,
  dt in xmm1; called from `0x22F216` / `0x22F324`) also ran in the masked
  v8 and changed whether the next step draws (fight RNG draw at
  `0x22CCDF`). It is now skipped in frozen frames too. And game 1 could not
  load the next fight: its BGM heap still held the previous fight's music
  (27 MB) - possibly from the masked v7. `frozen_update=3` (masked v8 only)
  still desynced (frame 4058) and still left the music allocated, so the
  whole of v8 is out. v8's tail: updater list `[0x5C5074]` (next `+0x0C`,
  flags `+0x70`, update vfunc `+0x0C(dt)`; runs only entries whose flags
  match the update mask `0x61F78C`, else `[0x5F369C]`, else `[0x5E234C]`),
  `0x293DE0`, second manager set `0x2CFA50` on `[0x5F8178]` (if its `+0xA8`
  object allows) / `[0x5F8174]` / `[0x5F8170]`, `0x297870`. Before it:
  dirty lists at `app+0x7EC` (40) / `+0x930` (20) (flag byte `+0x18`, vfunc
  `+0x14(0)`), node lists `[0x5E1940]` / `[0x5E06DC]`, the render managers.
  `frozen_update=4` (default now): render managers + the stall-mask updaters
  + the second manager set only.
- **Recorded input streams ("replays", 2026-11-28):** there is no replay file
  or replay menu. The game keeps an in-memory record/replay of per-player
  input on the app object, used by its own online play (`SessionWorkerThread`,
  `0x5A7880..`) and by a developer test mode, `LGameMode_test_006`
  (`0x54E570` / `0x54EE00`; debug strings "Record Battle", "Replay Round %d",
  Stage / Chara1-2 / Color1-2 / Input1-2 (pad or CPU), "ExePlayerIdx"). No
  file I/O anywhere in it (only Enter/LeaveCriticalSection).
  - App fields: `+0xC14` mode (`0x098B00`; 2 = characters read from the
    stream, 1 = recording), `+0xC1C..0xC20` list of finished rounds,
    `+0xC28` round being recorded, `+0xC2C` round being played,
    `+0xC80` 8 bytes, `+0xC88` 0x58-byte header of the played round
    (battle settings), `+0xCE0` / `+0xCE4` / `+0xCE8` current / last /
    selected index, lock `+0xBFC`.
  - API (all on `[0x9F0860]`): `0x0980E0` start recording a round (reads
    the battle settings through `0x08D630`; ret 4), `0x097E80` append an
    entry for a player (ret 0xC), `0x097D80..` finish the round (push to the
    list), `0x098020` discard it, `0x0984F0` recording?, `0x098530`
    playing?, `0x098570` / `0x0985B0` round count, `0x0985F0` select round
    (index, out header; ret 8), `0x098810` read / `0x0988A0` advance a
    player's next entry, `0x0986C0` playback state check.
  - Round object: per-player queue `[round+0x20+p*4]`; queue ring data
    `+0x10`, write index `+0x14`, read index `+0x18`; flag `[round+0x50]`
    bit 1. Entry 0x14 bytes: held, pressed, released, repeat (the RInput
    fields `+0x1B4/+0x14/+0x18/+0x1C`), then a byte whose bit 0 means
    "another entry follows for this frame".
  - Recording happens in the character input (`0x1AD136..0x1AD16A`): mode 1
    and `0x0984F0` -> `0x097E80(player, entry, 0)`. Playback: `0x1ACDB3..`
    mode 2 -> pop entries via `0x098810` / `0x0988A0` instead of reading the
    RInput. Battle mode slot 4 selects the round (`0x0DCC69` ->
    `0x0985F0`) and discards (`0x0DF7BD`).
  - Playback bypasses the RInput objects (and so the mod's input latch).
- **Mod replays (2026-11-28):** netplay fights are recorded to
  `replays\replay-<date>-<time>.bsr` (header `BSRP` v1: game build, frames,
  fighter classes, delay, source mode; per frame a tag byte + changed P1 /
  P2 0x34-byte states + the frame's sync checksum). Frames are taken when
  final (remote input confirmed, checksum sent). `[netplay] mode=3` plays a
  file back through the netplay latch and compares every frame's checksum.
  First test: both copies wrote byte-identical files; playback matched all
  4634 frames and ended on the same frame as the recorded fight.
- **Allocator:** `RFixedSizeHeap` wraps dlmalloc (mspace at `[heap+0x3C]`).
  Out of memory = endless `Sleep(100)` loop, not a crash, and NOT a retry
  (2026-11-29, read from memory): `0x2FF740` holds the heap lock (`[heap+8]`),
  calls dlmalloc once and on null loops `call [0x76E168]` -> `0x340440` ->
  `0x3407C0` -> `Sleep(100)` -> back, never calling malloc again. Freeing
  memory from the Sleep (the old texture release) cannot help; the mod now
  frees waiting textures before a Device Heap request that would not fit.
- **Per-player stage and colour (2026-11-28):** a fight with a different
  stage in each game (UFO stage in one, a prop-less stage in the other),
  with a different colour picked in each window, ran 5,857 frames with 0
  desyncs. Only the start differed: the game with the lighter stage waited
  ~800 stall frames while the other finished loading. So each player can keep
  their own stage and colour; characters, sides and inputs must still match.
  **Overturned 2026-11-29:** three desyncs (4094, 4470, 8842) all had a
  different stage per copy (two were a round-start voice roll at `0x1B24EF`
  made a frame earlier on one side); the same seeded fights on one stage ran
  4 in a row with 0 desyncs. The stage must match (colour still untested).
- **Comparing memory across processes:** heap arenas and game.exe load at
  different addresses, and objects sit at different offsets inside the
  heaps (different allocation history), so raw memory can't be compared.
  The trace rewrites pointers as region + offset and the offline diff
  treats rewritten values as equal when their low 16 bits match.

### Sound-data references outside the restored memory (2026-12-01)

- Two holders outside Main keep a reference to a sound's `RSoundData`
  (refcount `[+4]`, lock `0x61DEF0`): the channel (`[ch+4]`, plus the
  playing-instance counters `+0x3C`/`+0x40`, released by the channel cleanup
  `0x2FEA10`) and the channel's XAudio2 voice object (`[ch+0x28]`, vtable
  `0x566390`, CRT heap). The voice object takes `[impl+4]` when it is created
  (`0x2FE0A3`), keeps it across later plays on that channel (the reuse path
  does not update it) and releases it when destroyed (`0x2FDE10`, from the
  channel stop `0x2FE590`, which also clears `[ch+0x28]` and runs the cleanup,
  all under the manager lock `+0x108`).
- Per-play voice data hold a slice of the character's voice bank (17.5 MB
  `RMemBlock`), so a leaked reference on one keeps the whole bank alive.
- The mod lists every holder at each save (inside the save's copy) and, at a
  load, gives back each reference held at the save but not now.

### Character sprite pages (2026-12-01)

- The animation player (`0x26F110`, player at `LCharacter+0xC8`) compares the
  frame it needs only with the current slot's cached frame (`+0x898 +
  2*[+0x846]`); 16 slots, count at `+0x845`. It does not run in every frame
  (hit-stop, super freeze).
- Decode: `0x48BEC0` -> `0x2ACF70(ecx = descriptor on the caller's stack:
  [+0] destination buffer, [+4] flags (0x300000: decode into a temporary
  buffer first), [+0xA]/[+0xE] size; edx = holder at player+0xC8: [+0] pointer
  into the loaded sprite data, [+8]/[+0xA] width/height, cleared after the
  call; stack = 256-colour palette)`. The whole page is written (transparent
  runs via memset), up to 8 MB. The caller then marks the texture dirty
  (`[tex+0x36] = 0x100`).
- Upload: while drawing, from the CPU buffer (draw callback -> `0x2B3604` ...
  `0x341B00` -> `0x2AA3DB` -> `glTexImage2D`). Re-simulated frames draw
  nothing, so they never upload.

### Frame clock and update loop (2026-12-23)

- Pacer / app object at `[0x5F36AC]` (startup stack frame): `+0x28` last frame
  length (us, double), `+0x30` stamp of the last frame, `+0x3C` speed factor,
  `+0x44` step passed to the updates (frames), `+0x4C` time left over, `+0x58`
  pacing stamp, `+0x60` target fps, `+0x70..0x7F` fps statistics, `+0xB9` 1 =
  measured time / 0 = always one frame, `+0xB8` 1 = round to whole frames
  (`0x2B3D60`).
- `appUpdate` (`0x2B2830`): time left over += step (at most 5 frames); runs GameApp::v7
  (vfunc `+0x1C`) once per whole frame, a further one only with >= 1.5 left;
  v8 (`+0x20`) once after the loop.

### Round flow after a KO (2026-12-02)

- Battle phase machine at `battle+0x18`: current `+8` (battle+0x20),
  requested `+0xC` (`0x0DA0B0` sets it), "just changed" `+4`; wait counter
  `battle+0x2C`. Update switch at `0x0DC711` (45 phases, table `0x0E1CB4`).
- A non-final round: KO (round state 0 -> 2) ... phase 20 -> 22 -> 23 (win
  pose) -> 27 -> 28 -> 31 (wait 10) -> 2 (round call: `0x0C1030` = "phase just
  changed", queues the round-call task at `0x0DC9C9`; round state 2 -> 1)
  -> 3 -> 5 -> 6 -> 7 -> 8 (wait 60) -> 9 -> 11 -> 12; round start 1 -> 0.
- Phase 23 ends on a skip press (`0x2CA040` mask `0xFFE`, or the input
  manager `0x9F091C`), on `battle+0x74 == 2`, or when `0x298E10` says the
  winner's voice finished; it then stops every voice (`0x298DE0`) and
  requests 27.
- Voice table `0x61DB70` (32 x 0x18: data, character id): `0x297870` empties
  entries whose `[data+0x40]` is 0 (playback really ended) - in real time.
  It runs from the voice-play functions (`0x297A96`, `0x297DF1`) and from
  GameApp::v8 (`0x0928A2`). After a rollback load the restored table can hold
  finished voices the live table had dropped, so `voice_sync` treats any
  entry still playing in fight frames as "playing".
- `0x292440` (phase 27) and several menu paths store `timeGetTime` at
  `0x9F3554` (read at `0x17D567`, `0x17E6E4`, `0x291299`, `0x2912C7`,
  `0x2922F3`, `0x292E06`) - looks like an idle timer; not involved in the
  drift.

## RNG

During battle, a global `RRandomXor32` in `.data` at RVA `0x5E2428` gets
`v11` (`0x34F790`) called 25-40x per frame from `0x2DA460`. A second instance at
`0x5E243C` is used rarely. Both must be part of any savestate. The same object
is also used outside the battle step (rendering), see the rollback stress test
under Phase 5.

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

## The game's online session, from BSIM (read 2026-12-24)

Source: Blade Strangers Improvement Mod 0.4.5 by CodeEpsilon-5
(https://github.com/CodeEpsilon-5/BladeStrangersImprovementMod, commit
`f67cd1f`), a working GekkoNet rollback mod for the same game build. GPLv3 with
an exception for combining it with the game; the author allowed us to use it as
a reference. Facts below are from reading its source; **none is checked in our
own runs yet**.

**It plays inside the game's own online match**, which replaces our earlier
"don't reuse this path" plan. The game's rooms, matchmaking, character and
stage choice and synchronized round start stay; only the ticks of a round are
taken over:

- Hook the session tick `0x1979F0` (cdecl, returns 0 = wait). During a rollback
  round it does not run the original and returns 1 for ticks GekkoNet asked for,
  0 for paused ones. `GameApp::tick` (`0x091720`) is run once per requested tick.
- Takes over at battle state 9 (`[[0x5F08EC]+0x20]`, start of the round's
  intro), the same tick on both sides. **One GekkoNet session per round**; between
  rounds the game's own netcode runs, so loading is never rolled back.
- The round id sent with every packet is a hash of the random state, round data
  and tick: different starting states never connect, and the game's netcode
  carries on (5 s limit).
- A round ends once `[net]->+0x28` (request) has been set on a tick 10 frames
  old (no rollback can reach it), then both run a fixed number of extra ticks
  with empty input, so both hand back on the same tick.
- Before handing back: `[net+0x0C]` = timeGetTime, or the game takes the round for a hang.
- Connection lost mid-round: setting the 16-bit `[net+0x130A]` above `0x708`
  makes **the game itself** report a connection error and leave.
- Input per player is 15 bits (`0x49108C` table), written as raw state to
  `net+0x1774+i*0x378+0x318`, then `0x2CA560`. We send 52 bytes.
- Local player: `0x193220` fastcall([net+4]): 0, 1, or 0xFF for spectators.
  Members: `[net+4]+0x118`, 4 of 0xB0 bytes, Steam id first; lock at `+0x578`.

**Steam:** the flat functions of the game's own `steam_api.dll`
(`SteamAPI_ISteamNetworking_SendP2PPacket` / `IsP2PPacketAvailable` /
`ReadP2PPacket`, interface `SteamNetworking005`), on a P2P channel the game
doesn't use (71), at most 1200 bytes a packet. Who has the mod is shown through
lobby member data (`SetLobbyMemberData`, key `bsrollback`).

**Threads (new for us):** online, the network threads use the Main heap. Loads
must leave the session, matchmaking and connection-pool objects alone; other
threads' allocations must come from outside the saved memory and their frees
wait for the round's end; and the network step `0x1A5930` must not run during a
save or load (it changes reference counts).

**Same conclusions as ours, found separately:** the end-of-round wait for the
voice line follows real audio (`0x298E10`; it uses a fixed 120 ticks), sounds
must play on through a rollback, sprite pixels must stay out of the saves, locks
must keep their live state.

### The win-pose wait and rollbacks (seed 16, 2026-12-24)

Varied fights, seed 16, fight 4 (`mas` vs `isa`, different stages): after the
KO at frame 2964 in both copies, the next round was called at frame 3411 in
one and 3408 in the other; the checksums first differed at 3850. (Checksums
cover random draws only, and most frames have none, so they notice late and
"match" on most frames afterwards.)

A second run with one shared stage gave exactly the same frames, and so did
GekkoNet (`engine=1`). **Cause** (`watch_round=3`): both copies skipped the win
pose at 3309 (phase 23 -> 27, `0x2CA040` pressed). Leaving phase 23 stops every
voice for real (`0x298DE0`). One copy then rolled back to before the skip and
re-ran from 3305: the table entry was restored, but the voice was silent, so the
entry was dropped (`0x297870`) and the "voice finished" exit fired at 3306. The
line (129,360 samples, from frame 3278) should have lasted until about 3441.

**Fix:** `voice_sync=2` (default): a fixed 120 fight frames from the first
question, as BSIM does. **Confirmed** by rerunning both failing cases (runs
20261224-053329 and -054815): 4 and 3 fights, 0 desyncs, and every round starts
and ends on the same frame in both copies. In the fight that used to fail, both now
call the round at 3411, and the answer differed from the real playback 20 and 24
times, so the case did come up again.

The usual fights (`sol` vs `cul`, own netcode, run 20261224-043257) failed the
same way at 04:37: KO at 2543 in both, next round at 3005 / 3009. In fight 1 of
that run the copies also left the last win pose 2 frames apart (8094 / 8092),
unnoticed because the fight was over. Probably the same cause; not traced.

GekkoNet (`engine=1`), first runs in the game, 2026-12-24: 3 usual fights, 4
varied (seed 11), one copy closed, one frozen for 5 s: all passed, 0 desyncs,
with costs close to our own netcode's in the same batch. Both use the same win-pose wait, so
these passes don't show that GekkoNet avoids the drift.

## BSIM 0.5.0-rc.1 measured on this PC (2026-12-24)

Own build of `f55a8ab` (32-bit mingw in WSL, test keys on), in a separate copy of the game
(`game3\`). Offline training, F3 = GekkoNet stress test and F4 = rollback stress test, both going
back 7 ticks on **every** tick. "F4" below is its stage with one save per rollback, as online.

| | Training stage | UFO stage |
|---|---|---|
| F3, everything per tick: average / worst | 5.29 / 12.48 ms | 6.59 / 9.81 ms |
| F4, everything per tick: average / worst | 5.75 / 13.87 ms | 6.81 / 9.28 ms |
| One save | 1.20 ms | 1.28 ms |
| One load | 2.28 ms | 2.44 ms |
| One game tick | 0.26 ms | 0.36 ms |
| Drawing one frame | 3.83 ms | 4.44 ms |

**These numbers are from a much faster PC than the game asks for.** Its minimum specs are a 2 GHz
Core Duo (two cores) and "An OpenGL compatible GPU". Nothing has been measured on a PC near that, so
the room left in a 16.7 ms frame here says nothing about the minimum. The same goes for our own mod's
numbers, whose saves also use three helper threads.

All replays matched in F3 and in the fixed-length F4 stages, on both stages.

**Crash:** the game closed itself about 23 s after the second F4 began its last part (`abort`, tick
27386, RVAs `35A6EF 2FF7CA 2A4294 2A43C8 2E68C9 08C9FB 0DBB90 091AB1`).
- Known, from the log and the crash dump: it happened in the fight teardown, while releasing the
  music object at `0x61D55C`. The heap was **BGM** (`RFixedSizeHeap` at index 2), and dlmalloc found
  its free list damaged. BSIM's double-free check, which looks at the block's own header, logged nothing.
- Known: BSIM saves Main and Device Heap, not BGM. In both F4 runs the match ended while the last
  part ("through a round change") was still rolling back 7 ticks on every tick. The first run
  survived that, the second one crashed.
- Likely, not proven: the test replayed the teardown, so music was freed more than once, in a heap
  that no load had put back. The damage may come from either run. To check: a fresh start, F4, and
  leave the match during the last part; then the same with F4 finished first.
- Online play should not be affected if a match is only torn down once its last tick is final; the
  online code waits for a confirmed end of the round. Not tested.

## Drawing speedups as a BSIM extension (2026-12-24)

First version of `bsim_drawing.dll`, on a local branch. The game gets all its newer OpenGL functions from
`wglGetProcAddress` (import `0x44E254`), so the extension hands out its own there, instead of searching
for the pointers like `src/mod/glfast.cpp`. It drops its answers when the OpenGL context changes.

Offline training on an i7-9750H with an RTX 2070, far above the minimum specs. A test-only loader switched
between the three states every 140 frames in the same fight. Time from the end of the tick to `SwapBuffers`,
average of the medians of three readings:

| | Training stage | UFO stage |
|---|---|---|
| Off | 2.65 ms | 3.77 ms |
| Answers remembered | 1.57 ms | 2.16 ms |
| Also no error checks | 0.49 ms | 0.76 ms |

- This is the time the game's thread needs, including its waits for the driver. The driver's own thread and
  the graphics card still do their work, and time inside `SwapBuffers` isn't counted. So a slow PC may gain
  less than this, or more. Not measured.
- Not tested: online, AMD or Intel graphics, Wine, and a change of the OpenGL context (none was logged).

## BSIM 0.6.0 (rc.1) tested by itself (2026-12-24)

Commit `c2016d5`, on an i7-9750H with an RTX 2070, far above the minimum specs. The game played by itself with
`tools/bsim-autoplay` (a test-only extension, and `run.ps1`), offline, in one copy.

**Its own tests:** all 14 that need no running game pass, `spectators_test.sh` included. `loader_test.sh` passes all 12
cases with the release build, run on Windows instead of Wine. Two things about that test:
- With the test build, the case `many` fails: the built-in probe `joy_poll_b` has already hooked `0x2CAD10`
  (`kJoystickRefresh`), which the test's `stuck.dll` wants. Only the test is affected.
- On Windows, our copy needed two changes: `WM_CLOSE` to close the warning (`IDOK` did nothing), and looking only for
  the mod's own message box. Cases with a warning can't run at the same time as others.

**Rollback stress tests in a real fight, one stage:** F4 passes all parts, also through a round change: 30,497 ticks replayed, 0
different. F3 passes: 8,337 replayed, 0 different, 5.05 ms on average, 10.39 at worst. The crash of 0.5.0-rc.1 didn't
come back, but the way into it (leaving the match while F4 runs) wasn't tried.

| F4 | Average | Worst |
|---|---|---|
| Save, through the round change | 1.27 ms | 2.73 ms |
| Load, same | 2.57 ms | 4.83 ms |
| 7 ticks back on every tick, one save, everything | 4.85 ms | 7.83 ms |
| Same, through the round change | 5.97 ms | 14.60 ms |

**Saving and loading for extensions** (`save_match`, `load_match`): 90 ticks with the same buttons again. The state of the
input devices isn't loaded, it differed after every load. An extension that replays inputs has to put it back itself (the first
`0x1E8` bytes of each device):
- Put back: 35 of 35 replays the same (random numbers, positions, health and gauges).
- Left alone: 53 of 68 the same. Probably a button that was held before the load counts as held already.
- The first save of a match took 80 to 97 ms, which is a visible hitch. Later ones about 2 ms.
- As a check of the test, other buttons came out different in 34 of 35 runs.

**Drawing extension on 0.6.0:** the picture is the same pixel for pixel with both settings, in 55 of 55 frozen moments. The
game's own time for drawing, medians:

| Fight | Off | Answers remembered | Also no error checks |
|---|---|---|---|
| 9 stages to the left, short | 2.58 ms | 2.00 ms | 0.48 ms |
| 11 to the left, whole match | 2.74 ms | 1.78 ms | 0.58 ms |
| 8 to the left, short | 2.68 ms | 1.62 ms | 0.51 ms |
| 11 to the left, again | 2.56 ms | 1.74 ms | 0.62 ms |

So 22 to 40 % less. Still not tested: online, other graphics cards, Wine, and a change of the OpenGL context.

## Hitboxes, frames and training mode (2026-12-24)

Offsets from the start of game.exe, or from the start of a fighter.

- **Hitboxes that the game compares**: `0x234F40` (cdecl, once per tick) looks for overlaps in five lists and the lists are
  emptied right after it. So copy them in a hook in front of it. Entries start with the handle, centre (3 floats) and half
  size (3 floats), in world coordinates. At most 256 each:

| List | Entries | Count | Entry size |
|---|---|---|---|
| Attacks (byte `+0x1C` = 2 or 0xA: throw) | pointer at `0x5FB500` | `0x616104 + 4 * [0x61611C]` | 0x6C |
| Guard | `0x608D04` | `0x61610C` | 0x6C |
| Can be hit | `0x60F904` | `0x616110` | 0x24 |
| Push | `0x611D04` | `0x616114` | 0x20 |
| Can be thrown | `0x613D04` | `0x616118` | 0x24 |

- An object that stands still adds nothing to the lists: hitstop (`+0x1BD6` above 0), or one of the timers `+0x32`, `+0x36`,
  `+0x3A` above 0 without bit 0x10 of `+0x2C`.
- **Camera of the fighters**: pointer at `0x5F8160`; `+0x1F0` is projection * view, 4 rows of 4 floats.
- **Fighter**: `+0x1C22` action, `+0x262E` frame of the action (from 1, stops in hitstop), `+0x2636` animation, `+0x30` counts
  every tick.
- **Actions**: below 33 free, 33 to 353 attacks (34 and 35 are light attacks, not dashes), 354/355 guard up, 357 blocking,
  359/360 hit standing, 384 hit into the air, 394 down, 396 getting up.
- **Scene freeze of a super**: one of the timers `+0x32`, `+0x36`, `+0x3A` above 0. Which one, and in which fighter, differs per
  super: in recorded fights `+0x3A` was 89 in both, and Gunvolt's super uses another one while he himself goes on moving
  (188 ticks in all).
- **Buttons of a device** (table at `0x4A8280`: number, device bit, key, button, buttons it stands for): E 2, S 4, L 8, H 0x10;
  0x40 is H+E+S in one. Neutral H+S+E is the usual super and costs 1000 of the skill gauge (`+0x1BE0`, at most 3000).
- **Presses during a pause**: the game reads the buttons (`0x2C2530`, `0x2CA560`) before the tick `0x091720`, on every drawn
  frame. An extension that leaves out ticks loses the presses: the next tick sees the button as held, and no move comes
  out. Both kinds have to be passed on: device `+0x14` / `+0x18`, and per key `+0x4B6` / `+0x585` of the keyboard or
  controller (lists at input manager `+0x60`, 7 of 12 bytes; entry `+0x0C`).
- **Training mode**: fight object `+0x18768` = 7. Sixth entry of the main menu (`LGameMode_start_training`, vtable `0x544334`).

Tested with `tools/bsim-autoplay/run.ps1 -Repo bsim-training -Fights 1 -Training 5` (4 = versus against someone who blocks): two
loads, 478 of 478 ticks the same afterwards; the pause stands still, and single frames are one tick each. The overlay takes
about 0.5 ms per frame. `-FindFreeze` does a super and takes pictures of its freeze. The boxes sit on the fighters in the pictures. Not tested: other window sizes, fullscreen, Wine, throws
and most characters, and the numbers against published frame data.

## Framebuffers (2026-12-24, for the review of BSIM pull request 1)

- One class does it all (`0x2F65F0` delete, `0x2F6750` attach the texture, `0x2F6850` set up, `0x2F69D0` switch to it and
  check). Object: framebuffer `+0x0C`, depth renderbuffer `+0x10`, texture object `+0x14` (counted reference).
- `glRenderbufferStorage` is called once, for a renderbuffer that was just made and isn't attached yet.
  `glDeleteRenderbuffers` once, right after the framebuffer itself was deleted.
- Never called: `glFramebufferTexture`, `glFramebufferTextureLayer`, `glFramebufferTexture1D/3D`, and all EXT ones. Their names
  are in game.exe only because GLEW is.
- `glDeleteTextures` has one caller (`0x2AA220`), from the texture object's destructor and from setting it up again.
- Checked in the game with a temporary build that also asked the driver: two fights with F4 and F3, over 96,000 remembered
  answers, 0 wrong; 7 framebuffers in each of them; no texture deleted while attached. Resizing and fullscreen not tried.
