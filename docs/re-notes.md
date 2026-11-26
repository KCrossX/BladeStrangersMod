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
- Savestate audio quarantine (`src/mod/audio.cpp`): stop all 32 channels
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

Tools: `tools\threadsnap.ps1` suspends each thread of the running game for a
moment and prints EIP + call chain (works while the game is frozen).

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
