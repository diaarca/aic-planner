#include "aic-planner/blueprint/blueprint_solver.hpp"
#include "aic-planner/blueprint/conveyor_router.hpp"
#include "aic-planner/blueprint/power_coverage.hpp"
#include "aic-planner/logging.hpp"
#include "aic-planner/profiling.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <set>
#include <tuple>

namespace aic
{
namespace
{
using Clock = std::chrono::steady_clock;

struct Rectangle
{
    int x, y, width, height;

    int right() const
    {
        return x + width;
    }
    int top() const
    {
        return y + height;
    }

    Rectangle expanded(int x_margin, int y_margin) const
    {
        return {x - x_margin, y - y_margin, width + 2 * x_margin, height + 2 * y_margin};
    }

    bool contains(Rectangle other) const
    {
        return x <= other.x && y <= other.y && right() >= other.right() && top() >= other.top();
    }

    bool overlaps(Rectangle other) const
    {
        return x < other.right() && other.x < right() && y < other.top() && other.y < top();
    }

    Rectangle merged(Rectangle other) const
    {
        const int left = std::min(x, other.x), bottom = std::min(y, other.y);
        return {left, bottom, std::max(right(), other.right()) - left,
                std::max(top(), other.top()) - bottom};
    }
};

struct Access
{
    int stream, neighbor;
    PlacedPort port;
};

struct Orientation
{
    int width, height;
    std::vector<Access> approaches;
};

using Pose = std::tuple<int, int, int>; // x, y, quarter turns

struct FacilityChoices
{
    std::array<Orientation, 4> orientations;
    std::vector<Pose> allowed_poses;
    bool fixed = false;
};

struct Tile
{
    bool occupied = false, bus = false;
    int stream = -1;
};

struct Climate
{
    int target, provider;
    const AreaClimate &rule;
};

struct SearchWeights
{
    int wire, footprint, clearance;
};

int tie_breaker(int x, int y, int rotation, int id, int attempt)
{
    // Stable variation of ties between starts, independent of the platform RNG.
    uint32_t hash = (x + 1U) * 73856093U ^ (y + 1U) * 19349663U ^ (rotation + 1U) * 83492791U ^
                    (id + 1U) * 2654435761U;
    hash ^= (attempt + 1U) * 1597334677U;
    hash ^= hash >> 16;
    return (hash * 2246822519U) >> 29;
}

} // namespace

bool BlueprintSolver::solve_greedy(const PlacementProblem &problem, const FactoryNetwork &network,
                                   RoutedPlacement &result)
{
    const auto now = Clock::now();
    const std::chrono::duration<double> budget(options_.placement_seconds);
    const auto deadline = budget < Clock::time_point::max() - now
                              ? now + std::chrono::duration_cast<Clock::duration>(budget)
                              : Clock::time_point::max();
    return search_greedy(problem, network, result, deadline, false);
}

bool BlueprintSolver::search_greedy(const PlacementProblem &problem, const FactoryNetwork &network,
                                    RoutedPlacement &result, Clock::time_point deadline,
                                    bool repairing)
{
    const auto stage = repairing ? ProfileStage::BlueprintCompactionDestroyRepair
                                 : ProfileStage::BlueprintPlacementGreedy;
    const auto routing_stage = repairing ? ProfileStage::BlueprintCompactionDestroyRepairRouting
                                         : ProfileStage::BlueprintRouting;
    StageTimer placement_timer(options_.profile, stage);
    const auto &entities = network.entities;
    const auto streams = repairing ? result.streams : network.streams;
    const auto *area = problem.plan.area;
    const auto name = area ? area->name + "/" + problem.name : problem.name;
    if (std::any_of(entities.begin(), entities.end(),
                    [](const auto &entity)
                    { return entity.projection || !entity.seed_loop.empty(); }) ||
        std::any_of(streams.begin(), streams.end(),
                    [](const auto &stream) { return !stream.fixed_path.empty(); }))
    {
        log(LogLevel::Debug, name,
            repairing ? ": keeping the routed crop module or Array geometry"
                      : ": greedy placement requires independent facility poses");
        placement_timer.stop();
        return repairing || solve_cp_sat(problem, network, result);
    }

    const auto incumbent_pose = [&](int id) -> Pose
    {
        const auto &placed = result.layout.entities[id];
        return {placed.x + result.origin.first, placed.y + result.origin.second,
                (placed.rotation - entities[id].base_rotation + 360) % 360 / 90};
    };
    const int width = problem.grid_w;
    int height = problem.grid_h;
    if (repairing && !area && network.total_unloaders)
    {
        const auto first = std::find_if(entities.begin(), entities.end(),
                                        [](const auto &entity) { return entity.is_unloader; });
        const auto &placed = result.layout.entities[first->id];
        height = placed.y + result.origin.second + placed.height;
    }
    const Rectangle grid{0, 0, width, height};
    const auto index = [width](int x, int y) { return y * width + x; };
    std::vector<Tile> obstacles(width * height);
    std::vector<std::pair<int, int>> blocked, reserved;
    if (area)
    {
        for (const auto &piece : area->depot_bus)
            for (int y = piece.y; y < piece.y + piece.height; ++y)
                for (int x = piece.x; x < piece.x + piece.width; ++x)
                {
                    obstacles[index(x, y)].bus = true;
                    reserved.emplace_back(x, y);
                }
        if (area->rebuilding_port && !network.delivery)
        {
            const auto &port = *area->rebuilding_port;
            for (int y = port.y; y < port.y + port.height; ++y)
                for (int x = port.x; x < port.x + port.width; ++x)
                {
                    obstacles[index(x, y)].occupied = true;
                    blocked.emplace_back(x, y);
                    reserved.emplace_back(x, y);
                }
        }
    }

    const auto unloader_slots = area && network.total_unloaders
                                    ? depot_attachments(*area, network.unloader_width)
                                    : std::vector<Pose>{};
    std::vector<FacilityChoices> choices(entities.size());
    std::vector<Climate> climates;
    int unloader_index = 0, loader_width = 0;
    for (const auto &entity : entities)
    {
        auto &choice = choices[entity.id];
        if (entity.site)
            choice.allowed_poses.emplace_back(entity.site->x, entity.site->y,
                                              entity.site->rotation / 90);
        else if (entity.id == network.stash_entity_id && network.delivery)
            choice.allowed_poses.emplace_back(network.delivery->x, network.delivery->y,
                                              network.delivery->rotation / 90);
        else if (entity.is_unloader && area)
        {
            if (unloader_slots.empty())
                return false;
            choice.allowed_poses = unloader_slots;
        }
        else if (entity.is_unloader && repairing)
            choice.allowed_poses.push_back(incumbent_pose(entity.id));
        else if (entity.is_unloader)
            choice.allowed_poses.emplace_back(network.unloader_width * unloader_index++, height - 1,
                                              0);
        else if (area && entity.type == "loader_1")
        {
            loader_width += entity.base_w;
            choice.allowed_poses = depot_attachments(*area, entity.base_w);
            if (choice.allowed_poses.empty())
                return false;
        }
        choice.fixed = choice.allowed_poses.size() == 1;
        if (entity.climate)
            climates.push_back({entity.id, entity.climate_provider, *entity.climate});

        for (int rotation = 0; rotation < 4; ++rotation)
        {
            auto &orientation = choice.orientations[rotation];
            orientation.width = rotation % 2 ? entity.base_h : entity.base_w;
            orientation.height = rotation % 2 ? entity.base_w : entity.base_h;
            for (size_t s = 0; s < streams.size(); ++s)
            {
                const auto &stream = streams[s];
                const bool input = stream.dst_entity == entity.id;
                if (!input && stream.src_entity != entity.id)
                    continue;
                const auto &port = input ? entity.inputs[stream.dst_port_idx]
                                         : entity.outputs[stream.src_port_idx];
                orientation.approaches.push_back(
                    {static_cast<int>(s), input ? stream.src_entity : stream.dst_entity,
                     rotate_port({port.x, port.y, input, port.fx, port.fy, port.type, ""},
                                 entity.base_w, entity.base_h, rotation * 90)});
            }
        }
    }

    constexpr std::array<SearchWeights, 8> weights{{
        {8, 1, 1},
        {12, 1, 2},
        {5, 2, 1},
        {9, 1, 0},
        {6, 2, 0},
        {4, 3, 0},
        {12, 0, 2},
        {6, 1, 4},
    }};
    std::vector<int> movable;
    for (size_t id = 0; id < choices.size(); ++id)
        if (!choices[id].fixed)
            movable.push_back(static_cast<int>(id));
    std::set<std::vector<std::optional<Pose>>> seen;
    const auto rank = [](const BlueprintLayout &layout) {
        return std::pair{int64_t{layout.bounding_width} * layout.bounding_height,
                         layout.belt_tiles()};
    };
    int routed_attempts = 0, improvements = 0;
    placement_timer.stop();
    for (int attempt = 0; attempt < options_.max_attempts && Clock::now() < deadline; ++attempt)
    {
        StageTimer search_timer(options_.profile, stage);
        const auto weight = weights[attempt % weights.size()];
        const auto area_limit = repairing ? rank(result.layout).first : int64_t{width} * height;
        auto tiles = obstacles;
        std::vector<std::optional<Pose>> poses(entities.size());
        std::vector<std::optional<Rectangle>> footprints(entities.size());
        std::vector<std::optional<PlacedPort>> endpoints(streams.size());
        std::optional<Rectangle> bounds;
        const auto place = [&](int id, const Pose &pose)
        {
            poses[id] = pose;
            const auto [x, y, rotation] = pose;
            const auto &orientation = choices[id].orientations[rotation];
            const Rectangle body{x, y, orientation.width, orientation.height};
            footprints[id] = body;
            bounds = bounds ? bounds->merged(body) : body;
            for (int row = y; row < body.top(); ++row)
                for (int col = x; col < body.right(); ++col)
                    tiles[index(col, row)].occupied = true;
            for (const auto &access : orientation.approaches)
            {
                auto port = access.port;
                port.x += x;
                port.y += y;
                tiles[index(port.x + port.fx, port.y + port.fy)].stream = access.stream;
                endpoints[access.stream] = port;
            }
        };

        auto search_box = grid;
        size_t remaining = entities.size();
        if (repairing)
        {
            const auto neighborhood =
                destroy_neighborhood(result, movable, entities.size(), attempt);
            const auto &removed = neighborhood.facilities;
            if (removed.empty())
                break;
            std::optional<Rectangle> incumbent_bounds;
            for (const auto &entity : entities)
            {
                const auto pose = incumbent_pose(entity.id);
                const auto [x, y, rotation] = pose;
                const auto &orientation = choices[entity.id].orientations[rotation];
                const Rectangle body{x, y, orientation.width, orientation.height};
                incumbent_bounds = incumbent_bounds ? incumbent_bounds->merged(body) : body;
                if (std::find(removed.begin(), removed.end(), entity.id) == removed.end())
                {
                    place(entity.id, pose);
                    --remaining;
                }
            }
            constexpr int margin = 3;
            search_box = incumbent_bounds->expanded(margin, margin);
            if (neighborhood.trimmed_side >= 0)
            {
                const int reduction = margin + neighborhood.trim_depth;
                if (neighborhood.trimmed_side < 2)
                    search_box.width -= reduction;
                else
                    search_box.height -= reduction;
                if (neighborhood.trimmed_side == 0)
                    search_box.x += reduction;
                if (neighborhood.trimmed_side == 2)
                    search_box.y += reduction;
            }
        }

        for (; remaining > 0 && Clock::now() < deadline; --remaining)
        {
            auto priority = [&](int id)
            {
                const auto &choice = choices[id];
                const auto &accesses = choice.orientations.front().approaches;
                const auto connected = std::count_if(
                    accesses.begin(), accesses.end(),
                    [&](const Access &access) { return poses[access.neighbor].has_value(); });
                const auto degree = static_cast<int>(accesses.size());
                return std::tuple{choice.fixed, !choice.allowed_poses.empty(),
                                  connected * (attempt % 3 == 2 ? 2 : 4) + degree,
                                  entities[id].base_w * entities[id].base_h,
                                  tie_breaker(0, 0, 0, id, attempt)};
            };
            int next = -1;
            for (const auto &entity : entities)
                if (!poses[entity.id] && (next < 0 || priority(entity.id) > priority(next)))
                    next = entity.id;

            const auto &choice = choices[next];
            std::optional<Pose> selected;
            int best_score = std::numeric_limits<int>::max();
            const auto evaluate = [&](int x, int y, int rotation)
            {
                const auto &orientation = choice.orientations[rotation];
                const Rectangle body{x, y, orientation.width, orientation.height};
                if (!grid.contains(body) || !search_box.contains(body))
                    return;
                const auto span = bounds ? bounds->merged(body) : body;
                if (options_.blueprint_size && (span.width > options_.blueprint_size->first ||
                                                span.height > options_.blueprint_size->second))
                    return;

                int distance = 0;
                const auto docks = [&](const Access &access)
                {
                    const auto &port = access.port;
                    const auto &other = endpoints[access.stream];
                    if (!other || x + port.x + port.fx != other->x ||
                        y + port.y + port.fy != other->y || x + port.x != other->x + other->fx ||
                        y + port.y != other->y + other->fy)
                        return false;
                    const auto &stream = streams[access.stream];
                    return allows_adjacent_pipe_connection(stream.phase,
                                                           entities[stream.src_entity].type,
                                                           entities[stream.dst_entity].type);
                };
                for (const auto &access : orientation.approaches)
                {
                    const auto &port = access.port;
                    const int ax = x + port.x + port.fx, ay = y + port.y + port.fy;
                    if (!grid.contains({ax, ay, 1, 1}))
                        return;
                    const auto &tile = tiles[index(ax, ay)];
                    if (docks(access))
                        continue;
                    if (tile.occupied || (tile.bus && port.type == TransportMedium::Solid) ||
                        (tile.stream >= 0 && tile.stream != access.stream))
                        return;
                    if (const auto &other = endpoints[access.stream])
                    {
                        const int dx = other->x + other->fx - ax;
                        const int dy = other->y + other->fy - ay;
                        distance += std::abs(dx) + std::abs(dy);
                        // Approaching a port from behind tends to require extra turns.
                        distance += 3 * (dx * port.fx + dy * port.fy < 0);
                        distance += 3 * (dx * other->fx + dy * other->fy > 0);
                    }
                }
                const int perimeter = span.width + span.height;
                const int footprint = span.width * span.height;
                if (footprint > area_limit)
                    return;
                const int score =
                    8 * (weight.wire * distance + weight.footprint * (perimeter + footprint / 8) +
                         std::max(span.width, span.height)) +
                    tie_breaker(x, y, rotation, next, attempt);
                if (score >= best_score)
                    return;

                for (int row = y; row < body.top(); ++row)
                    for (int col = x; col < body.right(); ++col)
                    {
                        const auto &tile = tiles[index(col, row)];
                        if (tile.occupied || tile.bus ||
                            (tile.stream >= 0 && std::none_of(orientation.approaches.begin(),
                                                              orientation.approaches.end(),
                                                              [&](const Access &access)
                                                              {
                                                                  return access.stream ==
                                                                             tile.stream &&
                                                                         x + access.port.x == col &&
                                                                         y + access.port.y == row &&
                                                                         docks(access);
                                                              })))
                            return;
                    }
                for (const auto &target : climates)
                {
                    const auto target_body =
                        target.target == next ? std::optional{body} : footprints[target.target];
                    if (!target_body)
                        continue;
                    for (const auto &source : climates)
                    {
                        if (target.target != next && source.provider != next)
                            continue;
                        const auto provider_body = source.provider == next
                                                       ? std::optional{body}
                                                       : footprints[source.provider];
                        if (!provider_body)
                            continue;
                        const auto coverage =
                            provider_body->expanded(source.rule.range_x, source.rule.range_y);
                        if ((target.target == source.target && !coverage.contains(*target_body)) ||
                            (target.rule.environment != source.rule.environment &&
                             coverage.overlaps(*target_body)))
                            return;
                    }
                }
                if (!choice.fixed && choice.allowed_poses.empty() && weight.clearance > 0)
                    for (size_t id = 0; id < footprints.size(); ++id)
                        if (footprints[id] && choices[id].allowed_poses.empty() &&
                            body.expanded(weight.clearance, weight.clearance)
                                .overlaps(*footprints[id]))
                            return;

                best_score = score;
                selected = Pose{x, y, rotation};
            };
            if (choice.allowed_poses.empty())
            {
                const int center_x = bounds ? bounds->x + bounds->width / 2 : width / 2;
                const int center_y = bounds ? bounds->y + bounds->height / 2 : height / 2;
                // Seed the search near existing placements so most distant poses are
                // rejected by score before scanning their footprints.
                for (int rotation = 0; rotation < 4; ++rotation)
                {
                    if (entities[next].array_field &&
                        rotation != entities[next].array_field->belt_rotation / 90)
                        continue;
                    evaluate(center_x, center_y, rotation);
                    const int top = std::min(height, search_box.top());
                    const int right = std::min(width, search_box.right());
                    for (int y = std::max(0, search_box.y);
                         y + choice.orientations[rotation].height <= top; ++y)
                    {
                        if (Clock::now() >= deadline)
                            break;
                        for (int x = std::max(0, search_box.x);
                             x + choice.orientations[rotation].width <= right; ++x)
                            evaluate(x, y, rotation);
                    }
                }
            }
            else
                for (const auto &[x, y, rotation] : choice.allowed_poses)
                    evaluate(x, y, rotation);

            if (!selected)
                break;
            place(next, *selected);
        }
        if (std::any_of(poses.begin(), poses.end(), [](const auto &pose) { return !pose; }) ||
            !seen.insert(poses).second)
            continue;
        search_timer.stop();

        StageTimer layout_timer(options_.profile, ProfileStage::BlueprintLayout);
        BlueprintLayout candidate;
        candidate.product_name = problem.name;
        candidate.depot_length = network.total_unloaders * network.unloader_width + loader_width;
        candidate.blocked_tiles = blocked;
        if (area)
            candidate.depot_bus = area->depot_bus;
        std::map<std::string, int> instance_counts;
        for (const auto &entity : entities)
        {
            const auto [x, y, rotation] = *poses[entity.id];
            candidate.entities.push_back(
                place_entity(entity, x, y, rotation * 90, instance_counts[entity.type]++));
        }
        layout_timer.stop();
        ++routed_attempts;
        auto routed_streams = streams;
        const auto route_deadline =
            std::min(deadline, Clock::now() + std::chrono::milliseconds(100));
        const auto routing =
            measure_stage(options_.profile, routing_stage,
                          [&]
                          {
                              return route_conveyors(candidate, routed_streams, width, height,
                                                     route_deadline, options_.allow_overpasses,
                                                     area && area->allow_pipe_over_belt, {},
                                                     {options_.routing, options_.profile});
                          });
        if (!routing.feasible)
            continue;
        if (electric_pylon_ &&
            !measure_stage(options_.profile, ProfileStage::BlueprintPowerCoverage,
                           [&]
                           {
                               return place_electric_pylons(candidate, network, *electric_pylon_,
                                                            width, height, reserved, deadline);
                           }))
            continue;

        StageTimer normalization_timer(options_.profile, ProfileStage::BlueprintLayout);
        for (const auto &climate : climates)
        {
            const auto &target = *footprints[climate.target];
            const auto source =
                footprints[climate.provider]->expanded(climate.rule.range_x, climate.rule.range_y);
            candidate.needed_climates.push_back(
                {climate.rule.environment, target.x, target.y, target.width, target.height});
            candidate.emitted_climates.push_back(
                {climate.rule.environment, source.x, source.y, source.width, source.height});
        }
        const auto origin = candidate.normalize();
        if (options_.blueprint_size &&
            (candidate.bounding_width > options_.blueprint_size->first ||
             candidate.bounding_height > options_.blueprint_size->second))
            continue;
        candidate.blocked_tiles.clear();
        if (problem.anchored)
        {
            candidate.fixed_area = area->name;
            candidate.area_origin = origin;
        }
        normalization_timer.stop();
        if (!repairing)
        {
            result = {std::move(candidate), std::move(routed_streams), {}, origin};
            log(LogLevel::Debug, name, ": greedy placement routed ", routed_attempts,
                " candidate(s)");
            return true;
        }
        if (rank(candidate) < rank(result.layout))
        {
            result = {std::move(candidate), std::move(routed_streams), {}, origin};
            ++improvements;
        }
    }
    if (repairing)
    {
        log(LogLevel::Debug, name, ": destroy-repair routed ", routed_attempts,
            " neighborhood(s) with ", improvements, " accepted improvements");
        return true;
    }
    status_ = BlueprintStatus::RoutingExhausted;
    log(LogLevel::Debug, name, ": greedy placement tried ", routed_attempts,
        " candidate(s) without a feasible route");
    return false;
}

} // namespace aic
