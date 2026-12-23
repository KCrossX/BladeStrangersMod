# Joining BSIM: merge plan

Status: accepted by the author with changes, which are worked in here (draft 3, 2026-12-24). Target: CodeEpsilon-5's
[Blade Strangers Improvement Mod](https://github.com/CodeEpsilon-5/BladeStrangersImprovementMod)
(BSIM), read at 0.5.0-rc.1 (commit `f55a8ab`).

**Approach:** BSIM stays the base. We bring over what it lacks as extensions or small
changes, one topic at a time, each measured in BSIM itself. We don't merge the two
code bases: they save the game, hook it and handle sound in different ways.

**The author is doing the extension split** in 0.6.0, which isn't public yet. By their account,
extensions there load from a folder, and several can run around each tick, with the rollback always
innermost: the others see each tick once, without the replays. No code in their tree until 0.6.0 is out.

## Working rules (from their `AGENTS.md` and guide)

- An extension lives in `src/extensions/<name>/` and never includes anything from the loader or
  another extension. Game addresses go in `src/shared/addresses.h`.
- Never silence a compiler or lint warning without the maintainer's permission.
- Descriptive names, trailing return types, small changes, cleanups kept apart.
- A function of the game can be hooked only once, by whichever DLL does it first.
- Check both builds: the normal one, and `-DBSR_TESTS=OFF`, which players get.
- Say what was tested and what wasn't. No tags, releases or pushes to `main`.
- We work on branches in their repository and open pull requests. `main` is protected.

## What stays behind

| Ours | Why |
|---|---|
| Own netcode, our GekkoNet integration | BSIM plays online with GekkoNet already |
| Our plans for Steam, handshake and "connection lost" | BSIM uses the game's own online mode |
| Savestate engine, sound and sprite handling | BSIM has its own; swap parts only if a comparison shows a clear gain |
| Voice-line timing | BSIM's fixed wait is the better design (see below) |

## Steps

### 0. Interface (the author's side)
- Settled in 0.6.0: more than one `around_tick`, in a fixed order.
- Open, suggested by the author's review and waiting for their decision:
  - **Shared saving and loading**, offered through the core.
  - An **"offline only" type**, which the loader switches off for online matches. Without it,
    the training tools would be refused: pausing and loading count as gameplay changes, which 0.6.0
    refuses even offline.

### 1. Build BSIM and measure it on this PC (no code)
- Build in Ubuntu 24.04 (WSL) and install into a separate copy of the game. A build of our own is
  needed, because the released one has no test keys.
- `F3` (GekkoNet stress test, 7 ticks replayed on every tick) and `F4` (rollback stress
  test) run offline in one copy. Run them on a light and a heavy stage.
- The release notes for 0.4.8 say about 4 ms on average on one Windows PC. That covers the whole tick,
  replays included, so it can't be compared with our 8 ms per rollback. Our own stress test (`F12`)
  on the same characters and stages gives a closer comparison.
- **Measured 2026-12-24** (tables in `re-notes.md`): 5.3-6.8 ms on average with 7 ticks replayed on every
  tick, on a light and a heavy stage. The game crashed later, probably because the test rolled back over
  the end of a match.
- The game's minimum specs are a 2 GHz Core Duo and "An OpenGL compatible GPU", far below this PC.
  Always give the test PC with the numbers, and measure on a slow PC before calling something fast enough.
- **Done when:** the author has numbers from a second Windows PC.

### 2. Drawing speedups: the first extension
- From `src/mod/glfast.cpp`: answer repeated driver questions from a cache (constants, shader
  locations, framebuffer checks, errors). BSIM does none of this.
- A good first one: it needs no `around_tick`, no saving and none of the game functions that BSIM
  hooks, and the fight is unchanged (`kUnchanged`).
- Hiding graphics errors from the game (`skip_gl_errors`) gets a switch of its own.
- Partial sprite uploads touch what `textures.cpp` in the rollback does. Measure separately,
  later.
- **First version works** (2026-12-24, local only): drawing takes about 40 % less of the game thread's time,
  see `re-notes.md`. Left: adapt it to 0.6.0, test a match online, update their README and release scripts.
- **Done when:** frame times are better with it on, and the picture is unchanged.

### 3. Two copies on one PC
- A test-only connection between two copies in offline versus, with adjustable ping, jitter,
  loss and spikes, plus our unattended driver (`tools/soak.ps1`, `autotest.cpp`, `macro.cpp`).
- BSIM has been played online at about 95 ms. Well above 100 ms is still untested. Its own simulated
  tests use a small fake game; this adds the real one.
- Limit: it doesn't go through Steam or the game's online mode. A real online match still needs
  two accounts that own the game.
- Before frame timing, so that bad connections can be tested before the timing is touched.
- The biggest piece, so agree on the design first.

### 4. Precise frame timing
- From `src/mod/pacing.cpp`: only the precise 16.667 ms wait, in place of the game's sleep-based one.
  Offline first.
- Not our change to how the game catches up online: the rollback already does its own slowing down.
- Online only after it has been tested with step 3 and played.

### 5. Training mode extension
- Savestates, pause and frame advance, with their own menu tab. Depends on both open
  points in step 0.

### 6. Wind down this repository
- README points players to BSIM. The repository stays up for its notes and history.

## Worth sharing now

**A skipped win pose can be rolled back into a desync.** Leaving the win pose stops the winner's
voice for real. If a rollback then goes back to before the skip, the replay finds the voice
already silent, takes the line for finished, and leaves the pose early. Found with seeded random
inputs (both copies skipped at frame 3309; after a rollback one of them left at 3306). A fixed wait
like BSIM's cured it in our mod: the same fights then stayed in sync.

From reading the code, BSIM is not affected: during online rounds its wait is a fixed 120 ticks, kept
with every save, and doesn't ask the voice (`kLineWaitTicks` in `voices.cpp`). The author
confirmed this, so that wait should stay. A possible refinement is that 120 ticks may cut longer lines short.
