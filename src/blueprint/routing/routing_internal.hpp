#pragma once

#include <chrono>
#include <optional>
#include <utility>
#include <vector>

namespace aic::routing
{
using Cell = std::pair<int, int>;
using Clock = std::chrono::steady_clock;

std::vector<int> overloaded_cut(int width, int height, const std::vector<char> &open,
                                const std::vector<std::pair<Cell, Cell>> &endpoints);
std::vector<std::vector<Cell>> ground_patterns(Cell source, Cell target);
std::optional<std::vector<int>>
select_joint_paths(const std::vector<std::vector<int>> &costs,
                   const std::vector<std::pair<int, int>> &conflicts, Clock::time_point deadline);
} // namespace aic::routing
