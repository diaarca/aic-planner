#pragma once

#include <optional>
#include <utility>

namespace aic
{
struct Area;
struct PlannerProfile;

enum class BlueprintAlgorithm
{
    CpSatGrouped,
    CpSat,
    RowExpansion,
    Greedy
};

enum class CompactionAlgorithm
{
    LineDeletion,
    DestroyRepair,
    ConstraintGraph,
    None
};

enum class RoutingAlgorithm
{
    Pathfinder,
    Hybrid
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
    bool depot_components = false;
    const Area *local_area = nullptr;
    bool show_recipe_graph = false;
    bool show_production_network = false;
    PlannerProfile *profile = nullptr;
    CompactionAlgorithm compaction = CompactionAlgorithm::LineDeletion;
    RoutingAlgorithm routing = RoutingAlgorithm::Pathfinder;
};
} // namespace aic
