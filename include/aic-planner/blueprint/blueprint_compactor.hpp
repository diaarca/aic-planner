#pragma once

#include "aic-planner/blueprint/conveyor_router.hpp"

namespace aic
{
struct PlannerProfile;

void compact_routed_blueprint(BlueprintLayout &layout, const std::vector<StreamLink> &streams,
                              std::vector<std::pair<int, int>> reserved_approaches,
                              std::chrono::steady_clock::time_point repair_deadline,
                              PlannerProfile *profile = nullptr, RoutingOptions routing = {});
} // namespace aic
