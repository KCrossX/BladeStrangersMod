# Blade Strangers Rollback

An experimental mod that adds **rollback netcode** and **savestates** to the
PC (Steam) version of *Blade Strangers*.

> **Work in progress. You can't play online with it yet.** Rollback works
> between two copies of the game connected directly (UDP), and so far that has
> only been tested with both copies on one PC. Playing through Steam is planned.
> There is no ready-made download; you have to build the mod yourself.
>
> For rollback in the game's online matches today, see CodeEpsilon-5's
> [Blade Strangers Improvement Mod](https://github.com/CodeEpsilon-5/BladeStrangersImprovementMod).

## What works

- **Savestates** in training mode: save and load at any moment.
- **Rollback fights** between two copies of the game, with input delay,
  prediction, time sync and desync detection. Sound keeps playing through
  rollbacks.
- **Replays** of those fights, saved as both players' inputs. Playing one back
  checks every frame against the recording.
- **Smoother frames:** more even frame timing and less drawing overhead.
- **Practice tools:** pause, frame advance and double speed.
- **On-screen strip** with ping, rollback and frame times.

In unattended tests on one PC, with a simulated connection of about 180 ms
round trip plus packet loss and lag spikes, fights run at about 59 of 60 frames
per second and stay in sync. Real connections and other PCs are untested.

## What doesn't work yet

- Online play through Steam (rooms, matchmaking, invites).
- A check before the fight that both players have the same version and settings.
- A proper "connection lost" message: the fight just continues locally.
- [GekkoNet](https://github.com/HeatXD/GekkoNet) as the netcode is built in
  (`engine=1`) but not yet tested in the game. The mod's own is the default.

More in [Known limitations](docs/development-history.md#9-known-limitations).

## Requirements

- Your own copy of Blade Strangers on Steam, with Steam running. No game files
  are included here.
- The game build with PE timestamp `1617093048`. With any other build the mod
  shows a warning on screen.
- Windows and Visual Studio 2022 with the **Desktop development with C++**
  workload.
- For a fight between two copies on one PC: about 7 GB of free memory.

## Build and install

Use a **copy** of the game, not your Steam folder.

1. Clone this repository.
2. Copy the contents of your Blade Strangers folder (Steam: right-click the
   game > Manage > Browse local files) into a new folder `game` in the
   repository.
3. In `game`, create a text file `steam_appid.txt` containing `565170`, so that
   the copy starts without going through the Steam folder.
4. In PowerShell, in the repository folder:

   ```powershell
   powershell -ExecutionPolicy Bypass -File .\build.ps1 -Install
   ```

   This builds `build\winmm.dll` and copies it into `game`, with a default
   `bsmod.ini` if there is none.
5. Start Steam, then `game\game.exe`. The title screen shows the mod's name and
   version.

**To remove it**, delete `winmm.dll` from the game folder. The mod doesn't change
any of the game's own files.

Please don't use the mod in the game's normal online matches: that is untested.

## Controls

| Key | What it does |
|---|---|
| F1 / F2 | Save / load a state (controller: click the right / left stick) |
| F6 | Pause the fight |
| F7 | Advance one frame |
| F8 | Double speed |
| F9 | Low-latency mode |
| F10 | Change the frame timing mode |
| Insert | Show or hide the strip |
| F3, F4, F5, F11, F12 | Developer tools and tests |
| Home / End | Record / play a menu macro (for tests) |

Settings are in `bsmod.ini` next to `game.exe`; each one is explained in
[config/bsmod.ini](config/bsmod.ini). The log is `bsmod.log`.

## Rollback between two copies

In `bsmod.ini`, under `[netplay]`:

| Setting | Player 1 | Player 2 |
|---|---|---|
| `mode` | `2` | `2` |
| `side` | `1` | `2` |
| `port` | `7000` | `7001` |
| `remote` | `127.0.0.1:7001` | `127.0.0.1:7000` |

Both copies then start the same offline 2-player versus fight with the same
characters. Menus aren't connected, so each copy has to be taken there
separately. `udp_sim=1` adds a simulated delay to try it at a higher ping.

Packets are neither encrypted nor authenticated. Only connect to people you
trust.

## How it works

The mod is a `winmm.dll` that the game loads from its own folder. It saves the
fight's memory every few frames. When the other player's real input differs from
the guess, it loads an earlier save and replays the frames since then with the
right input.

- [Development history](docs/development-history.md): what was built, and what
  went wrong on the way.
- [Reverse-engineering notes](docs/re-notes.md): addresses, structures and
  measurements.
- `src/proxy` has the `winmm.dll` part, `src/mod` the mod itself, and `tools`
  the test and analysis scripts. `tools/soak.ps1` plays and checks two-copy
  fights by itself.

Much of the code and documentation was written with Claude, an AI assistant.

## Reporting a problem

Open an issue with what you did, what you expected, and `bsmod.log` from the game
folder. Look through the log first: it can contain folder paths from your PC,
including your Windows user name.

## Credits

- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu
- [GekkoNet](https://github.com/HeatXD/GekkoNet) by Jamie Meyer, which includes
  [zpp_bits](https://github.com/eyalz800/zpp_bits) by Eyal Z
- [Blade Strangers Improvement Mod](https://github.com/CodeEpsilon-5/BladeStrangersImprovementMod)
  by CodeEpsilon-5, used with permission as a reference for how the game's online
  mode works

## License

Copyright (C) 2026 KCrossX.

This program is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License, version 3, as published by the Free
Software Foundation. It comes without any warranty. See [LICENSE](LICENSE).

An additional permission lets you combine it with Blade Strangers and share the
result: see [LICENSE-EXCEPTION.txt](LICENSE-EXCEPTION.txt). The libraries in
`third_party` keep their own licenses, listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

If you share a built copy, include these three files and make the source code it
was built from available.

This is an unofficial fan project, not affiliated with or endorsed by the makers
or publishers of Blade Strangers. The game and its name belong to their owners.
