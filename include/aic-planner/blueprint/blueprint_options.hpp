#pragma once

#include <optional>
#include <utility>

namespace aic
{
enum class BlueprintAlgorithm
{
    CpSatGrouped,
    CpSat,
    RowExpansion
};

struct BlueprintOptions
{
    double placement_seconds = 2.0;
    int max_attempts = 50;
    bool automatic_recipes = false;
    double compact_seconds = 0.0;
    bool allow_overpasses = true;
    std::optional<std::pair<int, int>> blueprint_size = std::nullopt;
    BlueprintAlgorithm algorithm = BlueprintAlgorithm::CpSatGrouped;
    bool depot_plants = false;
};
} // namespace aic
