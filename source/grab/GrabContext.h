#pragma once

#include <plugin.h>
#include <CPed.h>
#include <CTimer.h>
#include "GrabAnimations.h"
#include "GrabHands.h"
#include <memory>
#include <atomic>
#include <cmath>

/**
 * Shared context for grab system - enables safe cross-task communication
 * without dangling pointers. Both CTaskComplexGrab and CTaskComplexGrabbed
 * hold a shared_ptr to the same context.
 * 
 * This solves the dangling pointer problem: if either task is destroyed,
 * the other can detect this via IsValid() without accessing freed memory.
 */
class CGrabContext : public std::enable_shared_from_this<CGrabContext>
{
public:
    enum class eGrabPhase : uint8_t
    {
        REACHING,       // Grabber reaching for victim
        HOLDING,        // Stable hold state
        ACTION,         // Performing an action (jab, etc.)
        RELEASING,      // Releasing victim
        FINISHED        // Grab sequence complete
    };

    enum class eGrabAction : uint8_t
    {
        NONE,
        JAB,
        THROW,
        UPPERCUT,
        ESCAPE
    };

    enum class eGrabEndType : uint8_t
    {
        NONE,
        SOFT_RELEASE,
        HARD_ABORT
    };

    enum class eGrabEndReason : uint8_t
    {
        NONE,
        MANUAL_RELEASE,
        INVALID_CONTEXT,
        ATTACKER_ABORTED,
        VICTIM_ABORTED,
        GRABBER_DAMAGED,
        VICTIM_DIED,
        VICTIM_ESCAPED
    };

    // Task type IDs - must be unique
    static constexpr eTaskType TASK_COMPLEX_GRAB = static_cast<eTaskType>(9001);
    static constexpr eTaskType TASK_COMPLEX_GRABBED = static_cast<eTaskType>(9002);
    static constexpr eTaskType TASK_SIMPLE_GRAB_REACH = static_cast<eTaskType>(9003);
    static constexpr eTaskType TASK_SIMPLE_GRAB_HOLD = static_cast<eTaskType>(9004);
    static constexpr eTaskType TASK_SIMPLE_GRAB_ACTION = static_cast<eTaskType>(9005);
    static constexpr eTaskType TASK_SIMPLE_GRABBED_REACH = static_cast<eTaskType>(9006);
    static constexpr eTaskType TASK_SIMPLE_GRABBED_HELD = static_cast<eTaskType>(9007);
    static constexpr eTaskType TASK_SIMPLE_GRABBED_HIT = static_cast<eTaskType>(9008);
    static constexpr eTaskType TASK_SIMPLE_GRAB_ESCAPE = static_cast<eTaskType>(9009);
    static constexpr eTaskType TASK_SIMPLE_GRABBED_ESCAPE = static_cast<eTaskType>(9010);
    static constexpr uint8_t ESCAPE_JAB_THRESHOLD = 3;

private:
    CPed* m_pGrabber = nullptr;
    CPed* m_pVictim = nullptr;
    CEntity* m_pGrabberPreviousIgnoredCollision = nullptr;
    CEntity* m_pVictimPreviousIgnoredCollision = nullptr;
    
    eGrabPhase m_phase = eGrabPhase::REACHING;
    eGrabAction m_pendingAction = eGrabAction::NONE;
    eGrabAction m_currentAction = eGrabAction::NONE;
    eGrabEndType m_endType = eGrabEndType::NONE;
    eGrabEndReason m_endReason = eGrabEndReason::NONE;
    
    float m_fInitialDistance = 0.0f;
    float m_fAnimationSkip = 0.0f;
    float m_fGrabHeading = 0.0f;
    GrabHands::VictimShape m_victimShape;
    float m_fHoldDistance = 0.0f;
    
    uint32_t m_nStartTime = 0;
    uint32_t m_nReleaseTime = 0;
    uint32_t m_nTimeoutMs = 10000;  // 10 second timeout
    
    bool m_bGrabberActive = false;
    bool m_bVictimActive = false;
    bool m_bAborted = false;
    bool m_bGrabberReachComplete = false;
    bool m_bVictimReachComplete = false;
    bool m_bHitConnected = false;
    bool m_bGrabberActionComplete = false;
    bool m_bVictimActionComplete = false;
    bool m_bEscapePending = false;
    bool m_bEscapeRequestedOnHold = false;
    bool m_bEscapeStarted = false;
    bool m_bEscapeImpactTriggered = false;
    bool m_bIgnoredCollisionOverridden = false;
    bool m_bVictimCollisionRestorePending = false;
    bool m_bVictimWasCollidable = false;
    uint8_t m_nJabHitsThisGrab = 0;
    uint8_t m_nVictimCollisionDisableRefs = 0;

public:
    CGrabContext() : m_nStartTime(CTimer::m_snTimeInMilliseconds) {}
    
    ~CGrabContext() {
        ForceRestoreVictimCollisionDisable();
        RestoreIgnoredCollisionState();
        CleanUpPedReference(m_pGrabber);
        CleanUpPedReference(m_pVictim);
    }

    // Factory method
    static std::shared_ptr<CGrabContext> Create(CPed* grabber, CPed* victim, float distance) {
        auto ctx = std::make_shared<CGrabContext>();
        ctx->Initialize(grabber, victim, distance);
        return ctx;
    }

    void Initialize(CPed* grabber, CPed* victim, float distance) {
        m_pGrabber = grabber;
        m_pVictim = victim;
        m_fInitialDistance = distance;
        m_fAnimationSkip = CalculateAnimSkip(distance);
        m_victimShape = GrabHands::MeasureVictim(victim);
        m_fHoldDistance = GrabHands::GetHoldDistance(m_victimShape);
        
        if (grabber && victim) {
            const CVector toVictim = victim->GetPosition() - grabber->GetPosition();
            m_fGrabHeading = distance > 0.01f
                ? std::atan2(-toVictim.x, toVictim.y)
                : grabber->m_fHeadingCurrent;
        }

        if (grabber) {
            grabber->RegisterReference(reinterpret_cast<CEntity**>(&m_pGrabber));
        }
        if (victim) {
            victim->RegisterReference(reinterpret_cast<CEntity**>(&m_pVictim));
        }
        
        m_pGrabberPreviousIgnoredCollision = grabber ? grabber->m_pEntityIgnoredCollision : nullptr;
        RegisterEntityReference(m_pGrabberPreviousIgnoredCollision);

        m_pVictimPreviousIgnoredCollision = victim ? victim->m_pEntityIgnoredCollision : nullptr;
        RegisterEntityReference(m_pVictimPreviousIgnoredCollision);

        // Set up collision ignore
        if (grabber && victim) {
            grabber->m_pEntityIgnoredCollision = victim;
            victim->m_pEntityIgnoredCollision = grabber;
            m_bIgnoredCollisionOverridden = true;
        }
    }

    // Check if the referenced peds can still participate in a grab.
    // This is intentionally separate from IsValid(): partner task startup
    // needs to validate entity state before both task-active flags are set.
    [[nodiscard]] bool ArePedsValid() const {
        if (m_bAborted) return false;
        if (!m_pGrabber || m_pGrabber->m_fHealth <= 0.0f) return false;
        if (!m_pVictim || m_pVictim->m_fHealth <= 0.0f) return false;
        if (m_pVictim->m_pVehicle) return false;  // Victim entered vehicle
        return true;
    }

    // Check if context is still valid for paired task operation.
    [[nodiscard]] bool IsValid() const {
        return ArePedsValid() && m_bGrabberActive && m_bVictimActive;
    }

    [[nodiscard]] bool IsTimedOut() const {
        return (CTimer::m_snTimeInMilliseconds - m_nStartTime) > m_nTimeoutMs;
    }

    // Phase management
    [[nodiscard]] eGrabPhase GetPhase() const { return m_phase; }
    
    void SetPhase(eGrabPhase phase) { 
        m_phase = phase; 
    }

    void TransitionToHolding() {
        if (!HasEnded() && m_bGrabberReachComplete && m_bVictimReachComplete) {
            m_phase = eGrabPhase::HOLDING;
        }
    }

    // Hit signal - grabber signals when the punch connects, victim consumes it
    void SignalHitConnected() { m_bHitConnected = true; }
    bool ConsumeHitConnected() {
        if (m_bHitConnected) {
            m_bHitConnected = false;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool RecordJabHitAndCheckEscape() {
        if (HasEnded() || m_currentAction != eGrabAction::JAB) {
            return false;
        }

        if (m_nJabHitsThisGrab < 0xFF) {
            ++m_nJabHitsThisGrab;
        }

        if (m_nJabHitsThisGrab >= ESCAPE_JAB_THRESHOLD && ArePedsValid()) {
            m_bEscapePending = true;
            return true;
        }

        return false;
    }

    // Action management
    void RequestAction(eGrabAction action) {
        if (!HasEnded() && m_phase == eGrabPhase::HOLDING) {
            m_pendingAction = action;
            m_phase = eGrabPhase::ACTION;
            m_bGrabberActionComplete = false;
            m_bVictimActionComplete = false;
            m_bHitConnected = false;
            if (action == eGrabAction::ESCAPE) {
                m_bEscapeStarted = true;
            }
        }
    }

    void RequestEscapeOnHold() {
        if (!HasEnded()) {
            m_bEscapeRequestedOnHold = true;
        }
    }

    [[nodiscard]] bool ShouldRequestEscape() const {
        return !HasEnded()
            && m_phase == eGrabPhase::HOLDING
            && m_currentAction == eGrabAction::NONE
            && m_pendingAction == eGrabAction::NONE
            && !m_bEscapeStarted
            && (m_bEscapePending || m_bEscapeRequestedOnHold);
    }

    bool TryRequestEscape() {
        if (!ShouldRequestEscape()) {
            return false;
        }

        m_bEscapePending = false;
        m_bEscapeRequestedOnHold = false;
        RequestAction(eGrabAction::ESCAPE);
        return true;
    }

    [[nodiscard]] eGrabAction ConsumePendingAction() {
        eGrabAction action = m_pendingAction;
        m_pendingAction = eGrabAction::NONE;
        m_currentAction = action;
        return action;
    }

    [[nodiscard]] eGrabAction GetCurrentAction() const { return m_currentAction; }
    [[nodiscard]] bool HasPendingAction() const { return m_pendingAction != eGrabAction::NONE; }
    [[nodiscard]] bool IsEscapeInProgress() const { return m_bEscapeStarted && !HasEnded(); }
    [[nodiscard]] bool IsEscapePendingOrInProgress() const {
        return !HasEnded()
            && (m_bEscapePending
                || m_bEscapeRequestedOnHold
                || m_bEscapeStarted
                || m_pendingAction == eGrabAction::ESCAPE
                || m_currentAction == eGrabAction::ESCAPE);
    }
    [[nodiscard]] bool HasEscapeImpactTriggered() const { return m_bEscapeImpactTriggered; }
    void OnEscapeImpact() { m_bEscapeImpactTriggered = true; }
    [[nodiscard]] bool IsGrabberActionComplete() const { return m_bGrabberActionComplete; }
    // Dual action-completion tracking.
    // Phase stays ACTION until BOTH sides finish their animation.
    // This prevents the grabber from starting a new jab while the
    // victim's hit-reaction is still playing.
    void OnGrabberActionComplete() {
        m_bGrabberActionComplete = true;
        TryCompleteAction();
    }

    void OnVictimActionComplete() {
        m_bVictimActionComplete = true;
        TryCompleteAction();
    }

    // Reach completion tracking
    void OnGrabberReachComplete() { 
        m_bGrabberReachComplete = true; 
        TransitionToHolding();
    }
    
    void OnVictimReachComplete() { 
        m_bVictimReachComplete = true; 
        TransitionToHolding();
    }

    [[nodiscard]] bool IsGrabberReachComplete() const { return m_bGrabberReachComplete; }
    [[nodiscard]] bool IsVictimReachComplete() const { return m_bVictimReachComplete; }

    // Task registration - for detecting if partner task died
    void SetGrabberActive(bool active) { m_bGrabberActive = active; }
    void SetVictimActive(bool active) { m_bVictimActive = active; }
    [[nodiscard]] bool IsGrabberActive() const { return m_bGrabberActive; }
    [[nodiscard]] bool IsVictimActive() const { return m_bVictimActive; }
    [[nodiscard]] eGrabEndType GetEndType() const { return m_endType; }
    [[nodiscard]] eGrabEndReason GetEndReason() const { return m_endReason; }
    [[nodiscard]] bool HasEnded() const { return m_endType != eGrabEndType::NONE; }
    [[nodiscard]] bool IsSoftRelease() const { return m_endType == eGrabEndType::SOFT_RELEASE; }
    [[nodiscard]] bool IsHardAbort() const { return m_endType == eGrabEndType::HARD_ABORT; }

    [[nodiscard]] bool ShouldTriggerFallbackReaction() const {
        switch (m_endReason) {
        case eGrabEndReason::ATTACKER_ABORTED:
        case eGrabEndReason::VICTIM_ABORTED:
        case eGrabEndReason::GRABBER_DAMAGED:
        case eGrabEndReason::INVALID_CONTEXT:
            return true;
        default:
            return false;
        }
    }

    void AcquireVictimCollisionDisable() {
        if (!m_pVictim) {
            return;
        }

        if (m_nVictimCollisionDisableRefs == 0) {
            m_bVictimCollisionRestorePending = true;
            m_bVictimWasCollidable = m_pVictim->bCollidable;
            if (m_bVictimWasCollidable) {
                m_pVictim->bCollidable = false;
            }
        }

        ++m_nVictimCollisionDisableRefs;
    }

    void ReleaseVictimCollisionDisable() {
        if (m_nVictimCollisionDisableRefs == 0) {
            return;
        }

        if (--m_nVictimCollisionDisableRefs == 0) {
            RestoreVictimCollisionDisableState();
        }
    }

    void ForceRestoreVictimCollisionDisable() {
        m_nVictimCollisionDisableRefs = 0;
        RestoreVictimCollisionDisableState();
    }

    // Abort handling
    void Abort(eGrabEndReason reason = eGrabEndReason::ATTACKER_ABORTED) {
        if (HasEnded()) {
            return;
        }

        m_bAborted = true; 
        m_endType = eGrabEndType::HARD_ABORT;
        m_endReason = reason;
        m_phase = eGrabPhase::FINISHED;
    }
    [[nodiscard]] bool IsAborted() const { return m_bAborted; }

    // After a manual release the victim stays put until the push reaches them
    [[nodiscard]] bool IsWaitingForPush() const {
        return m_endReason == eGrabEndReason::MANUAL_RELEASE
            && ArePedsValid()
            && CTimer::m_snTimeInMilliseconds - m_nReleaseTime < GrabAnimations::RELEASE_PUSH_DELAY_MS;
    }

    // The peds overlap while they hold each other. If they could collide right after the
    // push, the game would separate them in a single frame.
    [[nodiscard]] bool IsPushSeparatingPeds() const {
        return m_endReason == eGrabEndReason::MANUAL_RELEASE
            && ArePedsValid()
            && CTimer::m_snTimeInMilliseconds - m_nReleaseTime < PUSH_SEPARATION_TIMEOUT_MS
            && (m_pVictim->GetPosition() - m_pGrabber->GetPosition()).Magnitude2D() < PED_COLLISION_DISTANCE;
    }

    // Release handling
    void Release(eGrabEndReason reason = eGrabEndReason::MANUAL_RELEASE) {
        if (HasEnded()) {
            return;
        }

        m_endType = eGrabEndType::SOFT_RELEASE;
        m_endReason = reason;
        m_nReleaseTime = CTimer::m_snTimeInMilliseconds;
        m_phase = eGrabPhase::RELEASING;
    }

    // Getters
    [[nodiscard]] CPed* GetGrabber() const { return m_pGrabber; }
    [[nodiscard]] CPed* GetVictim() const { return m_pVictim; }
    [[nodiscard]] float GetInitialDistance() const { return m_fInitialDistance; }
    [[nodiscard]] float GetAnimationSkip() const { return m_fAnimationSkip; }
    // Heading from grabber to victim when the grab started. The grabber turns to it
    // during the reach, and the victim is placed along it.
    [[nodiscard]] float GetGrabHeading() const { return m_fGrabHeading; }
    [[nodiscard]] const GrabHands::VictimShape& GetVictimShape() const { return m_victimShape; }
    // Distance between the peds while held, depends on the victim's build
    [[nodiscard]] float GetHoldDistance() const { return m_fHoldDistance; }

private:
    static void RegisterEntityReference(CEntity*& entity) {
        if (entity) {
            entity->RegisterReference(&entity);
        }
    }

    static void CleanUpEntityReference(CEntity*& entity) {
        if (entity) {
            entity->CleanUpOldReference(&entity);
            entity = nullptr;
        }
    }

    static void CleanUpPedReference(CPed*& ped) {
        if (ped) {
            ped->CleanUpOldReference(reinterpret_cast<CEntity**>(&ped));
            ped = nullptr;
        }
    }

    void RestoreVictimCollisionDisableState() {
        if (!m_bVictimCollisionRestorePending) {
            return;
        }

        if (m_pVictim && m_bVictimWasCollidable) {
            m_pVictim->bCollidable = true;
        }

        m_bVictimCollisionRestorePending = false;
        m_bVictimWasCollidable = false;
    }

    void RestoreIgnoredCollisionState() {
        if (m_bIgnoredCollisionOverridden) {
            if (m_pGrabber && m_pGrabber->m_pEntityIgnoredCollision == m_pVictim) {
                m_pGrabber->m_pEntityIgnoredCollision = m_pGrabberPreviousIgnoredCollision;
            }

            if (m_pVictim && m_pVictim->m_pEntityIgnoredCollision == m_pGrabber) {
                m_pVictim->m_pEntityIgnoredCollision = m_pVictimPreviousIgnoredCollision;
            }
        }

        CleanUpEntityReference(m_pGrabberPreviousIgnoredCollision);
        CleanUpEntityReference(m_pVictimPreviousIgnoredCollision);
        m_bIgnoredCollisionOverridden = false;
    }

    void TryCompleteAction() {
        if (m_bGrabberActionComplete && m_bVictimActionComplete) {
            m_currentAction = eGrabAction::NONE;
            if (!HasEnded() && m_phase == eGrabPhase::ACTION) {
                m_phase = eGrabPhase::HOLDING;
            }
        }
    }

    static constexpr float PED_COLLISION_DISTANCE = 0.8f;
    static constexpr uint32_t PUSH_SEPARATION_TIMEOUT_MS = 600;    // shorter than the grab cooldown
    static constexpr float GRAB_RANGE = 1.5f;
    static constexpr float REACH_END_PROGRESS = 0.6f;

    [[nodiscard]] static float CalculateAnimSkip(float distance) {
        float clampedDist = std::clamp(distance, 0.0f, GRAB_RANGE);
        float distanceRatio = clampedDist / GRAB_RANGE;
        float skipRatio = 1.0f - distanceRatio;
        return skipRatio * REACH_END_PROGRESS;
    }
};

using GrabContextPtr = std::shared_ptr<CGrabContext>;
