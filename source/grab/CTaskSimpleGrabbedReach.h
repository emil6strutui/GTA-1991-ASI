#pragma once
#include <plugin.h>
#include <CTaskSimpleCustomBase.h>
#include <CPed.h>
#include <CAnimBlendAssociation.h>
#include "GrabContext.h"

class CTaskSimpleGrabbedReach : public CTaskSimpleCustomBase
{
public:
    static constexpr eTaskType Type = CGrabContext::TASK_SIMPLE_GRABBED_REACH;

private:
    GrabContextPtr m_pContext;
    CAnimBlendAssociation* m_pAnim = nullptr;
    bool m_bAnimsReferenced = false;
    bool m_bFinished = false;
    bool m_bAnimFinished = false;
    bool m_bStarted = false;
    bool m_bPullStarted = false;
    float m_fProgress = 0.0f;       // 0..1 through the reach animation, survives it being cut off
    float m_fPull = 0.0f;           // 0 = not pulled yet, 1 = at the hold distance
    float m_fPullOrigin = 0.0f;
    float m_fStartHeading = 0.0f;
    bool m_bCollisionDisabled = false;

public:
    explicit CTaskSimpleGrabbedReach(GrabContextPtr context);
    CTaskSimpleGrabbedReach(const CTaskSimpleGrabbedReach& other);
    ~CTaskSimpleGrabbedReach() override;

    // CTask virtuals
    eTaskType GetId() override { return Type; }
    CTask* Clone() override { return reinterpret_cast<CTask*>(new CTaskSimpleGrabbedReach(*this)); }
    bool MakeAbortable(CPed* ped, eAbortPriority priority, CEvent* event) override;

    // CTaskSimple virtuals
    bool ProcessPed(CPed* ped) override;
    bool SetPedPosition(CPed* ped) override;

    bool IsFinished() const { return m_bFinished; }

private:
    [[nodiscard]] bool StartAnimation(CPed* ped);
    void Cleanup();
    void UpdatePull();
    void PositionVictim(CPed* ped) const;
    [[nodiscard]] float GetApproach() const;
    void FaceGrabber(CPed* ped) const;
    void OnReachFinished();
    static void AnimFinishedCB(CAnimBlendAssociation* anim, void* data);
};
