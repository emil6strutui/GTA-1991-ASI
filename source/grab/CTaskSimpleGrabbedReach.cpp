#include "CTaskSimpleGrabbedReach.h"
#include "GrabAnimations.h"

#include <plugin.h>
#include <CAnimBlendNode.h>
#include <CAnimManager.h>
#include <numbers>
#include <cmath>
#include <algorithm>

namespace {
    // The grabber's hands arrive this far through the animation, then the pull starts
    constexpr float CONTACT_PROGRESS = 0.39f;
    constexpr float MIN_APPROACH_PROGRESS = 0.1f;
    // How far beyond the hold distance the grabber can reach at that moment
    constexpr float PULL_LENGTH = 0.46f;
}

CTaskSimpleGrabbedReach::CTaskSimpleGrabbedReach(GrabContextPtr context)
    : m_pContext(std::move(context))
{
    if (m_pContext) {
        m_pContext->AcquireVictimCollisionDisable();
        m_bCollisionDisabled = true;
        m_fProgress = m_pContext->GetAnimationSkip();
    }
}

CTaskSimpleGrabbedReach::CTaskSimpleGrabbedReach(const CTaskSimpleGrabbedReach& other)
    : m_pContext(nullptr)
    , m_bFinished(true)
    , m_bAnimFinished(true)
{
}

CTaskSimpleGrabbedReach::~CTaskSimpleGrabbedReach()
{
    Cleanup();
}

bool CTaskSimpleGrabbedReach::MakeAbortable(CPed* ped, eAbortPriority priority, CEvent* event)
{
    const auto phase = m_pContext ? m_pContext->GetPhase() : CGrabContext::eGrabPhase::FINISHED;

    // During reach, only immediate/outside aborts are rejected. Release/finish
    // still needs to restore collision and blend a base anim before deletion.
    if (priority != ABORT_PRIORITY_IMMEDIATE
        && !m_bFinished
        && phase != CGrabContext::eGrabPhase::RELEASING
        && phase != CGrabContext::eGrabPhase::FINISHED) {
        return false;
    }

    GrabAnimations::AbortAnimation(ped, m_pAnim, priority);
    if (m_bCollisionDisabled && m_pContext) {
        m_pContext->ReleaseVictimCollisionDisable();
        m_bCollisionDisabled = false;
    }
    GrabAnimations::UnloadAnimations(m_bAnimsReferenced);
    m_bFinished = true;
    
    return true;
}

bool CTaskSimpleGrabbedReach::ProcessPed(CPed* ped)
{
    if (m_bFinished) {
        return true;
    }

    // Validate context
    if (!m_pContext || !m_pContext->IsValid()) {
        Cleanup();
        m_bFinished = true;
        return true;
    }

    // Check for timeout
    if (m_pContext->IsTimedOut()) {
        Cleanup();
        m_pContext->Abort();
        m_bFinished = true;
        return true;
    }

    if (m_pContext->GetPhase() != CGrabContext::eGrabPhase::REACHING) {
        m_bFinished = true;
        return true;
    }

    // Hold the last frame until the grabber has finished reaching too. The held
    // task would place us at the final distance straight away.
    if (m_bAnimFinished) {
        return false;
    }

    // Load animations if needed
    if (!m_bAnimsReferenced && !GrabAnimations::LoadAnimations(m_bAnimsReferenced)) {
        return false;
    }

    if (m_pAnim) {
        m_fProgress = m_pAnim->m_fCurrentTime / m_pAnim->m_pHierarchy->m_fTotalTime;
        UpdatePull();
    } else if (!StartAnimation(ped)) {
        // No finish callback will come, so signal completion here or the
        // reach phase never ends.
        OnReachFinished();
    }
    return false;
}

bool CTaskSimpleGrabbedReach::SetPedPosition(CPed* ped)
{
    if (!ped || !m_pContext) {
        return false;
    }

    // Always control position during reach phase
    PositionVictim(ped);
    return true;
}

bool CTaskSimpleGrabbedReach::StartAnimation(CPed* ped)
{
    if (!ped || !ped->m_pRwClump) {
        return false;
    }

    CAnimBlendHierarchy* hier = GrabAnimations::GetAnimation(GrabAnimations::ANIM_GRABBED);
    if (!hier) {
        return false;
    }

    // Later this frame CPed::SetMoveAnim starts a full body animation for any new
    // move state, which would fade ours out and cut the reach short. Settle the
    // state like CTaskSimpleStandStill does, and take over the heading now: otherwise
    // CPed::CalculateNewVelocity sees a ped that has to turn and sets a turn state.
    if (!m_bStarted) {
        m_bStarted = true;
        m_fStartHeading = ped->m_fHeadingCurrent;
    }
    ped->SetMoveState(PEDMOVE_STILL);
    ped->m_nSwimmingMoveState = PEDMOVE_STILL; // really the last state SetMoveAnim handled
    FaceGrabber(ped);

    GrabAnimations::FadeOutPartialAnimations(ped, GrabAnimations::START_BLEND_DELTA);
    m_pAnim = CAnimManager::BlendAnimation(
        ped->m_pRwClump, 
        hier, 
        ANIMATION_FREEZE_TRANSLATION,
        GrabAnimations::START_BLEND_DELTA
    );

    if (m_pAnim) {
        m_pAnim->ReferenceAnimBlock();
        
        // Skip forward based on grabber distance, or resume where we were cut off
        m_pAnim->SetCurrentTime(m_fProgress * hier->m_fTotalTime);
        
        m_pAnim->SetDeleteCallback(GrabAnimations::DefaultAnimCB, nullptr);
        m_pAnim->SetFinishCallback(AnimFinishedCB, this);
        return true;
    }

    return false;
}

void CTaskSimpleGrabbedReach::Cleanup()
{
    if (m_bCollisionDisabled && m_pContext) {
        m_pContext->ReleaseVictimCollisionDisable();
        m_bCollisionDisabled = false;
    }

    GrabAnimations::CleanupAnimation(m_pAnim);
    GrabAnimations::UnloadAnimations(m_bAnimsReferenced);
}

// The animation's root motion is the pull it was made with. We freeze it and move
// the victim ourselves, so that the pull can end at the right distance for any ped.
void CTaskSimpleGrabbedReach::UpdatePull()
{
    CAnimBlendHierarchy* hier = m_pAnim->m_pHierarchy;
    CAnimBlendNode* root = m_pAnim->GetNode(0);

    // The game returns these scaled by the blend amount, which cancels out below
    CVector current(0.0f, 0.0f, 0.0f);
    CVector end(0.0f, 0.0f, 0.0f);
    if (root && root->field_10 && m_pAnim->m_fBlendAmount > 0.0f) {
        CAnimManager::UncompressAnimation(hier);
        if (hier->field_B) { // stays compressed
            root->GetCurrentTranslationCompressed(current, 1.0f);
            root->GetEndTranslationCompressed(end, 1.0f);
        } else {
            root->GetCurrentTranslation(current, 1.0f);
            root->GetEndTranslation(end, 1.0f);
        }
    } else {
        return; // not blended in yet, keep the last value
    }

    const float position = end.y > 0.01f ? current.y / end.y : m_fProgress;
    if (!m_bPullStarted) {
        m_bPullStarted = true;
        m_fPullOrigin = std::min(position, 0.9f);
    }
    m_fPull = (position - m_fPullOrigin) / (1.0f - m_fPullOrigin);
}

// 0 when the grab starts, 1 when the hands arrive
float CTaskSimpleGrabbedReach::GetApproach() const
{
    const float start = m_pContext->GetAnimationSkip();
    const float length = std::max(CONTACT_PROGRESS - start, MIN_APPROACH_PROGRESS);
    const float t = std::clamp((m_fProgress - start) / length, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

void CTaskSimpleGrabbedReach::PositionVictim(CPed* ped) const
{
    if (!ped || !m_pContext) {
        return;
    }

    CPed* grabber = m_pContext->GetGrabber();
    if (!grabber) {
        return;
    }

    // Start where the victim stands. If that is out of reach, close the gap while
    // the hands come out. From contact on, the animation's pull does the rest.
    const float startDistance = m_pContext->GetInitialDistance();
    const float holdDistance = m_pContext->GetHoldDistance();
    const float contactDistance = std::min(startDistance, holdDistance + PULL_LENGTH);
    const float offsetForward = holdDistance
        + (startDistance - contactDistance) * (1.0f - GetApproach())
        + (contactDistance - holdDistance) * (1.0f - m_fPull);

    CVector grabberPos = grabber->GetPosition();
    // Not the grabber's current heading: they are still turning towards the victim
    float heading = m_pContext->GetGrabHeading();
    
    float sinH = std::sin(heading);
    float cosH = std::cos(heading);
    
    CVector victimPos;
    victimPos.x = grabberPos.x + (-sinH * offsetForward);
    victimPos.y = grabberPos.y + (cosH * offsetForward);
    victimPos.z = grabberPos.z + GrabAnimations::OFFSET_Z;
    
    ped->SetPosn(victimPos);
    FaceGrabber(ped);
}

void CTaskSimpleGrabbedReach::FaceGrabber(CPed* ped) const
{
    // Turn to face the grabber by the time the hands arrive
    constexpr float pi = std::numbers::pi_v<float>;
    constexpr float twoPi = 2.0f * pi;
    
    const float facing = m_pContext->GetGrabHeading() + pi;
    const float turn = std::remainder(facing - m_fStartHeading, twoPi);
    float victimHeading = facing - turn * (1.0f - GetApproach());
    while (victimHeading > pi) victimHeading -= twoPi;
    while (victimHeading < -pi) victimHeading += twoPi;
    
    ped->m_fHeadingCurrent = victimHeading;
    ped->m_fHeadingGoal = victimHeading;
}

void CTaskSimpleGrabbedReach::OnReachFinished()
{
    m_fProgress = 1.0f;
    m_fPull = 1.0f;
    m_bAnimFinished = true;

    if (m_pContext) {
        m_pContext->OnVictimReachComplete();
    }
}

void CTaskSimpleGrabbedReach::AnimFinishedCB(CAnimBlendAssociation* anim, void* data)
{
    auto* task = static_cast<CTaskSimpleGrabbedReach*>(data);
    if (!task) {
        return;
    }

    task->m_pAnim = nullptr;

    // The game also calls this when another animation fades ours out early. That
    // is not the end of the reach: keep the progress and let ProcessPed resume.
    const float totalTime = anim->m_pHierarchy->m_fTotalTime;
    if (anim->m_fCurrentTime < totalTime) {
        task->m_fProgress = anim->m_fCurrentTime / totalTime;
        return;
    }

    task->OnReachFinished();
}
