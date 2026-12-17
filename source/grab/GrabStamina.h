#pragma once

class CPed;
class CPlayerPed;
class CGrabContext;

// Grabbing runs on the player's sprint energy, the value the stamina bar shows.
// Holding and jabbing drain it, and once it is low the victim can break free.
namespace GrabStamina {
    [[nodiscard]] bool CanStartGrab(CPlayerPed* player);

    // Call once per frame after the game has processed the peds. Pass no context
    // when the player is not grabbing.
    void Update(CPlayerPed* player, CGrabContext* context);

    // Returns true when the jab used up the last of the stamina
    bool OnJabHit(CGrabContext& context);

    // 0 while the hold is safe, rising to 1 as the stamina runs out
    [[nodiscard]] float GetBreakFreeRisk();

    void Reset();
}
