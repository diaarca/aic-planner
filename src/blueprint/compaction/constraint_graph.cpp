#include "aic-planner/blueprint/blueprint_solver.hpp"
#include "aic-planner/blueprint/conveyor_router.hpp"
#include "aic-planner/blueprint/power_coverage.hpp"
#include "aic-planner/profiling.hpp"
#include <algorithm>
#include <cstdint>
#include <numeric>
#include <set>

namespace aic
{
namespace
{
using Cell = std::pair<int, int>;
using Clock = std::chrono::steady_clock;

struct Body
{
    int x, y, width, height;
    bool fixed;
};

// Each forward edge preserves the clearance between bodies that overlap on the other axis.
bool compact_axis(std::vector<Body> &bodies, bool horizontal, int direction, int boundary,
                  int clearance, int max_shift)
{
    const auto length = [&](const Body &b) { return horizontal ? b.width : b.height; };
    const auto position = [&](const Body &b) { return horizontal ? b.x : b.y; };
    const auto start = [&](const Body &b)
    { return direction > 0 ? position(b) : -position(b) - length(b); };
    const auto overlaps = [&](const Body &a, const Body &b)
    {
        return horizontal ? a.y < b.y + b.height && b.y < a.y + a.height
                          : a.x < b.x + b.width && b.x < a.x + a.width;
    };
    std::vector<size_t> order(bodies.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(),
              [&](size_t a, size_t b) {
                  return std::pair{start(bodies[a]), a} < std::pair{start(bodies[b]), b};
              });
    std::vector<int> earliest(bodies.size());
    for (size_t j = 0; j < order.size(); ++j)
    {
        const auto &body = bodies[order[j]];
        const int original = start(body);
        earliest[j] = body.fixed ? original : std::max(boundary, original - max_shift);
        for (size_t i = 0; i < j; ++i)
        {
            const auto &before = bodies[order[i]];
            if (!overlaps(before, body))
                continue;
            const int gap = original - start(before) - length(before);
            if (gap < 0)
                return false;
            earliest[j] =
                std::max(earliest[j], earliest[i] + length(before) + std::min(clearance, gap));
        }
        if (body.fixed && earliest[j] != original)
            return false;
    }
    for (size_t i = 0; i < order.size(); ++i)
    {
        auto &body = bodies[order[i]];
        if (!body.fixed)
            (horizontal ? body.x : body.y) =
                direction > 0 ? earliest[i] : -earliest[i] - length(body);
    }
    return true;
}

auto layout_score(const BlueprintLayout &layout)
{
    const int64_t w = layout.bounding_width, h = layout.bounding_height;
    return std::tuple{w * h, layout.belt_tiles(), w + h};
}
} // namespace

void BlueprintSolver::compact_constraint_graph(const PlacementProblem &problem,
                                               const FactoryNetwork &network,
                                               RoutedPlacement &result, Clock::time_point deadline)
{
    const auto *area = problem.plan.area;
    if (std::any_of(network.entities.begin(), network.entities.end(),
                    [](const auto &entity) {
                        return entity.projection || entity.array_field || !entity.seed_loop.empty();
                    }) ||
        std::any_of(result.streams.begin(), result.streams.end(),
                    [](const auto &stream) { return !stream.fixed_path.empty(); }))
        return;

    StageTimer setup(options_.profile, ProfileStage::BlueprintCompactionConstraintGraph);
    std::vector<bool> fixed(network.entities.size());
    for (const auto &entity : network.entities)
    {
        fixed[entity.id] = fixed[entity.id] || entity.site || entity.is_unloader ||
                           (area && entity.type == "loader_1") ||
                           (network.delivery && entity.id == network.stash_entity_id);
        if (entity.climate)
        {
            fixed[entity.id] = true;
            fixed[entity.climate_provider] = true;
        }
    }
    std::vector<Body> obstacles;
    std::vector<Cell> blocked, reserved;
    const auto reserve = [&](const DepotBusPiece &piece, bool blocks_routing)
    {
        obstacles.push_back({piece.x, piece.y, piece.width, piece.height, true});
        for (int y = piece.y; y < piece.y + piece.height; ++y)
            for (int x = piece.x; x < piece.x + piece.width; ++x)
            {
                reserved.emplace_back(x, y);
                if (blocks_routing)
                    blocked.emplace_back(x, y);
            }
    };
    if (area)
    {
        for (const auto &piece : area->depot_bus)
            reserve(piece, false);
        if (area->rebuilding_port && !network.delivery)
            reserve(*area->rebuilding_port, true);
    }
    const auto route = [&](BlueprintLayout &candidate, std::vector<StreamLink> &streams)
    {
        return measure_stage(
            options_.profile, ProfileStage::BlueprintCompactionConstraintGraphRouting,
            [&]
            {
                const auto slice = std::min(deadline, Clock::now() + std::chrono::milliseconds(80));
                const int height = !area && network.total_unloaders
                                       ? result.origin.second + result.layout.bounding_height
                                       : problem.grid_h;
                return route_conveyors(candidate, streams, problem.grid_w, height, slice,
                                       options_.allow_overpasses,
                                       area && area->allow_pipe_over_belt, {},
                                       {options_.routing, options_.profile})
                    .feasible;
            });
    };
    constexpr std::pair<int, int> directions[] = {
        {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1},
    };
    std::set<std::vector<Cell>> seen;
    setup.stop();
    int attempts = 0;
    // Test small coordinated shifts before compressing all the way to the boundary.
    const int full_shift = std::max(problem.grid_w, problem.grid_h);
    const std::pair<int, int> passes[] = {{1, 2}, {1, full_shift}, {0, 2},
                                          {2, 4}, {0, full_shift}, {2, full_shift}};
    for (const auto &[clearance, max_shift] : passes)
        for (const auto &[horizontal, vertical] : directions)
        {
            if (attempts == options_.max_attempts || Clock::now() >= deadline)
                return;
            StageTimer trial(options_.profile, ProfileStage::BlueprintCompactionConstraintGraph);
            const auto [ox, oy] = result.origin;
            std::vector<Body> bodies;
            for (size_t id = 0; id < fixed.size(); ++id)
            {
                const auto &entity = result.layout.entities[id];
                bodies.push_back(
                    {entity.x + ox, entity.y + oy, entity.width, entity.height, fixed[id]});
            }
            bodies.insert(bodies.end(), obstacles.begin(), obstacles.end());
            if ((horizontal &&
                 !compact_axis(bodies, true, horizontal,
                               horizontal > 0 ? ox : -ox - result.layout.bounding_width, clearance,
                               max_shift)) ||
                (vertical && !compact_axis(bodies, false, vertical,
                                           vertical > 0 ? oy : -oy - result.layout.bounding_height,
                                           clearance, max_shift)))
                continue;
            BlueprintLayout candidate = result.layout;
            candidate.entities.resize(fixed.size());
            if (area)
                candidate.depot_bus = area->depot_bus;
            candidate.blocked_tiles = blocked;
            std::vector<Cell> positions;
            std::vector<bool> moved(fixed.size());
            for (size_t id = 0; id < fixed.size(); ++id)
            {
                auto &entity = candidate.entities[id];
                const auto &body = bodies[id];
                const int dx = body.x - entity.x, dy = body.y - entity.y;
                moved[id] = dx != ox || dy != oy;
                entity.x = body.x;
                entity.y = body.y;
                for (auto &port : entity.ports)
                {
                    port.x += dx;
                    port.y += dy;
                }
                positions.emplace_back(body.x, body.y);
            }
            if (std::none_of(moved.begin(), moved.end(), [](bool value) { return value; }) ||
                !seen.insert(std::move(positions)).second)
                continue;
            ++attempts;

            std::set<Cell> bridges;
            for (const auto *cells :
                 {&result.layout.conveyor_overpasses, &result.layout.pipe_overpasses,
                  &result.layout.pipe_belt_crossings})
                bridges.insert(cells->begin(), cells->end());
            auto streams = result.streams;
            bool kept_routes = false;
            for (size_t i = 0; i < streams.size(); ++i)
            {
                auto &stream = streams[i];
                const auto &path = result.layout.conveyor_paths[i];
                if (moved[stream.src_entity] || moved[stream.dst_entity] || path.size() <= 2 ||
                    std::any_of(path.begin(), path.end(),
                                [&](const Cell &cell) { return bridges.count(cell) != 0; }))
                    continue;
                for (auto tile = path.begin() + 1; tile != path.end() - 1; ++tile)
                    stream.fixed_path.emplace_back(tile->first + ox, tile->second + oy);
                kept_routes = true;
            }
            trial.stop();
            if (!route(candidate, streams))
            {
                if (!kept_routes || Clock::now() >= deadline)
                    continue;
                streams = result.streams;
                if (!route(candidate, streams))
                    continue;
            }
            for (auto &stream : streams)
                stream.fixed_path.clear();
            if (electric_pylon_ &&
                !measure_stage(options_.profile, ProfileStage::BlueprintPowerCoverage,
                               [&]
                               {
                                   return place_electric_pylons(candidate, network,
                                                                *electric_pylon_, problem.grid_w,
                                                                problem.grid_h, reserved, deadline);
                               }))
                continue;

            const StageTimer finish(options_.profile,
                                    ProfileStage::BlueprintCompactionConstraintGraph);
            const auto origin = candidate.normalize();
            const int max_height = !area && network.total_unloaders
                                       ? oy + result.layout.bounding_height
                                       : problem.grid_h;
            if (origin.second + candidate.bounding_height > max_height ||
                (options_.blueprint_size &&
                 (candidate.bounding_width > options_.blueprint_size->first ||
                  candidate.bounding_height > options_.blueprint_size->second)) ||
                layout_score(candidate) >= layout_score(result.layout))
                continue;
            candidate.area_origin = problem.anchored ? origin : Cell{};
            candidate.blocked_tiles.clear();
            result = {std::move(candidate), std::move(streams), {}, origin};
        }
}
} // namespace aic
