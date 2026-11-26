#pragma once

namespace mod {
// Installs a vectored exception handler that logs access violations and other
// fatal exceptions (registers, faulting code as an RVA, and the candidate call
// chain) to bsmod.log before the game dies. It never handles the exception.
void CrashLogInstall();
}  // namespace mod
