# GekkoNet (vendored)

- Source: https://github.com/HeatXD/GekkoNet, commit
  `14cbd83db794049fab0ab7940d83345298117b7d` (2026-12-12). BSD 2-Clause, see `LICENSE`.
- `thirdparty/zpp`: zpp_bits, as shipped with GekkoNet (its own `LICENSE`).
- Left out: asio (the mod has its own transport; built with `GEKKONET_NO_ASIO`),
  examples, docs, project files.
- Local change, marked `[BladeStrangersMod addition]`: `gekko_confirmed_frame()`.
  The rollback driver needs it to decide which frames to save.

`build.ps1` builds it as `build\gekkonet.lib` (C++20), only when a source changed.
