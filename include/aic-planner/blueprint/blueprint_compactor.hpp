#pragma once

#include "aic-planner/blueprint/blueprint_layout.hpp"
#include "aic-planner/production/production_network.hpp"
#include <chrono>

namespace aic
{
struct PlannerProfile;

void compact_routed_blueprint(BlueprintLayout &layout, const std::vector<StreamLink> &streams,
                              std::vector<std::pair<int, int>> reserved_approaches,
                              std::chrono::steady_clock::time_point repair_deadline,
                              PlannerProfile *profile = nullptr);
} // namespace aic
