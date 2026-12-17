#include "GrabStamina.h"
#include "GrabContext.h"

#include <CGeneral.h>
#include <CPlayerPed.h>
#include <CStats.h>
#include <CTimer.h>
#include <algorithm>

namespace {
    // Costs are shares of the whole stamina bar, so they feel the same whatever
    // the size of the player's energy pool
    constexpr float HOLD_DRAIN_PER_SECOND = 0.05f;
    constexpr float JAB_COST = 0.20f;

    // The victim can only break free below this share of the bar. The chance is
    // rolled at a fixed interval, so it does not depend on the frame rate.
    constexpr float RISK_START = 0.40f;
    constexpr float MAX_BREAK_FREE_CHANCE = 0.35f;  // per roll, just before the bar is empty
    constexpr uint32_t BREAK_FREE_ROLL_INTERVAL_MS = 500;

    constexpr float MIN_VICTIM_STRUGGLE = 0.4f;     // hold drain against a victim with almost no health
    constexpr float MAX_STAT_DISCOUNT = 0.35f;      // off all costs at the highest stamina stat
    constexpr float MAX_STAT_VALUE = 1000.0f;

    constexpr float MIN_ENERGY = -150.0f;           // CPlayerPed::HandleSprintEnergy (0x60A550)
    constexpr float TIME_STEPS_PER_SECOND = 50.0f;

    const CGrabContext* s_context = nullptr;        // only compared, never dereferenced
    float s_energy = 0.0f;
    float s_risk = 0.0f;
    uint32_t s_lastRollTime = 0;

    float GetEnergyRange() {
        return std::max(CStats::GetFatAndMuscleModifier(STAT_MOD_TIME_CAN_RUN) - MIN_ENERGY, 1.0f);
    }

    float GetCostScale() {
        const float stat = std::clamp(CStats::GetStatValue(STAT_STAMINA) / MAX_STAT_VALUE, 0.0f, 1.0f);
        return 1.0f - MAX_STAT_DISCOUNT * stat;
    }

    // A hurt victim puts up less of a fight
    float GetVictimStruggle(const CPed* victim) {
        if (!victim || victim->m_fMaxHealth <= 0.0f) {
            return 1.0f;
        }

        const float health = std::clamp(victim->m_fHealth / victim->m_fMaxHealth, 0.0f, 1.0f);
        return MIN_VICTIM_STRUGGLE + (1.0f - MIN_VICTIM_STRUGGLE) * health;
    }

    bool IsHolding(const CGrabContext& context) {
        const auto phase = context.GetPhase();
        return phase == CGrabContext::eGrabPhase::HOLDING || phase == CGrabContext::eGrabPhase::ACTION;
    }

    bool ShouldVictimBreakFree() {
        if (s_energy <= MIN_ENERGY) {
            return true;
        }

        const uint32_t now = CTimer::m_snTimeInMilliseconds;
        if (now - s_lastRollTime < BREAK_FREE_ROLL_INTERVAL_MS) {
            return false;
        }

        s_lastRollTime = now;
        return CGeneral::GetRandomNumberInRange(0.0f, 1.0f) < s_risk * s_risk * MAX_BREAK_FREE_CHANCE;
    }
}

namespace GrabStamina {

bool CanStartGrab(CPlayerPed* player)
{
    // Same threshold as starting a sprint (CPlayerPed::ControlButtonSprint, 0x60A610)
    return player && player->m_pPlayerData && player->m_pPlayerData->m_fTimeCanRun > 0.0f;
}

void Update(CPlayerPed* player, CGrabContext* context)
{
    if (!player || !player->m_pPlayerData || !context || context->HasEnded()) {
        Reset();
        return;
    }

    float& energy = player->m_pPlayerData->m_fTimeCanRun;
    if (context != s_context) {
        s_context = context;
        s_energy = energy;
        s_lastRollTime = CTimer::m_snTimeInMilliseconds;
    }

    const float range = GetEnergyRange();
    if (context->IsEscapeInProgress()) {
        // Losing the hold leaves the player exhausted
        s_energy = MIN_ENERGY;
    } else if (IsHolding(*context)) {
        const float seconds = CTimer::ms_fTimeStep / TIME_STEPS_PER_SECOND;
        s_energy -= HOLD_DRAIN_PER_SECOND * GetVictimStruggle(context->GetVictim()) * GetCostScale() * range * seconds;
    }
    s_energy = std::max(s_energy, MIN_ENERGY);

    // Writing our own value every frame also cancels the refill the game gives
    // a player who stands still.
    energy = s_energy;

    const float bar = (s_energy - MIN_ENERGY) / range;
    s_risk = std::clamp((RISK_START - bar) / RISK_START, 0.0f, 1.0f);

    if (IsHolding(*context) && !context->IsEscapePendingOrInProgress() && ShouldVictimBreakFree()) {
        context->RequestEscapeOnHold();
    }
}

bool OnJabHit(CGrabContext& context)
{
    if (&context != s_context || context.HasEnded()) {
        return false;
    }

    s_energy = std::max(s_energy - JAB_COST * GetCostScale() * GetEnergyRange(), MIN_ENERGY);
    if (s_energy > MIN_ENERGY) {
        return false;
    }

    context.RequestEscapeOnHold();
    return true;
}

float GetBreakFreeRisk()
{
    return s_risk;
}

void Reset()
{
    s_context = nullptr;
    s_risk = 0.0f;
}

}
