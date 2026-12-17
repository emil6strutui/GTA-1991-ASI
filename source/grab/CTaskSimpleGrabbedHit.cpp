#include "CTaskSimpleGrabbedHit.h"
#include "CPostGrabReaction.h"
#include "GrabAnimations.h"

#include <plugin.h>
#include "GrabStamina.h"
#include <CAnimManager.h>
#include <CTaskSimpleFight.h>
#include <numbers>
#include <cmath>

static const char* GetGrabberAnimationName(CGrabContext::eGrabAction action) {
    switch (action) {
    case CGrabContext::eGrabAction::JAB:
        return GrabAnimations::ANIM_GRAB_JAB;
    case CGrabContext::eGrabAction::THROW:
        return GrabAnimations::ANIM_GRAB_THROW;
    case CGrabContext::eGrabAction::UPPERCUT:
        return GrabAnimations::ANIM_GRAB_UPPERCUT;
    default:
        return nullptr;
    }
}

// Damage of the first hit of the basic fist combo in melee.dat, scaled by the
// player's muscle stat and adrenaline like any other punch. CWeaponInfo can't be
// used here: weapon.dat has no damage value for melee weapons, so it is always 0.
static float GetJabDamage(CPed* attacker) {
    // CTaskSimpleFight::GetStrikeDamage only reads the combo and the move.
    alignas(CTaskSimpleFight) uint8_t fightBuffer[sizeof(CTaskSimpleFight)] = {};
    auto* fight = reinterpret_cast<CTaskSimpleFight*>(fightBuffer);
    fight->m_nComboSet = STYLE_STANDARD;
    fight->m_nCurrentMove = 0;

    return plugin::CallMethodAndReturn<float, 0x61C740, CTaskSimpleFight*, CPed*>(fight, attacker);
}

CTaskSimpleGrabbedHit::CTaskSimpleGrabbedHit(GrabContextPtr context, CGrabContext::eGrabAction hitType)
    : m_pContext(std::move(context))
    , m_hitType(hitType)
{
    if (m_pContext) {
        m_pContext->AcquireVictimCollisionDisable();
        m_bCollisionDisabled = true;
    }
}

CTaskSimpleGrabbedHit::CTaskSimpleGrabbedHit(const CTaskSimpleGrabbedHit& other)
    : m_pContext(nullptr)
    , m_hitType(other.m_hitType)
    , m_bAnimsReferenced(false)
    , m_bFinished(true)
    , m_bAnimFinished(true)
    , m_bStarted(false)
    , m_bCollisionDisabled(false)
{
}

CTaskSimpleGrabbedHit::~CTaskSimpleGrabbedHit()
{
    Cleanup();
}

bool CTaskSimpleGrabbedHit::MakeAbortable(CPed* ped, eAbortPriority priority, CEvent* event)
{
    const auto phase = m_pContext ? m_pContext->GetPhase() : CGrabContext::eGrabPhase::FINISHED;

    // Hit reactions reject outside interruption, but release/finish cleanup
    // must be allowed because the complex parent will delete this subtask.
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
    
    if (m_pContext) {
        m_pContext->OnVictimActionComplete();
    }
    
    return true;
}

bool CTaskSimpleGrabbedHit::ProcessPed(CPed* ped)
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

    if (m_pContext->GetPhase() != CGrabContext::eGrabPhase::ACTION) {
        m_bFinished = true;
        return true;
    }

    if (m_bAnimFinished) {
        m_bFinished = true;
        return true;
    }

    // Load animations if needed
    if (!m_bAnimsReferenced && !GrabAnimations::LoadAnimations(m_bAnimsReferenced)) {
        return false;
    }

    // Start animation on first process
    if (!m_bStarted) {
        m_bStarted = true;
        if (!StartAnimation(ped)) {
            // No finish callback will come, so signal completion here or the
            // action phase never ends.
            m_bFinished = true;
            m_pContext->OnVictimActionComplete();
            return true;
        }
    }

    // Check if the grabber signalled that the hit connected
    CheckDamageTrigger(ped);
    if (m_bFinished) {
        return true;
    }

    if (m_bDamageApplied && m_pContext->IsGrabberActionComplete()) {
        FinishEarly();
        return true;
    }

    return false;
}

bool CTaskSimpleGrabbedHit::SetPedPosition(CPed* ped)
{
    if (!ped || !m_pContext) {
        return false;
    }

    // Always control position during hit
    PositionVictim(ped);
    return true;
}

bool CTaskSimpleGrabbedHit::StartAnimation(CPed* ped)
{
    if (!ped || !ped->m_pRwClump) {
        return false;
    }

    const char* animName = GetAnimationName();
    if (!animName) {
        return false;
    }

    CAnimBlendHierarchy* hier = GrabAnimations::GetAnimation(animName);
    if (!hier) {
        return false;
    }

    m_pAnim = CAnimManager::BlendAnimation(
        ped->m_pRwClump, 
        hier, 
        ANIMATION_PARTIAL | ANIMATION_FREEZE_LAST_FRAME | ANIMATION_FREEZE_TRANSLATION,
        4.0f
    );

    if (m_pAnim) {
        m_pAnim->ReferenceAnimBlock();
        m_pAnim->m_fSpeed = GrabAnimations::GetSynchronizedSpeed(animName, GetGrabberAnimationName(m_hitType));

        if (const auto grabberAnim = GrabAnimations::FindAssociation(m_pContext ? m_pContext->GetGrabber() : nullptr, GetGrabberAnimationName(m_hitType))) {
            m_pAnim->SyncAnimation(grabberAnim);
        }

        m_pAnim->SetFinishCallback(AnimFinishedCB, this);
        return true;
    }

    return false;
}

void CTaskSimpleGrabbedHit::CheckDamageTrigger(CPed* ped)
{
    if (m_bDamageApplied || !m_pContext || !ped) {
        return;
    }

    // Poll the context for the hit signal from the grabber's action task
    if (!m_pContext->ConsumeHitConnected()) {
        return;
    }

    m_bDamageApplied = true;

    CPed* grabber = m_pContext->GetGrabber();
    if (!grabber) {
        return;
    }

    CPostGrabReaction::ApplyDamageWithoutReaction(
        ped,
        grabber,
        GetJabDamage(grabber),
        CPostGrabReaction::kPedPieceMidsection,
        true
    );

    // End the grab now so the queued death event is not refused next frame.
    if (ped->m_fHealth <= 0.0f) {
        m_pContext->Abort(CGrabContext::eGrabEndReason::VICTIM_DIED);
        FinishEarly();
        return;
    }

    if (GrabStamina::OnJabHit(*m_pContext)) {
        FinishEarly();
    }
}

void CTaskSimpleGrabbedHit::FinishEarly()
{
    if (m_bFinished) {
        return;
    }

    GrabAnimations::BlendOutAnimation(m_pAnim, -8.0f);
    GrabAnimations::UnloadAnimations(m_bAnimsReferenced);

    if (m_bCollisionDisabled && m_pContext) {
        m_pContext->ReleaseVictimCollisionDisable();
        m_bCollisionDisabled = false;
    }

    m_bAnimFinished = true;
    m_bFinished = true;

    if (m_pContext) {
        m_pContext->OnVictimActionComplete();
    }
}

void CTaskSimpleGrabbedHit::Cleanup()
{
    if (m_bCollisionDisabled && m_pContext) {
        m_pContext->ReleaseVictimCollisionDisable();
        m_bCollisionDisabled = false;
    }

    GrabAnimations::CleanupAnimation(m_pAnim);
    GrabAnimations::UnloadAnimations(m_bAnimsReferenced);
}

void CTaskSimpleGrabbedHit::PositionVictim(CPed* ped) const
{
    if (!ped || !m_pContext) {
        return;
    }

    CPed* grabber = m_pContext->GetGrabber();
    if (!grabber) {
        return;
    }

    CVector grabberPos = grabber->GetPosition();
    float heading = grabber->m_fHeadingCurrent;
    
    float sinH = std::sin(heading);
    float cosH = std::cos(heading);
    
    CVector victimPos;
    victimPos.x = grabberPos.x + (-sinH * m_pContext->GetHoldDistance());
    victimPos.y = grabberPos.y + (cosH * m_pContext->GetHoldDistance());
    victimPos.z = grabberPos.z + GrabAnimations::OFFSET_Z;
    
    ped->SetPosn(victimPos);
    
    // Face opposite direction
    constexpr float pi = std::numbers::pi_v<float>;
    constexpr float twoPi = 2.0f * pi;
    
    float victimHeading = heading + pi;
    while (victimHeading > pi) victimHeading -= twoPi;
    while (victimHeading < -pi) victimHeading += twoPi;
    
    ped->m_fHeadingCurrent = victimHeading;
    ped->m_fHeadingGoal = victimHeading;
}

const char* CTaskSimpleGrabbedHit::GetAnimationName() const
{
    switch (m_hitType) {
    case CGrabContext::eGrabAction::JAB:
        return GrabAnimations::ANIM_GRABBED_JAB;
    case CGrabContext::eGrabAction::THROW:
        return GrabAnimations::ANIM_GRABBED_THROW;
    case CGrabContext::eGrabAction::UPPERCUT:
        return GrabAnimations::ANIM_GRABBED_UPPERCUT;
    default:
        return nullptr;
    }
}

void CTaskSimpleGrabbedHit::AnimFinishedCB(CAnimBlendAssociation*, void* data)
{
    auto* task = static_cast<CTaskSimpleGrabbedHit*>(data);
    if (!task) {
        return;
    }

    task->m_pAnim = nullptr;
    task->m_bAnimFinished = true;

    // Signal victim side completion to context
    if (task->m_pContext) {
        task->m_pContext->OnVictimActionComplete();
    }
}
