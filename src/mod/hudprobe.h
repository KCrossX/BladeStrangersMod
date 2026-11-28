#pragma once
namespace mod {
void HudProbeInstall();
void HudProbeSetKind(int kind);  // 0 live, 1 frozen, 2 re-simulated, 3 catch-up
void HudProbeFrame(int kind);
void HudProbeReport();
}  // namespace mod
