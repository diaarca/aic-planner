#include "aic-planner/blueprint/blueprint_solver.hpp"
#include <algorithm>
#include <array>

namespace aic
{

void BlueprintSolver::compact_destroy_repair(const PlacementProblem &problem,
                                             const FactoryNetwork &network, RoutedPlacement &result,
                                             std::chrono::steady_clock::time_point deadline)
{
    search_greedy(problem, network, result, deadline, true);
}

BlueprintSolver::RepairNeighborhood
BlueprintSolver::destroy_neighborhood(const RoutedPlacement &placement, std::vector<int> movable,
                                      size_t facility_count, int iteration)
{
    if (movable.empty())
        return {};

    const auto &layout = placement.layout;
    const auto &streams = placement.streams;
    const auto is_movable = [&](int id)
    { return std::binary_search(movable.begin(), movable.end(), id); };
    if (iteration % 3 == 2)
    {
        const int side = (iteration / 3) % 4;
        const int depth = 1 + (iteration / 12) % 3;
        const auto edge = [side](const PlacedBlueprintEntity &body) {
            return std::array{body.x, -body.x - body.width, body.y, -body.y - body.height}[side];
        };
        int outer = edge(layout.entities.front());
        for (size_t id = 1; id < facility_count; ++id)
            outer = std::min(outer, edge(layout.entities[id]));
        std::vector<int> strip;
        for (size_t id = 0; id < facility_count; ++id)
            if (edge(layout.entities[id]) < outer + depth)
                strip.push_back(static_cast<int>(id));
        if (strip.size() <= 5 && std::all_of(strip.begin(), strip.end(), is_movable))
            return {std::move(strip), side, depth};
    }
    std::vector<size_t> by_length;
    if (iteration % 2 == 0)
    {
        for (size_t s = 0; s < streams.size(); ++s)
            if (is_movable(streams[s].src_entity) || is_movable(streams[s].dst_entity))
                by_length.push_back(s);
        std::stable_sort(
            by_length.begin(), by_length.end(),
            [&](size_t a, size_t b)
            { return layout.conveyor_paths[a].size() > layout.conveyor_paths[b].size(); });
    }

    int focus, partner = -1;
    if (!by_length.empty())
    {
        const auto &stream = streams[by_length[(iteration / 2) % by_length.size()]];
        focus = stream.src_entity;
        partner = stream.dst_entity;
        if (!is_movable(focus))
            std::swap(focus, partner);
    }
    else
    {
        const auto rank = [&](int id)
        {
            const auto &body = layout.entities[id];
            const std::array<int, 4> gaps{
                body.x,
                layout.bounding_width - body.x - body.width,
                body.y,
                layout.bounding_height - body.y - body.height,
            };
            const auto index =
                std::lower_bound(movable.begin(), movable.end(), id) - movable.begin();
            return std::pair{gaps[(iteration / 2) % gaps.size()],
                             (index + iteration / 8) % movable.size()};
        };
        focus = *std::min_element(movable.begin(), movable.end(),
                                  [&](int a, int b) { return rank(a) < rank(b); });
    }

    std::vector<bool> related(layout.entities.size());
    for (const auto &stream : streams)
    {
        if (stream.src_entity == focus)
            related[stream.dst_entity] = true;
        if (stream.dst_entity == focus)
            related[stream.src_entity] = true;
    }
    const auto &origin = layout.entities[focus];
    const auto rank = [&](int id)
    {
        const auto &body = layout.entities[id];
        const int distance =
            std::max({0, origin.x - body.x - body.width, body.x - origin.x - origin.width}) +
            std::max({0, origin.y - body.y - body.height, body.y - origin.y - origin.height});
        return std::tuple{id != focus, id != partner, distance + 2 * !related[id], id};
    };
    std::sort(movable.begin(), movable.end(), [&](int a, int b) { return rank(a) < rank(b); });
    movable.resize(std::min<size_t>(movable.size(), 2 + (iteration / 4) % 4));
    return {std::move(movable)};
}

} // namespace aic
