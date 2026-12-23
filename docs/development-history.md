# Blade Strangers mod — development history

Status as of 2026-11-27: **savestates (F1/F2) work in training mode, the
fight simulation is verified deterministic (Phase 4), and a rollback stress
test (F12) runs desync-free with sound at ~1.2–1.6 ms per save and ~12–22 ms
per 7-frame rollback (Phase 5, done except shrinking the snapshot copy).**
Next: Phase 6, netplay.

This document is the narrative: what was built, what we learned about the game,
what went wrong and why. Raw addresses, struct offsets and tables live in
[re-notes.md](re-notes.md). Every address here is an **RVA** (offset from
game.exe's image base); the running game is ASLR-relocated.

---

## 1. Goal and plan

Goal: add savestates to Blade Strangers, and eventually rollback netcode
(client-side prediction with re-simulation), on the Steam PC version.

The original phase plan, with status:

| Phase | What | Status |
|---|---|---|
| 0 | Tooling, get code running inside the game | Done |
| 1 | Find the main loop; separate the sim step from rendering | Done |
| 2 | Control per-frame input | Mostly done (input latch gated per sim step) |
| 3 | Savestate v1 (training-mode quality) | **Done** |
| 4 | Determinism test: save, replay inputs, load, replay, compare hashes | **Done** — sim deterministic |
| 5 | Savestate v2: small and fast enough for rollback (< 1–2 ms) | **Done** (one optional item left) — ~1.2–1.6 ms per save, ~12–22 ms per 7-frame rollback, live audio |
| 6 | Rollback (GGPO-style) over the game's Steam P2P transport | Planned |
| 7 | Polish: audio during resimulation, input delay setting, stats | Planned |

A side quest (input latency / frame pacing) came up along the way; see §6.

---

## 2. Setup

- **Working copy.** All work happens on a copy of the Steam install at
  `C:\Users\kadir\BladeStrangersMod\game`; the Steam folder is untouched. The
  copy runs fine outside the Steam folder (with Steam running).
- **Binary facts.** `game.exe` is 32-bit x86, OpenGL (with a bundled GLEW),
  Large Address Aware, ASLR on, PE timestamp 1617093048. It is wrapped in
  **SteamStub DRM variant 3.1** (`.bind` section). MSVC RTTI is intact, so class
  names and vtables are recoverable.
- **Static analysis copy.** Steamless v3.1.0.5 (`tools/steamless/`, not in
  git) unpacks a *copy* to `analysis/game.exe.unpacked.exe` (not in git). Its
  RVAs match the running game exactly.
- **Toolchain.** Visual Studio (MSVC, x86), MinHook v1.3.4 vendored in
  `third_party/minhook` (pinned to the release tag rather than the 2-day-old
  tip). No Ghidra: disassembly is done with `dumpbin` via `tools/dis.ps1`.
- **Build.** `build.ps1` builds MinHook + the mod into `build/winmm.dll`;
  `build.ps1 -Install` copies it into `game/` (and a default `bsmod.ini` if
  missing). The log is `game/bsmod.log`.

### How code gets into the game

The first plan was a fake `freeglut.dll`, but **game.exe doesn't import
freeglut.dll or steam_api.dll** (both are loaded dynamically). It does import
`WINMM.dll`, which is not a KnownDLL, so a `winmm.dll` next to game.exe wins.

- `tools/gen_winmm_proxy.ps1` reads the 192 exports of the system winmm.dll
  and generates a `.def` plus naked `jmp` forwarders.
- The 6 functions game.exe actually imports (`timeGetTime`,
  `timeBeginPeriod`, `timeEndPeriod`, `joyGetNumDevs`, `joyGetDevCapsW`,
  `joyGetPosEx`) are wrapped instead, and **run mod init on first call**.
- Why lazy init: SteamStub decrypts `.text` only *after* our `DllMain` has
  run. The game's own first winmm call proves its code is decrypted and
  running, so hooking then is safe.

---

## 3. Timeline

All on 2026-11-26.

### Phase 0 — tooling
- winmm proxy built and loaded; IAT hook on `GDI32!SwapBuffers` gives a
  per-frame callback; game runs ~59 fps.
- Steamless unpack, MinHook integrated (`mod::HookGame(rva, ...)`).

### Phase 1 — main loop and sim step
- `tools/rtti.ps1` extracted **525 vtables** (class, vfuncs, bases) to
  `analysis/vtables.tsv` / `vfuncs.tsv`.
- **Probes** (`src/mod/probes.cpp`): config-driven call counters on any RVA or
  vtable, logging calls/frame, thread, `this` and caller. Plus a stack scan
  (F3) that lists return addresses.
- Result, all verified at runtime, one thread, once per frame:
  `RAppBase::v4` run loop → `RWglAdapter::v25` → frame callback `0x2B38F0` →
  **appUpdate `0x2B2830`** → present `0x302DF0` → draw → `SwapBuffers`.
  Update and draw are separate calls — good for rollback.
- **Battle step = `LGameMode_battle::v4` (`0x0DBC50`)**, called once per
  frame from the mode dispatcher inside appUpdate. Costs **~100–200 µs**.
  Return value 1 = "mode finished".
- Step control hotkeys: F6 pause, F7 frame advance, F8 double speed — the user
  confirmed the whole fight freezes/steps/doubles with them.
- Memory diff (F4): only ~8 MB of 1.8 GB changes per frame; most of it is
  driver/audio buffers.

### Phase 2 — input
- Bug found by the user: with the fight paused, a button held before F7 never
  produced an attack. Cause: the input latch **`RInput::update` (`0x2CA560`)**
  computes "pressed this frame" edges once per *real* frame, so presses were
  consumed on frames where the sim didn't step.
- Fix: the latch is gated with the battle step (skipped while paused unless a
  step is queued; run again before the extra step at double speed).
  **Rule for rollback: exactly one input latch per simulated frame.**
- Observed: the game has a **1-frame input buffer** (input shows/acts on the
  second stepped frame).
- `RNetInput` overrides the latch's `v14` hook point — the natural place to
  inject remote/predicted input later.

### Phase 3 — savestate v1
Thirteen iterations, each driven by a user test and a crash/glitch report.
The full list is in §5. In short, the snapshot grew from "copy the Main heap"
to a coordinated procedure that also handles audio, other threads, the task
system, GPU objects and GL state.

### Phase 4 — determinism test (2026-11-27)
- F11 harness (`src/mod/determinism.cpp`): save; run A records every input
  queue pop for N frames; load; runs B and C replay those pops. Memory
  (`.data`, startup frame, Main) is hashed in 4 KB pages before and after each
  battle step; every RNG call is traced; clock reads inside the step are logged.
- Results over five test rounds:
  - 120 frames: ~10 noisy pages, flat — looked clean, but too short.
  - 600 frames: replays B and C drifted apart (up to 181 pages, almost all
    written by the battle step). Byte diffs showed wall-clock ticks in memory.
  - RNG trace: identical in all runs (27,749 then 44,735 calls) — the game
    makes the same decisions every time.
  - Equalizing the runs' timing cut B-vs-C to ≤ 17 short-lived pages. The
    clock probe found every clock read in the step: audio timestamps
    (`RAudioBehavior`, sound start), task delays, and a resource wait loop.
- **Conclusion: the fight simulation is deterministic.** Wall-clock time only
  changes stored timestamps and when memory is freed.
- Bug found by the test: after replays, D-pad/Start stopped working. The input
  queue pairs with a kernel semaphore of free slots; replay skipped real pops
  and a load reset the queue's memory, leaving the producer with no slots
  forever. Fixed in the replay and in every savestate load (queues stay live).

### Phase 5 — fast savestate (2026-11-27, in progress)
- **Dirty-page snapshots.** The game allocates its four heap arenas through
  one function (`0x2ED8B0`); the mod hooks it before the heaps exist and
  allocates them with `VirtualAlloc(MEM_WRITE_WATCH)`, so Windows tracks which
  pages are written. `snap2.cpp` keeps a shadow copy of every written page and,
  per save, copies only pages changed since the last one, logging their old
  contents so up to 8 saves back stay reachable. The first save of a fight is a
  ~400 ms baseline (1.2 GB); after that the fight writes only ~400–650 pages
  per frame.
- Two crashes on the way: the arenas were first registered at the game's
  pointer (+0x80 into the allocation), so every tracked "page" straddled two
  real ones; and the one-time lock scan read memory other threads were freeing.
- **F12 rollback stress test.** Save every frame; every 60 frames load 7 back
  and re-simulate them at once with recorded inputs, checking each frame's RNG
  calls against the live run.
  - First run: no crash, but 222 of 259 re-simulated frames desynced, always
    from the second re-simulated frame on. Cause: **rendering draws random
    numbers from the same RNG as the fight** (~60 of ~73 calls per frame), and
    re-simulation doesn't render. Effects now use a private copy of the RNG
    while F12 is on → **0 desyncs** in every run since.
  - Speed: 63 ms per save, 520 ms per rollback. A timing breakdown showed
    58 ms was just listing and pausing threads (two system-wide Toolhelp
    snapshots per save). Enumerating only the game's own threads
    (`NtGetNextThread`) and asking `GetWriteWatch` with a small buffer brought
    it to **4.5 ms per save and 38 ms per 7-frame rollback**.
  - Then two more cuts. **Query range:** the 832 MB arena's change query cost
    ~1 ms because it scales with the range. Bounding each arena by its heap's
    high-water mark took three tries: the game writes nearly every arena page
    once before a fight, so neither "highest page ever written" nor "largest
    unwritten gap" said anything. The high-water mark alone works, and a full
    check every 120 saves confirms nothing above it changes. **No pausing on
    saves:** a save holds the heap and audio locks and only reads, so it no
    longer pauses the game's ~24 other threads (loads still do).
    Result: **2.4 ms per save, ~24 ms per 7-frame rollback**, 0 desyncs.
  - **Loads:** a page written every frame was copied ~15 times in a 7-frame
    rollback (once per save undone). Working out each page's final content
    first and writing it once halved the load to 6–7 ms.
  - **Two crashes and a wrong guess.** Right after that change, F12 crashed
    twice (an object restored as zeros). The new load and then unpaused saves
    were blamed in turn. The real cause was older: a baseline asks Windows
    which pages were ever written, but Windows only remembers since the last
    reset. A second baseline in a session (F1/F2, then F12) saw 7,600 instead
    of 300,000 pages and treated the rest as zero. F12 had always been the
    first save of a session until the user tested F1/F2 first. The mod now
    keeps its own per-session list of written pages. With that fixed, unpaused
    saves were retested and are fine: **1.8 ms per save, ~16 ms per rollback**.
  - Loads got the same helper threads as the queries (page restores split 4
    ways) and pause all threads before waiting for any: 4–6 ms.
  - **A freeze:** with saves no longer pausing threads, one caught a lock
    while another thread held it, and a rollback restored it as "held". The
    game waited on it forever. Loads now put any lock that was free back to
    free.
  - **The rare desync (about 1 rollback in 150).** It took a long chain of
    diagnostics, each ruling something out: input recording (fine), clock
    reads (none that matter), training mode (it happens in Versus too). The
    user asked for the test to start by itself in every fight, which made
    collecting evidence easy. The trail: a character's **afterimage** (motion
    trail) draws a random number from the fight's generator when its jitter
    fields are non-zero, and those fields are zeroed **between frames** by
    `GameApp::v8`, a per-object update that runs after the mode update. Then:
    the mode update `GameApp::v7` also does work outside the battle step every
    frame. Rollback had been saving and replaying only the battle step.
    **The unit of rollback is now the whole frame update (v7 + v8)**: save
    before v7, and replay latch, v7 and v8 for each re-simulated frame. Result:
    **0 desyncs in 861 rollbacks** over 7 fights.

  - **Live audio.** Saves and loads used to stop every sound, music
    included. Now the audio system's own memory lives outside the main
    heap (allocations made under the audio lock go to the CRT heap), the
    audio manager, its channels and its fade/stop list are kept as they are
    through a load, and a load stops only the sounds that started after the
    save being loaded. Three failed attempts on the way: keeping every sound
    playing corrupted the heap, because the fight creates a new sound-data
    object for every sound it plays and those don't exist after the restore;
    the fade/stop list's globals were rewound (crash); and characters' voices
    faded out over a few rollback fights, because a sound ending lowers
    "playing" counters in its sound data and the restore undid that. Loads now
    replay that cleanup. Result: 4 F12 fights with full voices, no crash.
    Saves and loads also work from the controller (stick clicks).
  - **GPU state:** rollback restores GL object lifetimes and GL state, not
    texture/buffer contents (that would mean reading textures back every
    frame). The user saw no glitches in HUD-heavy F12 fights: the HUD and
    text rebuild themselves when values change. Nothing more needed.
  - The desync-hunt diagnostics went behind a switch (`diagnostics=0`).
    Without them: ~1.2–1.6 ms per save, ~12–22 ms per 7-frame rollback.

### Side quest — sluggish controls
The user felt the character was sluggish. Measurement showed the game is
light (whole update 0.3–0.7 ms) and the problem is presentation latency and
frame pacing; see §6.

### Phase 6 — netplay (2026-11-27, in progress)
Goal: GGPO-style rollback between two PCs over Steam P2P (the user's choice;
Angel, a rollback mod for Arcana Heart 3, turned out to use ggrs over the same
Steam P2P API). Built in steps, each tested by the user:

- **Overlay** (`overlay.cpp`): mod name on the title screen; in fights a
  bottom-centre strip with ping, rollback and FPS pulse graphs
  (current / average / peak, FPS: minimum) and the input delay; Insert toggles.
  The mod checks the game build (PE timestamp) and stays inactive with an
  on-screen warning on any other build.
- **The game's own netplay** (research): delay-based with stalls, on Steam
  lobbies + P2P. Not reused — the mod drives the offline versus mode instead
  and swaps the remote player's input in at the input latch.
- **Simulated opponent** (`[netplay] mode=1`): the remote player lives on the
  same PC behind a fake link (latency, jitter, loss) and repeats P1's input
  from half a second earlier. It shook out most of the driver:
  - stalls first skipped the whole frame update → crash in the renderer (stale
    draw list); then reload+re-run → crashes after hundreds of loads in a row;
    now a stall skips the game update and only refreshes the render managers;
  - inputs: directions are part of the button bits; the pad read builds on
    the object's current state (now fed the true device state); another
    reader polled the queues every frame and stole events (now blocked in
    netplay fights); the queue is drained once per frame;
  - a worker thread's lock rewound by a load (round end) → every lock other
    threads hold is now tracked and kept live (`locktrack.cpp`);
  - a re-simulated frame that ended the fight tore the battle down mid-
    rollback → the finish is held back and netplay stops at the fight's end;
  - "sluggish": the mod's own frame pacer added a whole extra frame after any
    frame over 16.7 ms (44–53 fps); fixed, plus catch-up frames;
  - cost: saves only for frames that can be rolled back to; re-simulation saves
    only the first unconfirmed frame; the render managers' update is skipped
    in re-simulated frames (F12-verified: 0 random-number mismatches).
- **Two-copy test** (`[netplay] mode=2`, UDP): a second copy in `game2\`
  (exe + DLLs + a junction to `game\fsroot`) plays P2 by echoing P1. Fixed
  seed for the fight's generators, per-frame checksums of the fight's random
  draws plus the inputs both sides fed, time sync (the side ahead freezes
  single frames — stretching frame time cannot work: the game makes up late
  frames with extra updates). A **menu macro** (Home records, End replays in
  every open copy, waiting for each screen) takes both copies into the same
  fight with one key.
- **Determinism between two processes** — the hunt so far. Each finding moved
  the first divergence later (frame 15 → 360 → 760 → 900 → … → 827 now). Every
  cause so far was *drawing/real-time state leaking into the fight's random
  sequence*:
  1. the generators were unseeded when the battle was built (fixed seed held
     outside fights);
  2. frozen frames still ran the battle step and other updates;
  3. sound-variant picks draw only when a sound channel is free — real-time
     audio state;
  4. visual effects (LEffect) outlive the fight's use of them until the
     renderer releases them, drawing a number every frame;
  5. the display code (afterimage trail, stage objects) draws from the fight's
     generator, and its state follows drawing.
  Sound, effect and display draws now go to a private generator during
  netplay. Inputs were confirmed identical on every frame. Per-frame
  character dumps (`chars_trace.bin`) with an offline diff found cause 5.

**2026-11-28 — in sync, then stable under a bad connection, then faster.**

- **The last desyncs.** A hardware watchpoint on a character's button field
  showed the owner's game saw a press 2 frames (the input delay) early: the
  character's input is the delayed state *or'ed with a direct look at the
  controller's live key table*. The game's own online input class returns
  nothing for that lookup, so the mod does the same for both players. Next,
  stage props (mini UFOs etc.) drew from the fight's generator in an order
  tied to heap addresses — their draws now use the private generator too
  (a side effect: each player can keep their own stage and colour). Fights
  then ran thousands of frames with 0 desyncs.
- **A simulated bad connection** for the two-copy test (`udp_sim`: 75 ms each
  way, jitter, 2 % loss, +120 ms spikes every 10 s) plus button mashing
  turned up a run of crashes and hangs, each traced with new instruments
  (heap walker, double-free and big-allocation logs, a watchdog, a thread
  and heap reader for stuck games):
  1. *Heap "corrupted" right after loads* — the snapshot's own fault: the
     32-bit address space ran out, a rollback log page could not be
     allocated, and the save dropped the page's change after Windows had
     already cleared its "written" flag. Now the shadow is always updated
     (older saves are dropped instead), the baseline copies only the used
     part of each heap (−530 MB), and pages of one repeated byte are logged as
     a marker (round-end logs fell from 300–550 MB to ~45 MB).
  2. *Hang at round ends* — the game frees textures from a countdown that
     advances once per *draw*; replays and catch-up frames don't draw, so the
     old round's 32 character textures (8 MB each) were still alive when the
     new ones loaded and the 832 MB Device Heap ran out (the allocator then
     retries forever). Now textures are released when an allocation actually
     fails.
  3. *Hang in the fight teardown* — at frame 9 the game creates 4 worker
     threads suspended and starts them later; a rollback across frame 9
     created them again and orphaned the first set. The first 16 frames now
     only run on confirmed input.
  4. *Stuck fight end* — the finished game stopped sending while the other
     still lacked its last inputs (packet loss). The finished game now keeps
     resending for 4 s; a game that waits 10 s for the other ends netplay
     and plays on locally.
  5. *C0000264 in a job-system worker* — lock tracking recorded a lock after
     taking it and forgot it before releasing it; a load in that gap
     overwrote a held lock. Now recorded before and dropped after.
- **Cheaper rollbacks.** Saves every second predicted frame (`save_every=2`;
  saves were a third of the frame time). A sampling profiler of replays
  showed ~75 % of the replayed object update was the characters' sprite
  pixel fill; replays now skip it and reset the sprite caches. Netplay work
  fell from ~5.7 to ~2.5 ms per frame; replayed object update from 1.06 to
  ~0.1 ms.
- **Result:** at 150 ms round trip with spikes, loss and mashing, many whole
  fights in a row with 0 desyncs and no crash or hang; median ~53 fps.
- **Open:** the HUD (win count, timer, health bar) flickers on rollbacks —
  ruled out so far: draw-cleanup timing, the sprite skip, frozen frames, the
  render update in replays; saving every second frame makes it worse. A
  character sprite can show a wrong frame once after a rollback (sprite skip).

**2026-11-28/29 — HUD flicker, long-run hangs, scripted input.**

- **HUD flicker fixed** (`[rollback] frozen_update=4`): frozen frames (stall
  or time-sync wait) now also run the HUD's sprite-layer updaters
  (`LSsLayer`, list `0x5C5074`) and the 2D managers. The afterimage step is
  skipped meanwhile, and a guard copies both character objects before that
  update and puts the afterimage trail back afterwards; at every fight end it
  logs which character bytes the update changed (so far: none).
- **Scripted input for the two-copy test** (`[netplay] local_input=2/3`):
  each copy plays its side's inputs from a `.bsr` replay (2) or mashes random
  input states taken from it, each held 1..`input_hold_max` frames, seeded by
  `input_seed` (3). Same seeds give the same fights every run, which makes a
  desync or hang reproducible.
- **More draws off the fight's generator:** the stage background manager
  (`BGStageManager`, vtable `0x55FCEC`) drew from it on one side only.
- **Music heap hang after a fight:** the stage music is one sound object
  stopped and played again each round. A rollback across such a restart
  stopped the new play but kept the reference the restored memory held for
  the old one, so the 40 MB track was never freed and the next screen's music
  didn't fit the 64 MB BGM heap. Fixed in `CollectReleases` (a sound counts
  as "still the same play" only if it started before the save). (A first fix
  went into the `audio_keep_newer` path, which netplay doesn't use.)
- **Device Heap hang mid-fight:** reading the allocator from the stuck game
  showed `0x2FF740` does **not** retry a failed allocation — it holds the heap
  lock and sleeps forever. The texture release on that Sleep (item 2 above)
  therefore never helped; 42 waiting 8 MB textures were found freed in a
  stuck game with a 183 MB hole. Now big Device Heap requests that would not
  fit release the waiting textures *first* (`PreAllocRelease`, allocprof.cpp).
- **Fight-end heap report:** in use / free inside (largest hole) / untouched
  top for all four heaps. Over 4 fights nothing grows.
- **Different stages per player cause desyncs.** Three desyncs (frames 4094,
  4470, 8842) all came with a different stage in each copy; two of them were
  a round-start voice roll (`0x1B24EF`) one copy made a frame earlier. With
  the same stage in both copies the same seeded fights ran 4 in a row
  (8095–15350 frames) with 0 desyncs. Netplay must use one stage for both
  players.
- **Result (2026-11-29):** 4 fights in a row, same stage, random mashing,
  150 ms simulated link: 0 desyncs, no hang, music and textures freed.

**2026-11-30 — offline rendering cost.**

- **Measuring:** every fight end logs frame times (percentiles, frames over
  17.5/20/25/33 ms, time per part of the frame) tagged with the stage (its
  music track size; training 10.3 MB); the previous log is kept as
  `bsmod.prev.log`. `[debug] profile_fight=1` samples the game thread
  (~1000/s, outside the pacing wait) and counts GL calls and texture
  uploads. Comparisons use one recorded fight replayed (`[netplay] mode=3`)
  on each stage - identical to the frame (checksums match the recording).
- **What it found:** the game thread mostly *waited* on the NVIDIA driver's
  own thread, at whichever call forced a sync: 64-108 `glGetFloatv`
  (max anisotropy, a constant) per frame, ~20 `glGetError`, 150-390 shader
  location lookups, 8-14 `glCheckFramebufferStatus`; the heavier stages made
  more of them. And character sprite pages (1024x2048 / 512x1024 BGRA) are
  re-uploaded whole each time a sprite frame is decoded into one - ~0.5 per
  frame, 4.2 / 1.2 ms each, 84 % with pixels already sent before (the
  game's sprite cache of 16 pages per character thrashes), the sprite
  covering only 16-25 % of the page.
- **Fixes (`[render]`, all on by default):** `cache_constants`,
  `skip_gl_errors`, `cache_locations` (extension pointers swapped in the
  game's .data globals; cleared on any link/delete), `cache_fbo_status`
  (per framebuffer, dropped on attach/delete), `partial_uploads` (only the
  rows from the first to the last non-empty one, with the previous sprite's
  rows, via glTexSubImage2D; first fill and anything else whole).
- **Offline baseline (same replayed fight, profiler off):**

  | | first measurement | now |
  |---|---|---|
  | game drawing per frame, training / heaviest stage | 3.7 / 4.7 ms | 1.8 / 2.1 ms |
  | frames over 20 ms, training / heaviest stage | ~1600 / ~1600 of 8094 | 452 / 628 |
  | 99 % of frames under | 23.75 ms | 22.75 ms |

  Average fps stays ~59.5 (the 60 fps cap). The remaining slow frames are
  mostly the leftover upload cost and frame pacing; the heavy stage keeps a
  small extra cost (~0.3 ms drawing).
- **Netplay, first numbers with these fixes** (two copies, same stage, 150 ms
  simulated link): 52-56 fps, game drawing 2.1-3.4 ms, the mode update
  (rollbacks + saves) 4.2-5.3 ms per frame, ~5-8 % of frames over 33 ms.
  Partial uploads work in netplay once rollback loads stopped resetting
  their tracking (only F2 loads do; GL contents are not restored by
  rollbacks). Scripted mashing (`local_input=3`) is now reseeded per fight,
  so every fight of a session repeats run to run.
- **Round transitions are not deterministic between the copies (open).**
  Same stage, same inputs, 0 desyncs in fight 1 - yet the round state
  (`[settings+0x18874]`: 0 in play, 2 KO / intro, 1 round call) went 2 -> 1
  at frame 4466 in one copy and 4467 in the other (offline replay: 4467).
  In fight 2 the gap was 4 frames (3004 vs 3008 after a KO at 2543 in both),
  and the round-start voice roll (`0x1B24EF`) fell 4 frames apart: 10
  checksum mismatches, then both ended on the same frame. So the length of
  the KO-to-next-round stretch depends on something outside the fight
  state - the round-start loading (32 character pages, the 0.6-0.8 s hitch)
  or a sound's real playing time are the suspects. This, not the stage, is
  likely behind the "different stage" desyncs (a heavier stage only loads
  longer). Next: find what ends state 2, and make it depend on fight frames
  only (or hold rollbacks/advance across the transition).
- **Traced (2026-11-30)** with hardware watchpoints (`[rollback] watch_round`
  1-3): the round state is set by commands in the app's task list
  (`0x098D70` runs the top task); the round call is queued (`0x0DC9C9`) when
  the battle's phase machine (`0x0C1000`, object at battle `+0x18`, "just
  changed" flag `+4`) enters it, and the step that drifted was phase 23 (the
  win pose) -> 27. Phase 23 (`0x0DF7DD..0x0DF959`) ends when a player
  presses a button (`0x2CA040`, mask `0xFFE`, or an input-manager object
  `0x9F091C` -> `0x195170` -> `[+0x14]`) or when `0x298E10` says the
  winner's voice line stopped - the voice table `0x61DB70` (32 x 0x18:
  sound data, character) and the sound data's playing count `+0x40`, which
  the audio engine drops in real time.
- **Fix: the win-pose voice in fight frames** (`[netplay] voice_sync=1`): in
  netplay a voice "plays" for samples (`+0x24`) / 48 kHz x 60 + 2 frames
  from the frame it entered the table (measured against real playback:
  within ~2 frames; the rate at `+0x20` is randomly pitched, so the nominal
  48 kHz is used). Starts are restored from a short history after rollback
  loads. Two-copy runs: rounds released on the same frame in both copies.
- **Disturbance replay test** (`[replay] disturb_every / disturb_max_ms /
  disturb_seed`, mode 3): seeded random pauses before frames, so real time
  (audio, loading, the frame clock) drifts against fight frames; with the
  existing scripted rollbacks and frozen frames. The fight-2 recording
  replayed under 230-460 pauses released the round on the same frame every
  time (the other copy's netplay frame - the recording copy was the odd one
  that run; not reproduced since). A later two-copy run had 0 desyncs in
  fights 1-2 with identical win-pose skip inputs in both copies; fight 3
  desynced from frame 0 - not different characters (the recorded "P2
  class" was the base `LObject`), see below.
- **Fights 3+ desynced from frame 0: a new fight at the same address.** The
  mod recognised a new fight by the battle object's address and never
  forgot it between fights; from fight 2 on the game rebuilt the battle at
  the same address. That fight then got no reseed at its first update, and
  the frozen-frame HUD guard kept the previous fight's (freed) character
  pointers and wrote "trail bytes" into whatever the new fight had there -
  before frame 0, differently per copy. Now the battle is forgotten as soon
  as the game leaves it, every fight gets a serial number (`BattleSerial`),
  and character tracking and the guard use it. A first-30-updates log
  (`fight start:`) shows both copies' starts update by update.
- **Result (2026-11-30):** 7 fights in a row, training stage, 150 ms
  simulated link, random mashing: **0 desyncs**, every round released on the
  same frame in both copies.

**2026-12-01 — out of memory around fight 9 fixed.**
- A leak report (`allocprof.cpp`, at every fight end: big Device-heap
  blocks still alive from two or more fights back, grouped by allocation
  call chain) showed one group growing 2 blocks (~24 MB) per fight: the two
  characters' voice banks (17.5 MB each), loaded at fight start. In the live
  process each old bank was held by per-play voice `RSoundData` objects with
  one reference left, no playing instances, and no pointer to them anywhere
  in the game.
- Bisect: `voice_sync=0` still leaked, so it was the rollback audio.
- **Cause:** each channel's XAudio2 voice object (`[ch+0x28]`, vtable
  `0x566390`, outside the restored memory) takes its own reference to the
  first sound played on it (`[impl+4]`) and keeps it across later plays
  until the channel is stopped (released in `0x2FDE10`). A rollback stops
  the sounds started after the target save, destroying their voice objects;
  if that first sound existed at the save, the restore brought its
  reference back with nobody left to drop it. Loads only replayed channel
  releases.
- **Fix:** every save lists all references the channels and voice objects
  hold (inside the save's copy, audio lock held); every load compares that
  with what is held now (inside the load's copy, threads suspended) and
  gives back each dropped one - instance counters too for a channel's. About
  half of all replayed releases are now voice objects' (180-560 per fight).
- **Also:** a copy that reached a fight first gave up on netplay after 10 s
  (the "other game stopped answering" timeout ran before the other game had
  joined) and played the fight alone. It now waits; the 10 s give-up starts
  once the other game has sent something in that fight.
- **Result:** 11 fights in a row, 0 desyncs, no out of memory; the voice-bank
  group is gone from the leak report, and both copies end each fight at a
  steady 335-530 MB of big Device-heap blocks (144 MB of them loaded once at
  startup). Game2 held some fight textures for a few fights longer (up to
  ~360 MB) before releasing them - the game's deferred texture release.

**2026-12-01 — sprite glitch after rollbacks (cut-off bodies, white boxes).**
- A/B: with `sprite_skip=0` none appeared, so the replays' skipped sprite
  pixel fill was the cause - but without the skip rollbacks cost 23-25 ms
  instead of 11-15 (replayed object update 1.6-2.3 ms/frame instead of
  0.2-0.6).
- **Cause:** sprite pages are uploaded while drawing (draw callback ->
  `0x2B3604` ... `0x2AA3DB`), from the page's CPU buffer; replays draw
  nothing. With the fill skipped, the slot marked as holding the replay's
  last frame kept older pixels. Emptying the sprite cache after the replay
  makes the next animation update decode again, but in hit-stop and super
  freezes the animation player does not run, and the game drew that slot:
  old pixels cropped to the new frame.
- Failed try: calling the animation player once more after the replay -
  translucent white boxes at the round start and characters shaking (the
  update does more than decode).
- Redoing every skipped fill after the replay fixed the look but cost
  ~7-10 ms per rollback (a fill writes the whole page, up to 8 MB).
- **Fix:** a skipped fill's inputs are kept (descriptor, holder with the
  sprite-data pointer and size, palette - copies, the originals are on the
  caller's stack). Each character's latest one stays pending after the
  replay; a live fill for that character drops it, and what is still
  pending at the end of the object update (v8, right before the draw) is
  redone. In a fight: ~100 dropped and 1-6 redone per 10 s; no white boxes
  or shaking, cut-off sprites rare (possibly afterimage slots, which use
  older poses). 0 desyncs.

**2026-12-01 — diagnostics off; clean netplay baseline.**
- New `[debug] diagnostics` (default 0) gates the investigation-only work:
  character fingerprints every netplay frame and dumps every 60 frames
  (~1,000 files a fight), random-number call stacks, the first-frames logs,
  HUD and big-allocation probes, the per-allocation leak tracker, the
  fight-end heap/leak reports, the audio call-site list. The test copies
  also dropped `[probes]` (21 hooked functions) and `watch_round`. Kept: the
  frozen-frame character guard (functional), snap2's full-range check, the
  10 s stats.
- **Baseline** (two copies, training stage, 150 ms simulated link with
  jitter, 2% loss and +120 ms spikes, random mashing; ~5.5 min of fights,
  both copies alike):

  | | per copy |
  |---|---|
  | fps per 10 s | median 49, lowest 39-41 |
  | stalls | ~130 per 10 s (~22% of frames) |
  | rollbacks | ~61 per 10 s, 5.4 frames re-run each, deepest 13 |
  | rollback | avg 14.6-15.3 ms, worst 194-285 ms |
  | load | 8.0 ms |
  | save (every 2nd frame) | 5.3-5.4 ms (snap2 copy 4.7) |
  | re-run frame | v7 0.43-0.47, v8 0.28-0.32, save 0.48-0.54 ms |
  | netplay work per frame | 3.9 ms avg; 28-30 frames over 16.7 ms per 10 s |

- Fight 3 desynced at frame 8276 (the round-start voice roll `0x1B24EF`
  one frame apart): round 3's KO -> round call (round state 2 -> 1) came
  at frame 7256 in one copy and 7254 in the other. Fixed below.

**2026-12-02 — round drift after a rollback: stale voice-table entry.**
- With seeded input the drift repeated at the same frames every run. A
  battle-phase log (`watch_round=3`: current / requested phase, wait counter
  per frame) showed the whole 2 frames came from the win pose (phase 23):
  one copy's final timeline left it at 7152, the other's at 7154 (the skip
  press). In the early copy, a third run of frame 7152 after a rollback load
  ended the win pose with no button pressed - through the "winner's voice
  finished" exit.
- **Cause:** `voice_sync` answered the voice check (`0x298E10`) from fight
  frames but, like the game, only for the character's *first* voice-table
  entry. Finished voices leave the table in real time (`0x297870` drops an
  entry once its playback has really ended); the load restored the table
  from the save, putting an old, finished voice back ahead of the new win
  voice, so "the first entry" was finished.
- **Fix:** the answer is "playing" if any of the character's entries is
  still playing in fight frames; entries finished in fight frames count as
  gone.
- **Result:** 10 fights in a row, 0 desyncs, round 3's call on frame 7256 in
  both copies. `watch_round` back off.

**2026-12-23 — unattended tests; sprite buffers out of the snapshot.**
- **`tools\soak.ps1`** runs the two-copy test by itself: it starts both copies
  with their own test settings (environment variable `BSMOD_INI`; `bsmod.ini`
  is not touched), the mod (`[test] fights`, `autotest.cpp`) skips the movie,
  plays the menu macro, confirms through the results, rematches and closes
  after N fights. The script fails on a desync, crash, hang, missing fight or
  low memory, and compares costs with `tools\soak-baseline.json`. `-Replay`
  replays one recording with scripted rollbacks in one copy (~2 min),
  `-Set section.key=value` A/Bs a setting. Logs in `test-runs\`. A copy commits
  ~2.5 GB in a fight; the first run, started with Unity open, exhausted the
  PC's memory, so the script now checks before and during a run.
- **Sprite buffers left out** (`[rollback] sprite_pages_out`): about two thirds
  of the pages a netplay save copied were the CPU side of the characters'
  sprite pages, a drawing cache. Saves and loads skip them; every decode is
  recorded per buffer, and a buffer that differs from what the restored state
  expects is decoded again before the draw if no live decode came first.
- The first automated runs found two bugs in it: the buffer's "freed" check
  also matched small neighbouring blocks, so the table filled up and the
  change turned itself off after a round; and a rollback to before a buffer
  existed left pixels where the memory had held something else (possibly heap
  bookkeeping). Ranges now remember the save they began after, and a load to
  that save or earlier restores them whole from the shadow.
- **Result**, same 3 seeded fights, average of both copies, 0 desyncs in both:

  | | before | sprite buffers out |
  |---|---|---|
  | fps (fight average) | 56.5 | 58.4 |
  | load | 5.7 ms | 3.1 ms |
  | live save | 3.8 ms | 2.4 ms |
  | rollback | 10.6 ms | 7.7 ms |
  | netplay work per frame | 2.9 ms | 2.1 ms |
  | frames over 16.7 ms of netplay work, per 10 s | 11.7 | 4.6 |
  | stalls per 10 s | 117 | 109 |

  Not comparable with the 2026-12-01 table (other programs were running then
  or not; fps there is per 10 s, menus included). (Stalls: see the next entry.)

**2026-12-23 — most stalls were self-made: rollbacks rewound the game's clock.**
- Netplay fights ran at ~67 game frames a second, not 60 (the ~58 drawn fps hid
  it), and replays with scripted rollbacks at ~100: both copies raced ahead,
  hit the prediction limit and waited for each other.
- **Cause:** the frame pacer object (`[0x5F36AC]`, a local of the startup
  function, so inside the snapshot) holds the time of the last frame
  (`+0x30`). A load put it back to the save's time, the next frame counted the
  rewound time again, and the game's update loop (`0x2B2830`) ran that many
  extra updates - on every rollback. Offline play has no loads, so it was
  never affected.
- **Fix:** loads keep the pacer's clock fields live (`kClockFields`,
  savestate.cpp). In netplay fights the game also uses its own fixed step
  (`[pacer+0xB9] = 0`, one update per drawn frame) and only the netplay driver
  catches up late frames (`[pacing] net_clock`).
- (First guess, wrong: the game rounding uneven frame times up. That code path
  is not used; counting updates per frame showed the real one.)
- **Result**, same 3 fights, average of both copies, 0 desyncs:

  | | before | clock kept live |
  |---|---|---|
  | game frames per second (goal 60) | 66.7 | 57.5 |
  | stalls per 600 frames | 109 | 18 (typically 12) |
  | frames re-run per rollback | 5.4 | 4.5 |
  | drawn fps | 58.4 | 59.2 |

  What is left is about one simulated lag spike per 10 s (~12 stalls) plus
  ~11 time-sync waits, together the missing 2.5 frames a second.

**2026-12-23 — sounds play on through rollbacks** (`[savestate] audio_keep_newer`, now on).
- A rollback used to stop every sound started since the save; the re-run started
  it again, audibly. Now those sounds play on: their channels are pointed at
  private copies of the sound data before the load (the originals are in the
  restored heap - keeping them had corrupted it), a re-run start of the same
  samples takes the running sound over, one already heard to the end is not
  repeated, and what the corrected frames never start is stopped afterwards.
  The idea (count each sound once) is from Angel.
- Hit effects share one sound object between plays on several channels, so a
  takeover adds one play to its counters instead of copying them.
- **Voice lines could differ** between a frame and its re-run, and between the two
  games: the private generator for variant picks was shared with drawing code. A
  pick now follows from the fight frame, that frame's random draws and the pick's
  number in the frame.
- **Replay check** (identical inputs, so every re-run sound should be the same):
  361 re-run starts played on, 11 already heard, 2 new, none stopped or restarted.
- **Two copies**, 3 fights, 0 desyncs: of 2,180 re-run sound starts, 2,059 played
  on, 16 had been heard, 105 were new; 49 mispredicted sounds were stopped. Speed
  and stalls unchanged. A 3-fight replay with the leak report on: no voice bank
  stays behind.
- Test tool fix: between fights the autopilot could press confirm in the first
  half second of character select and pick other characters; it now waits for the
  macro there, and `soak.ps1` fails a replay whose characters differ.

---

## 4. What we learned about the engine

Condensed; tables and offsets are in [re-notes.md](re-notes.md).

**Main loop.** Single render/main thread; per frame: pace (sleep), input
latch, appUpdate (managers, mode dispatcher → current game mode's `v4`),
present. A global pacer object decides how to wait (§6).

**Game modes.** `LMode` subclasses (title, select, battle, training, ...)
with 10 vfuncs; slot 4 is the per-frame update. Current mode pointer is a
global. A **sub-mode stack** (pause menu, dialogs) lives in a manager object.

**Memory.**
- Four `RFixedSizeHeap`s, each over one big arena with an in-arena TLSF
  allocator: **Main** 96 MB, **Device Heap** 832 MB, **BGM** 64 MB,
  **RANI Anime Data** 384 MB. The heap objects and the game's app/manager
  objects are **locals of the startup function**, i.e. they live on the main
  thread's stack for the whole session.
- `operator new` (`0x29CAF0`) allocates from a "current heap" (normally Main),
  falling back to CRT `malloc`.
- **34 per-class fixed-size object pools** (descriptors in `.data`, chunks
  carved from Main at boot, 24.5 MB).
- The battle step writes only ~247 KB of distinct Main memory per second, but
  it allocates from **shared engine pools**: scene nodes, meshes, nodes and
  sound data. Game logic, scene graph and audio are intertwined — there is no
  separable "sim-only" heap. (This is why the "separate sim heap" design was
  dropped in favour of whole-heap snapshots; §5, step 4.)

**Audio.** An audio manager with 32 channels; each playing sound owns an
`XAudio2Implementer` (`IXAudio2VoiceCallback`) in Main plus an XAudio2 source
voice. XAudio2's own thread calls back into those game objects. The game's
channel stop (`0x2FE590`) stops and destroys the voice safely.

**Threads and tasks.** Besides the render thread there is a **busy worker
thread** (a message-pump loop burning ~1 core) and several loader/audio
threads. Threads run their queued tasks through `0x3407C0`; a thread registry
lock sits in `.data`.

**Rendering.** OpenGL, mostly fixed-function plus GLEW extensions. The game
**updates textures and vertex buffers in place** (glyph caches, UI, sprite
data) and **caches GL state on the CPU**, skipping redundant GL calls.

**RNG.** Global `RRandomXor32` objects in `.data`, called 25–40×/frame in
battle.

---

## 5. Hurdles and roadblocks (savestate v1)

Each row was a real failure seen in testing. "Lesson" is what it taught us
about the game or about savestates in general.

| # | Symptom | Root cause | Fix | Lesson |
|---|---|---|---|---|
| 1 | F1 froze the game for minutes | Lock scan made one `VirtualQuery` per candidate pointer in 96 MB | Readable-page bitmap built once per save | Never do syscalls per word of a big scan |
| 2 | F2 crashed (`0xDDDDDDDD`), then froze forever | "Lock-shaped" heuristic matched ~2,100 TLSF bitmaps; keeping them "live" mixed two allocator states. Game's alloc then `Sleep(100)`-looped forever holding the heap lock | Only keep locks that are actually held | Corrupting an allocator shows up as a *freeze*, not a crash, in this game |
| 3 | F2 crashed again | "Strong" lock matches were doubly-linked list nodes (same shape) | Keep a lock live only if it's held by a thread that exists (Toolhelp) and isn't us | Shape-based detection is unsafe in heap data |
| 4 | F2 crashed in XAudio2 + audio channel update | Main holds live audio state that XAudio2 (outside the snapshot) points into | **Audio quarantine**: stop all 32 channels before every save and load | External systems must be quiesced, not snapshotted |
| — | Design pivot | Allocation profiling showed sim allocates from shared render/audio pools | Dropped "separate sim heap"; kept whole-heap snapshots + quarantines | Measure before designing |
| 5 | Process vanished (`0xC0000409` fast fail) | Main objects own blocks in other heaps → after load, a double free → TLSF `abort()` | Snapshot **all four heaps**, heaps 1–3 only up to a tracked **high-water mark** (+ last page for the TLSF sentinel); `abort()` hooked to log | Ownership crosses heap boundaries |
| 6 | Freeze; `STATUS_RESOURCE_NOT_OWNED` in the worker thread | Worker took a lock in `.data` *during* the copy, which overwrote it | **Suspend all other threads** during the copy (after taking audio + heap locks) | Nothing may run while memory is being replaced |
| 7 | Projectile invisible after F2 (but still hit) | Its GL buffers/textures were deleted after the save; memory restore can't revive GPU objects | **GL object journal**: defer `glDelete*` while a savestate exists; save flushes, load revives and deletes post-save creations | GPU objects are external state |
| 8 | Crash after loading a save taken mid-**training restart** | Snapshot of a half-done transition | **Stability gate**: refuse F1/F2 for 30 frames after async allocs, > 250 GL objects/frame or > 1500 allocs/frame | Some moments are not restorable; refuse them |
| 9 | Crash after two loads 200 ms apart (garbage data blob) | Worker thread suspended halfway through an engine task | **Task gate**: SRW lock around `0x3407C0`; save/load wait (≤ 100 ms) for running tasks | Suspend threads only at safe points |
| 10 | Crash loading with the pause menu open | Manager (with the sub-mode stack) lives on the main thread's stack, not in a heap | Snapshot the **startup function's stack frame** (~15 KB) | Not all game state is heap state |
| 11 | Garbled UI text after F2 | Glyph/UI textures updated in place; pixels not restored | **Texture backup**: first update after a save reads the texture back; load re-uploads | GPU *contents* are external state too |
| 12 | HUD drew whole texture atlas pages | Game's CPU-side GL state cache restored, real GL state not | **GL state capture/restore** (bindings, enables, blend/depth/etc.) | Engines cache driver state |
| 13 | HP bar stayed at post-save value; HUD garbled ~10 frames | HUD geometry in GL buffers, rebuilt only on change | **Buffer backup** (BufferData/SubData/Map) | Same as #11, for buffers |

Two diagnostic tools made most of these findable:
- **Crash logger** (`src/mod/crashlog.cpp`): vectored handler + unhandled
  filter + hooked CRT `abort()`, logging registers and a call chain.
- **Thread snapshot** (`tools/threadsnap.ps1`): attaches from outside, briefly
  suspends each thread of a *frozen* game and prints EIP and call chain. This
  found bugs #2 and #6.

---

## 6. Latency and frame pacing

**Findings.**
- The game is light: battle step ~0.1 ms, whole update 0.3–0.7 ms, input read
  ~2–3 ms before present. Sluggishness is **presentation**, not performance.
- The game paces itself with a timer: `Sleep((int)(16.67 ms − elapsed))` in
  the frame callback. Integer sleeps cause frame-start jitter (p95 ~21–22 ms).
- It runs **windowed (1280×720)** by default. With V-sync on, `SwapBuffers`
  still returns in 0.4 ms: the Windows compositor presents, adding latency.
- The game **boots windowed even when fullscreen is selected**, then switches.
- **Danger found:** forcing V-sync pacing in a window made the game run at
  ~1000 fps (game logic once per frame ⇒ ~16× speed). Game speed is tied to
  frame rate, so any pacing mode must hold exactly 60 Hz.

**Measured (user session).**

| Setup | p95 frame time | Missed frames / 300 |
|---|---|---|
| Windowed | ~22.5 ms | 0–4 |
| Fullscreen | ~19 ms | 0–2 |
| Fullscreen + glFinish | 16.8 ms | 5–9 |
| Fullscreen + V-sync pacing + glFinish (settled) | ~17.0 ms (exact 16.67 avg) | 0–2 |
| Windowed + glFinish | 26–33 ms | 10–57 (worse) |

**What the mod provides** (`src/mod/pacing.cpp`, `src/mod/latency.cpp`):
- `[pacing] mode` — 0 game, **1 precise timer (default)**, 2 V-sync pacing
  (fullscreen + ~60 Hz only; continuously checked, falls back to precise if a
  60-frame average leaves 16.0–17.3 ms, i.e. if game speed would drift).
- `[latency] finish` — glFinish after SwapBuffers (F9).
- Latency stats every 300 frames; beeps report mode changes.
- Recommendation to players: **fullscreen**; V-sync pacing + glFinish when
  stable.

---

## 7. Savestate v1 — how it works now

**Scope** (~779 MB): game.exe `.data`, the startup function's stack frame
(~15 KB), all of Main (96 MB), and Device/BGM/RANI up to their high-water
marks (≈541/22/119 MB) plus each arena's last page.

**Save (F1)**, ~230 ms:
1. Refuse if not in battle, or if the stability gate says "mid-transition".
2. Build copy ranges; first save of a battle scans for lock objects (~0.5 s).
3. Stop all sounds.
4. Close the task gate (wait ≤ 100 ms for running engine tasks, else refuse).
5. Take the audio lock, then all heap locks; suspend all other threads.
6. Copy; resume threads; release locks; open the task gate.
7. GL: flush deferred deletes, drop texture/buffer backups, capture GL state.

**Load (F2)**, ~210 ms: same steps 1 and 3–6, but copying back (keeping the
live bytes of locks held by other threads and of the locks we hold), then:
GL journal (revive deferred, delete post-save objects) → texture backups
(~60 MB) → buffer backups (~650 KB) → GL state restore.

The savestate is dropped automatically when the battle ends.

---

## 8. Code map

| File | Purpose |
|---|---|
| `src/proxy/*` | Generated winmm.dll forwarders and loader |
| `src/mod/main.cpp` | Init, frame hook (SwapBuffers), hotkeys |
| `src/mod/rva.h` | All known game addresses |
| `src/mod/hooks.*`, `iat.*` | MinHook wrapper (RVA based), IAT hooks |
| `src/mod/log.*`, `crashlog.*` | Log file/console; crash and abort logging |
| `src/mod/probes.*` | Config-driven call probes, stack scans |
| `src/mod/battle.*` | Battle step hook, input latch gating, F6/F7/F8 |
| `src/mod/memscan.*` | F4 one-frame memory diff |
| `src/mod/allocprof.*` | F5 allocation profiler; per-heap high-water marks |
| `src/mod/savestate.*` | F1/F2 savestate core |
| `src/mod/audio.*` | Live audio through loads (kept state, per-save sound records, replayed cleanup), audio probe |
| `src/mod/taskgate.*` | Task gate around the engine task pump |
| `src/mod/stability.*` | Mid-transition detection |
| `src/mod/gljournal.*` | Deferred GL deletes |
| `src/mod/texbackup.*`, `bufbackup.*` | GPU texture / buffer content backups |
| `src/mod/glstate.*` | GL state capture/restore |
| `src/mod/latency.*`, `pacing.*` | Latency stats, frame pacing modes, beeps |
| `src/mod/determinism.*`, `clockprobe.*` | F11 determinism test, RNG hooks, clock-read probe |
| `src/mod/arena.*` | Heap arenas allocated with write-watch |
| `src/mod/snap2.*` | Incremental dirty-page snapshots with a ring of 8 |
| `src/mod/rollback.*` | F12 rollback stress test; netplay driver (rollback, stalls, catch-up, saves of unconfirmed frames); private generators (render, sound, effects, display); desync dumps |
| `src/mod/netplay.*` | Netplay core: input exchange and prediction, simulated link / UDP, time sync, checksums, device read and queue handling |
| `src/mod/locktrack.*` | Locks held by other threads (kept live by loads) |
| `src/mod/macro.*` | Menu macro: record (Home) and replay (End) the trip into a fight |
| `src/mod/autotest.*` | Unattended test runs: menus, rematches, closing after N fights |
| `tools/soak.ps1` | Runs the two-copy test (or a one-copy replay check) by itself, checks both logs, compares with the baseline |
| `src/mod/overlay.*`, `version.h` | Title label, in-fight stats strip, build check warning |
| `src/mod/window.*` | Remembers the window's position and size |
| `src/mod/hudprobe.*` | Diagnosis: HUD calls per kind of netplay frame |
| `src/mod/frameprof.h` | Per-frame time breakdown for slow-frame reports |
| `tools/*.ps1` | Proxy generator, RTTI extractor, disassembler, pool scanner, thread snapshot |

**Hotkeys:** F1 save · F2 load · F3 stack log · F4 memory diff · F5 allocation
profile · F6 pause · F7 frame advance · F8 double speed · F9 glFinish ·
F10 cycle pacing · F11 determinism test · F12 rollback stress test · Insert
stats strip · Home record menu macro · End play menu macro (all copies).
Controller: right stick click = save, left stick click = load. Low beep =
request refused (see log).

**Two-copy netplay test:** `game\bsmod.ini` and `game2\bsmod.ini` carry
`[netplay] mode=2` with `side`, `port`, `remote`, `local_input` (game2 echoes
P1); `game2\bsmod.ini` reads the macro from `..\game\macro.bin`. `build.ps1
-Install` installs into both folders. `udp_sim=1` (with `sim_latency_ms`,
`sim_jitter_ms`, `sim_loss_percent`, `sim_spike_*`) delays the copies' packets
like a real connection. Rollback tuning: `[netplay] save_every`,
`[rollback] sprite_skip`, `gc_catchup`, `frozen_hud`, `resim_render_update`;
diagnosis: `[savestate] heap_check`, `[rollback] profile_resim`.

---

## 9. Known limitations

- **Netplay frame rate** (unattended two-copy test 2026-12-23, ~200 ms round
  trip with jitter, loss and spikes): ~59 drawn fps, the fight itself at
  57.5 of 60 frames a second (stalls ~2-3%, mostly during lag spikes, and
  time-sync waits); a rollback costs ~7.3 ms on average (load ~2.9 ms) and a live save ~2.4 ms every
  second frame.
- Shadow memory for snapshots is ~1.2 GB of address space, and the first save
  of a fight takes ~0.3 s.
- Audio: an F2 load stops sounds started after the loaded save. A sound that a
  rollback cancels is cut off; one the corrected frames start late plays late.
- GPU contents are not restored under rollback (no visible effect). For
  F1/F2: render-to-texture (FBO) contents, compressed/3D textures and mip
  levels other than 0 are not restored.
- After a rollback, a character's afterimage can rarely show a cut-off pose
  for a frame (afterimages use older sprite slots, which the sprite-skip redo
  does not refresh).
- F1/F2 saving is refused for half a second around heavy transitions
  (restart, big effects).
- Both players must pick the same stage for now (stage choice is not synced;
  a different stage once desynced at round starts - possibly the round
  drift fixed on 2026-12-02, not retested).
- Steam P2P is not implemented (UDP only); everything is tested with two
  copies on one PC.
- All addresses are for one game build (PE timestamp 1617093048).
- Investigation diagnostics are still built in, off by default
  (`[debug] diagnostics`, `[rollback] watch_round`).

## 10. Next steps

1. ~~Phase 4 — determinism test~~ — done; see the timeline.
2. **Phase 5 — fast savestate**: done except one optional item (shrink the
   1.2 GB shadow).
3. **Phase 6 — netplay** (in progress). Done: driver, simulated link, UDP
   two-copy test, time sync, checksums, scripted test input, memory leaks
   (music, voice banks), sprite glitch, round-transition drift, diagnostics
   behind a switch, clean baseline. Plan (2026-12-01, with the Angel / Arcana
   Heart 3 research as a reference):
   1. **Cheaper rollbacks** (partly done 2026-12-23: 7.3 ms on average): break the ~8 ms load into its parts; keep out of
      saves and loads the memory that does not affect the fight (drawing,
      audio, texture caches) - Angel copies only ~2.4 MB of listed state; try
      skipping drawing-only work in re-runs (checked with the replay test).
      Goal: typical rollback under ~5 ms, worst under ~10 ms.
   2. **Steady 60 fps at 150-200 ms** (2026-12-23: 57.5 of 60 game frames a second,
      ~2-3% stalls): if wanted, a larger prediction window (10-12
      frames, bigger save ring) once rollbacks are cheap, input delay that
      follows the ping, time-sync tuning, a high-resolution waitable timer.
      Goal: no stalls outside spikes, no frame over 16.7 ms.
   3. ~~Sounds through rollback~~ — done 2026-12-23. Left: afterimage slots after a
      rollback.
   4. **Steam P2P:** private tagged channels, a version byte per message,
      compact variable-length fields, a 500 ms ping that also detects the mod;
      tell the player when a desync happens.
4. **Later:** each player picks their own stage (record fights on the
   training stage, replay them with `[netplay] mode=3` on every other stage,
   fix differences until all play back identically); compressed replays
   with a checksum header; hitbox viewer and hide-HUD (look for the game's
   own debug flags first); controller hot-plug (check XInput vs
   DirectInput).
