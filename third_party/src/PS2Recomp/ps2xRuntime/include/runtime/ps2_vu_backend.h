#pragma once

class PS2Memory;
class PS2Runtime;

// Install on the EE executor after memory initialization. True when either unit uses kzvu.
bool dodKzvuInstall(PS2Runtime &runtime, const char *mode);
void dodKzvuUninstall(PS2Runtime &runtime);

namespace dodkzvu
{
    // Called before replacing runtime memory or destroying its owner. No copy or allocation is needed.
    void releaseForMemoryReset(PS2Memory &memory) noexcept;
}
