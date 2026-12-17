#pragma once

#include <plugin.h>
#include <CVector.h>

class CPed;
class CGrabContext;

/**
 * Puts hands where they belong while two peds are in a grab: the grabber's on the
 * victim's chest and their fist on the victim's face, the victim's on the grabber's
 * wrists. The contact tables in GrabHands.cpp say when, for every grab animation.
 *
 * The animations were made for one body size. The victim is measured from the mesh
 * that is loaded when the grab starts, so any ped model works, including special
 * models that reuse a model id.
 */
namespace GrabHands
{
    enum eHand { HAND_RIGHT, HAND_LEFT, NUM_HANDS };

    struct VictimShape
    {
        CVector chest[NUM_HANDS];   // grip points in spine1 bone space, by grabber's hand
        CVector face;               // where a punch lands, in head bone space
        float chestDepth = 0.0f;    // from the spine bone to the chest surface
        bool valid = false;         // false: not a usable ped rig, play the plain animations
    };

    [[nodiscard]] VictimShape MeasureVictim(CPed* victim);

    // Distance between the peds that puts this chest where the animations hold the hands.
    [[nodiscard]] float GetHoldDistance(const VictimShape& shape);

    // Call every frame after the world was processed and before peds are rendered.
    // context is null when the grabber isn't grabbing.
    void Update(CPed* grabber, const CGrabContext* context);
    void Reset();
}
