#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>

namespace aic
{
enum class ProfileStage
{
    Dataset,
    RecipeGraph,
    ProductionNetwork,
    Blueprint,
    BlueprintPlacementModel,
    BlueprintPlacementRowExpansion,
    BlueprintPlacementGreedy,
    BlueprintPlacementCpSat,
    BlueprintPlacementCpSatGrouped,
    BlueprintPlacementCpSatCompactProbe,
    BlueprintRouting,
    BlueprintPowerCoverage,
    BlueprintCompaction,
    BlueprintCompactionDestroyRepair,
    BlueprintCompactionConstraintGraph,
    BlueprintCompactionRouting,
    BlueprintCompactionDestroyRepairRouting,
    BlueprintCompactionConstraintGraphRouting,
    BlueprintLayout,
    BlueprintCache,
    Regional,
    Count
};

struct PlannerProfile
{
    using Clock = std::chrono::steady_clock;
    std::array<std::optional<Clock::duration>, static_cast<std::size_t>(ProfileStage::Count)>
        times{};
    Clock::time_point started = Clock::now();
    std::size_t hybrid_calls = 0, cut_rejections = 0, pattern_routes = 0;
    std::size_t joint_repairs = 0, joint_successes = 0;

    std::optional<Clock::duration> &operator[](ProfileStage stage)
    {
        return times[static_cast<std::size_t>(stage)];
    }

    const std::optional<Clock::duration> &operator[](ProfileStage stage) const
    {
        return times[static_cast<std::size_t>(stage)];
    }
};

class StageTimer
{
  public:
    StageTimer(PlannerProfile *profile, ProfileStage stage)
    {
        if (profile)
        {
            elapsed_ = &(*profile)[stage];
            started_ = PlannerProfile::Clock::now();
        }
    }

    StageTimer(const StageTimer &) = delete;
    StageTimer &operator=(const StageTimer &) = delete;

    ~StageTimer()
    {
        stop();
    }

    void stop()
    {
        if (elapsed_)
        {
            *elapsed_ = elapsed_->value_or(PlannerProfile::Clock::duration::zero()) +
                        (PlannerProfile::Clock::now() - started_);
            elapsed_ = nullptr;
        }
    }

  private:
    std::optional<PlannerProfile::Clock::duration> *elapsed_ = nullptr;
    PlannerProfile::Clock::time_point started_{};
};

template <typename Work> auto measure_stage(PlannerProfile *profile, ProfileStage stage, Work work)
{
    const StageTimer timer(profile, stage);
    return work();
}
} // namespace aic
