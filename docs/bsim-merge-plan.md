# Joining BSIM: merge plan

Status: draft 2, 2026-12-24. Target: CodeEpsilon-5's
[Blade Strangers Improvement Mod](https://github.com/CodeEpsilon-5/BladeStrangersImprovementMod)
(BSIM), read at 0.5.0-rc.1 (commit `f55a8ab`).

**Approach:** BSIM stays the base. We bring over what it lacks as extensions or small
changes, one topic at a time, each measured in BSIM itself. We don't merge the two
code bases: they save the game, hook it and handle sound in different ways.

**The author is splitting the mod into extensions** after testing 0.5.0-rc.1. In that
build the rollback is already a DLL of its own (`bsim/bsim_rollback.dll`), and
`docs/extensions.md` is the guide for writing others. `winmm.dll` can't load any others
yet. We don't write code in their tree until the split is done.

## Working rules (from their `AGENTS.md` and guide)

- An extension lives in `src/extensions/<name>/` and never includes anything from the loader or
  another extension. Game addresses go in `src/shared/addresses.h`.
- Never silence a compiler or lint warning without the maintainer's permission.
- Descriptive names, trailing return types, small changes, cleanups kept apart.
- A function of the game can be hooked only once, by whichever DLL does it first.
- Check both builds: the normal one, and `-DBSR_TESTS=OFF`, which players get.
- Say what was tested and what wasn't. No tags, releases or pushes to `main`.
- Their written rule is patch files by e-mail or Discord. We have write access, so ask whether
  branches and pull requests are fine.

## What stays behind

| Ours | Why |
|---|---|
| Own netcode, our GekkoNet integration | BSIM plays online with GekkoNet already |
| Our plans for Steam, handshake and "connection lost" | BSIM uses the game's own online mode |
| Savestate engine, sound and sprite handling | BSIM has its own; swap parts only if a comparison shows a clear gain |
| Voice-line timing | BSIM's fixed wait is the better design (see below) |

## Steps

### 0. Feedback before the split
Our training tools need two things that the interface doesn't have:

- **Saving and loading.** Only the rollback can do it, and extensions can't use
  each other. The rollback could offer save and load through the core, or that code could move
  into the core.
- **More than one `around_tick`.** Pause and frame advance have to decide whether a tick
  runs. With the rollback also there, the order has to be fixed, and training tools must be
  off in online matches.

### 1. Build BSIM and measure it on this PC (no code)
- Build in Ubuntu 24.04 (WSL) and install into a separate copy of the game. A build of our own is
  needed, because the released one has no test keys.
- `F3` (GekkoNet stress test, 7 ticks replayed on every tick) and `F4` (rollback stress
  test) run offline in one copy. Run them on a light and a heavy stage.
- The release notes for 0.4.8 say about 4 ms per rollback on the author's Windows PC, less than ours
  (about 8 ms, measured differently and with two copies running). So saves and loads are probably
  not worth offering.
- **Done when:** the author has numbers from a second Windows PC.

### 2. Drawing speedups: the first extension
- From `src/mod/glfast.cpp`: answer repeated driver questions from a cache (constants, shader
  locations, framebuffer checks, errors). BSIM does none of this.
- A good first one: it needs no `around_tick`, no saving and none of the game functions that BSIM
  hooks, and the fight is unchanged (`kUnchanged`).
- Partial sprite uploads touch what `textures.cpp` in the rollback does. Measure separately,
  later.
- **Done when:** frame times are better with it on, and the picture is unchanged.

### 3. Even frame timing
- From `src/mod/pacing.cpp`: a precise 16.667 ms timer instead of the game's sleep-based one.
  BSIM has nothing like it.
- Riskier: GekkoNet keeps both players in step online. Off by default until it has been played
  online.

### 4. Training mode extension
- Savestates, pause and frame advance, with their own menu tab. Depends on step 0.

### 5. Two copies on one PC
- A test-only connection between two copies in offline versus, with adjustable ping, jitter,
  loss and spikes, plus our unattended driver (`tools/soak.ps1`, `autotest.cpp`, `macro.cpp`).
- BSIM has been played online at about 95 ms. Well above 100 ms is still untested. Its own simulated
  tests use a small fake game; this adds the real one.
- Limit: it doesn't go through Steam or the game's online mode. A real online match still needs
  two accounts that own the game.
- The biggest piece, so agree on the design first.

### 6. Wind down this repository
- README points players to BSIM. The repository stays up for its notes and history.

## Worth sharing now

**A skipped win pose can be rolled back into a desync.** Leaving the win pose stops the winner's
voice for real. If a rollback then goes back to before the skip, the replay finds the voice
already silent, takes the line for finished, and leaves the pose early. Found with seeded random
inputs (both copies skipped at frame 3309; after a rollback one of them left at 3306). A fixed wait
like BSIM's cured it in our mod: the same fights then stayed in sync.

From reading the code, BSIM is not affected: during online rounds its wait is a fixed 120 ticks, kept
with every save, and doesn't ask the voice (`kLineWaitTicks` in `voices.cpp`). So that wait should
stay. A possible refinement is that 120 ticks may cut longer lines short.
