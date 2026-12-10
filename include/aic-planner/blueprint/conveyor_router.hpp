#pragma once
#include "aic-planner/blueprint/blueprint_layout.hpp"
#include "aic-planner/blueprint/blueprint_options.hpp"
#include "aic-planner/production/production_network.hpp"
#include <chrono>

namespace aic
{
struct RoutingResult
{
    bool feasible = false;
    std::vector<int> conflicted_stream_indices;
    std::vector<std::vector<int>> conflict_groups;
};
struct RoutingOptions
{
    RoutingAlgorithm algorithm = RoutingAlgorithm::Pathfinder;
    PlannerProfile *profile = nullptr;
};
bool allows_adjacent_pipe_connection(MaterialPhase phase, const std::string &source_type,
                                     const std::string &destination_type);

// Routes a placed blueprint; returns conflicts for the placement model's retry cuts.
RoutingResult route_conveyors(
    BlueprintLayout &layout, std::vector<StreamLink> &streams, int grid_width, int grid_height,
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
    bool allow_overpasses = true, bool allow_pipe_over_belt = false,
    const std::vector<int> &priority_streams = {}, RoutingOptions options = {});
} // namespace aic
