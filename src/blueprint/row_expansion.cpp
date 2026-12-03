#include "aic-planner/blueprint/blueprint_compactor.hpp"
#include "aic-planner/blueprint/blueprint_solver.hpp"
#include "aic-planner/blueprint/plant_module.hpp"
#include "aic-planner/blueprint/power_coverage.hpp"
#include "aic-planner/logging.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <numeric>
#include <set>
#include <tuple>

namespace aic
{
namespace
{
using Clock = std::chrono::steady_clock;

struct Member
{
    int entity, x, y, rotation;
};

struct Block
{
    int width, height;
    std::vector<Member> members;
    std::vector<int> predecessors, successors;
};

struct RowGraph
{
    std::vector<Block> blocks;
    std::vector<int> unloaders;
    std::map<int, std::vector<int>> levels;
};

int flow_rotation(const FactoryEntity &entity, const std::vector<StreamLink> &streams)
{
    if (entity.is_unloader)
        return 0;
    // Orient used inputs toward the depot and used outputs toward the next row.
    const std::array<int, 4> rotations{180, 90, 270, 0};
    auto score = [&](int rotation)
    {
        int alignment = 0;
        for (const auto &stream : streams)
        {
            const auto vertical = [&](const Port &port)
            {
                return rotate_port({port.x, port.y, false, port.fx, port.fy, port.type, ""},
                                   entity.base_w, entity.base_h, rotation)
                    .fy;
            };
            if (stream.dst_entity == entity.id)
                alignment += vertical(entity.inputs[stream.dst_port_idx]);
            if (stream.src_entity == entity.id)
                alignment -= vertical(entity.outputs[stream.src_port_idx]);
        }
        return alignment;
    };
    return *std::max_element(rotations.begin(), rotations.end(),
                             [&](int a, int b) { return score(a) < score(b); });
}

RowGraph build_rows(const FactoryNetwork &network, const std::map<int, int> &module_pylons,
                    bool standalone_plant)
{
    RowGraph graph;
    std::vector<int> block_of(network.entities.size(), -1);
    auto add = [&](int width, int height, std::vector<Member> members)
    {
        const int id = graph.blocks.size();
        for (const auto &member : members)
            block_of[member.entity] = id;
        graph.blocks.push_back({width, height, std::move(members), {}, {}});
        return id;
    };
    // Contract seed feedback so the remaining dependency graph can be layered.
    for (const auto &picker : network.entities)
        if (picker.loop_role == SeedLoopRole::Picker)
        {
            const auto &planter = network.entities[picker.loop_partner];
            if (picker.loop_harvest >= 0)
            {
                std::vector<Member> members{{planter.id, 0, 3, 180},
                                            {picker.id, 5, 3, 0},
                                            {picker.loop_harvest, 10, 3, 180},
                                            {module_pylons.at(picker.id), 9, 0, 0}};
                if (standalone_plant)
                    members.push_back({network.stash_entity_id, 6, 0, 270});
                add(plant_module_width, plant_module_height, std::move(members));
            }
            else
            {
                // The seed-only pair has two belts around the sides of the picker's port banks.
                add(planter.base_w + picker.base_w + 4, std::max(planter.base_h, picker.base_h) + 2,
                    {{planter.id, 0, 1, 180}, {picker.id, planter.base_w + 4, 1, 180}});
            }
        }

    for (const auto &entity : network.entities)
        if (block_of[entity.id] < 0)
        {
            const int rotation = flow_rotation(entity, network.streams);
            const bool sideways = rotation % 180 != 0;
            const int id =
                add(sideways ? entity.base_h : entity.base_w,
                    sideways ? entity.base_w : entity.base_h, {{entity.id, 0, 0, rotation}});
            if (entity.is_unloader)
                graph.unloaders.push_back(id);
        }

    for (const auto &stream : network.streams)
    {
        const int from = block_of[stream.src_entity], to = block_of[stream.dst_entity];
        if (from != to)
        {
            graph.blocks[from].successors.push_back(to);
            graph.blocks[to].predecessors.push_back(from);
        }
    }
    std::vector<int> pending, level(graph.blocks.size());
    std::vector<int> order;
    for (const auto &block : graph.blocks)
    {
        if (block.predecessors.empty())
            order.push_back(pending.size());
        pending.push_back(block.predecessors.size());
    }
    for (size_t i = 0; i < order.size(); ++i)
        for (const int next : graph.blocks[order[i]].successors)
        {
            level[next] = std::max(level[next], level[order[i]] + 1);
            if (--pending[next] == 0)
                order.push_back(next);
        }
    if (order.size() != graph.blocks.size())
        return graph;

    const int sink = block_of[network.stash_entity_id];
    std::vector<int> latest(graph.blocks.size(), level[sink]);
    for (auto it = order.rbegin(); it != order.rend(); ++it)
    {
        const int id = *it;
        for (const int successor : graph.blocks[id].successors)
            latest[id] = std::min(latest[id], latest[successor] - 1);
        if (!network.entities[graph.blocks[id].members.front().entity].is_unloader)
            graph.levels[std::max(level[id], latest[id])].push_back(id);
    }
    return graph;
}

enum class RowAlignment
{
    Predecessors,
    CropsAtEdge,
    Left
};

struct Clearances
{
    int vertical, horizontal, side;
    RowAlignment alignment = RowAlignment::Predecessors;
};

struct PlacementTrial
{
    Clearances spacing;
    std::vector<int> gaps;
    int repairs = 0;
};

struct Shelf
{
    std::vector<int> blocks;
    int x, width, height;
};

std::vector<Shelf> pack_shelves(const RowGraph &graph, int width, Clearances spacing)
{
    std::vector<Shelf> shelves;
    std::vector<int> centers(graph.blocks.size(), width / 2);
    auto record = [&](Shelf shelf, int gap)
    {
        int x = shelf.x;
        for (const int id : shelf.blocks)
        {
            centers[id] = x + graph.blocks[id].width / 2;
            x += graph.blocks[id].width + gap;
        }
        shelves.push_back(std::move(shelf));
    };
    if (!graph.unloaders.empty())
    {
        const int frontage =
            std::accumulate(graph.unloaders.begin(), graph.unloaders.end(), 0,
                            [&](int sum, int id) { return sum + graph.blocks[id].width; });
        const int x = spacing.alignment == RowAlignment::Left ? 0 : (width - frontage) / 2;
        record({graph.unloaders, x, frontage, 1}, 0);
    }
    for (const auto &[level, blocks] : graph.levels)
    {
        std::vector<std::pair<int, int>> ordered;
        for (const int id : blocks)
        {
            const auto &incoming = graph.blocks[id].predecessors;
            int center = width / 2;
            if (spacing.alignment == RowAlignment::CropsAtEdge &&
                graph.blocks[id].members.size() > 1)
                center = width;
            else if (!incoming.empty())
                center = std::accumulate(incoming.begin(), incoming.end(), 0,
                                         [&](int sum, int from) { return sum + centers[from]; }) /
                         static_cast<int>(incoming.size());
            ordered.emplace_back(center, id);
        }
        std::sort(ordered.begin(), ordered.end());

        Shelf shelf{{}, 0, 0, 0};
        int center_sum = 0;
        auto close = [&]
        {
            const int target = center_sum / static_cast<int>(shelf.blocks.size());
            shelf.x = spacing.alignment == RowAlignment::Left
                          ? spacing.side
                          : std::clamp(target - shelf.width / 2, spacing.side,
                                       width - spacing.side - shelf.width);
            record(std::move(shelf), spacing.horizontal);
            shelf = {{}, 0, 0, 0};
            center_sum = 0;
        };
        for (const auto &[center, id] : ordered)
        {
            const auto &block = graph.blocks[id];
            if (block.width > width - 2 * spacing.side)
                return {};
            if (!shelf.blocks.empty() &&
                shelf.width + spacing.horizontal + block.width > width - 2 * spacing.side)
                close();
            if (!shelf.blocks.empty())
                shelf.width += spacing.horizontal;
            shelf.width += block.width;
            shelf.height = std::max(shelf.height, block.height);
            shelf.blocks.push_back(id);
            center_sum += center;
        }
        close();
    }
    return shelves;
}

bool enough_vertical_tracks(const BlueprintLayout &layout, const std::vector<StreamLink> &streams,
                            int width, int height)
{
    // Every belt between machines on opposite sides needs its own track across the cut.
    // Counting unused port tiles as open makes capacity an upper bound.
    std::vector<std::vector<bool>> open(height, std::vector<bool>(width, true));
    for (const auto &entity : layout.entities)
    {
        if (entity.x < 0 || entity.y < 0 || entity.x + entity.width > width ||
            entity.y + entity.height > height)
            return false;
        for (int y = entity.y; y < entity.y + entity.height; ++y)
            for (int x = entity.x; x < entity.x + entity.width; ++x)
            {
                if (!open[y][x])
                    return false;
                open[y][x] = false;
            }
    }
    for (const auto &entity : layout.entities)
        for (const auto &port : entity.ports)
            open[port.y][port.x] = true;
    std::vector<int> changes(height);
    for (const auto &stream : streams)
    {
        const auto *below = &layout.entities[stream.src_entity];
        const auto *above = &layout.entities[stream.dst_entity];
        if (below->y > above->y)
            std::swap(below, above);
        const int boundary = below->y + below->height;
        if (boundary <= above->y)
        {
            ++changes[boundary - 1];
            --changes[above->y];
        }
    }
    int demand = 0;
    for (int y = 0; y + 1 < height; ++y)
    {
        demand += changes[y];
        int capacity = 0;
        for (int x = 0; x < width; ++x)
            capacity += open[y][x] && open[y + 1][x];
        if (demand > capacity)
            return false;
    }
    return true;
}

// Channel density is a pressure estimate. Belts may detour or cross in another channel.
int busiest_gap(const BlueprintLayout &layout, const std::vector<StreamLink> &streams,
                const std::vector<int> &conflicts, const std::vector<int> &shelf_of,
                const std::vector<int> &gaps, int width)
{
    std::vector<std::vector<int>> interval_changes(gaps.size(), std::vector<int>(width + 1));
    std::vector<int> terminal_demand(gaps.size());
    for (const int index : conflicts)
    {
        const auto &edge = streams[index];
        const int from = shelf_of[edge.src_entity], to = shelf_of[edge.dst_entity];
        if (from == to)
            continue;
        const auto &source = layout.entities[edge.src_entity];
        const auto &destination = layout.entities[edge.dst_entity];
        const int tx = destination.ports[edge.dst_port_idx].x;
        const auto &output =
            *std::next(std::find_if(source.ports.begin(), source.ports.end(),
                                    [](const PlacedPort &port) { return !port.is_input; }),
                       edge.src_port_idx);
        const int left = std::min(output.x, tx), right = std::max(output.x, tx);
        const int first = std::min(from, to), last = std::max(from, to);
        ++terminal_demand[first];
        ++terminal_demand[last - 1];
        for (int gap = first; gap < last; ++gap)
        {
            ++interval_changes[gap][left];
            --interval_changes[gap][right + 1];
        }
    }
    int selected = -1, pressure = 0;
    for (size_t gap = 0; gap < gaps.size(); ++gap)
    {
        int density = 0, active = 0;
        for (const int change : interval_changes[gap])
        {
            active += change;
            density = std::max(density, active);
        }
        const int score = density + terminal_demand[gap] - gaps[gap];
        if (score > pressure)
        {
            selected = gap;
            pressure = score;
        }
    }
    return selected;
}
} // namespace

bool BlueprintSolver::solve_row_expansion(const PlacementProblem &problem, FactoryNetwork network,
                                          BlueprintLayout &layout)
{
    if (options_.placement_seconds == 0)
    {
        status_ = BlueprintStatus::Timeout;
        return false;
    }
    if (problem.standalone_plant)
        for (auto &stream : network.streams)
            if (stream.dst_entity == network.stash_entity_id)
                stream.dst_port_idx = 2;
    const auto graph = build_rows(network, problem.module_pylons, problem.standalone_plant);
    if (graph.levels.empty())
    {
        status_ = BlueprintStatus::RoutingExhausted;
        log(LogLevel::Warning, problem.name, ": row expansion cannot layer the production network");
        return false;
    }

    const int frontage = network.total_unloaders * network.unloader_width;
    int min_width = frontage;
    for (const auto &block : graph.blocks)
        min_width = std::max(min_width, block.width);
    const double seconds = problem.complex_network ? std::max(options_.placement_seconds, 6.0)
                                                   : options_.placement_seconds;
    auto until = [](double seconds)
    {
        return Clock::now() +
               std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
    };
    auto deadline = until(seconds);
    const Clearances clearances[] = {{0, 0, 0},
                                     {1, 0, 0},
                                     {2, 0, 0},
                                     {3, 0, 0},
                                     {4, 0, 0},
                                     {2, 1, 0},
                                     {3, 1, 0},
                                     {2, 0, 1},
                                     {3, 0, 1},
                                     {4, 1, 1},
                                     {3, 0, 2},
                                     {4, 1, 2},
                                     {2, 0, 1, RowAlignment::CropsAtEdge},
                                     {3, 0, 1, RowAlignment::CropsAtEdge},
                                     {2, 1, 1, RowAlignment::CropsAtEdge},
                                     {3, 1, 1, RowAlignment::CropsAtEdge},
                                     {3, 0, 2, RowAlignment::CropsAtEdge},
                                     {3, 0, 1, RowAlignment::Left},
                                     {4, 1, 2, RowAlignment::Left},
                                     {5, 1, 2},
                                     {5, 2, 1, RowAlignment::CropsAtEdge}};
    BlueprintLayout best;
    auto score = [](const BlueprintLayout &candidate)
    {
        return std::make_tuple(candidate.bounding_width,
                               int64_t{candidate.bounding_width} * candidate.bounding_height,
                               candidate.belt_tiles());
    };
    std::map<std::string, int> counts;
    std::vector<int> instance_indices;
    for (const auto &entity : network.entities)
        instance_indices.push_back(counts[entity.type]++);
    const auto original_streams = network.streams;

    int attempts = 0, cut_rejections = 0, routed_placements = 0;
    for (int width = min_width; width <= problem.grid_w;)
    {
        std::deque<PlacementTrial> trials;
        for (const auto spacing : clearances)
            if (spacing.alignment != RowAlignment::CropsAtEdge || !problem.module_pylons.empty())
                trials.push_back({spacing, {}});
        std::set<std::tuple<int, int, RowAlignment, std::vector<int>>> tried;
        int width_attempts = 0;
        while (!trials.empty() && width_attempts < options_.max_attempts && Clock::now() < deadline)
        {
            auto trial = std::move(trials.front());
            trials.pop_front();
            const auto spacing = trial.spacing;
            const auto shelves = pack_shelves(graph, width, spacing);
            if (shelves.empty())
                continue;
            if (trial.gaps.empty())
                trial.gaps.assign(shelves.size(), spacing.vertical);
            if (!tried.emplace(spacing.horizontal, spacing.side, spacing.alignment, trial.gaps)
                     .second)
                continue;
            const int clearance_height = std::accumulate(trial.gaps.begin(), trial.gaps.end(), 0);
            const int height =
                std::accumulate(shelves.begin(), shelves.end(), clearance_height,
                                [](int sum, const Shelf &shelf) { return sum + shelf.height; });
            if (height > problem.grid_h)
                continue;

            BlueprintLayout candidate = layout;
            candidate.entities.resize(network.entities.size());
            std::vector<int> shelf_of(network.entities.size());
            int top = height;
            for (size_t row = 0; row < shelves.size(); ++row)
            {
                const auto &shelf = shelves[row];
                int x = shelf.x;
                for (const int id : shelf.blocks)
                {
                    const auto &block = graph.blocks[id];
                    for (const auto &member : block.members)
                    {
                        candidate.entities[member.entity] =
                            place_entity(network.entities[member.entity], x + member.x,
                                         top - block.height + member.y, member.rotation,
                                         instance_indices[member.entity]);
                        shelf_of[member.entity] = row;
                    }
                    x += block.width + spacing.horizontal;
                }
                top -= shelf.height + trial.gaps[row];
            }

            ++attempts;
            ++width_attempts;
            if (!enough_vertical_tracks(candidate, original_streams, width, height))
            {
                ++cut_rejections;
                continue;
            }
            network.streams = original_streams;
            fix_plant_paths(network, candidate, problem.standalone_plant);
            auto &streams = network.streams;
            const auto routing_deadline =
                std::min(deadline, Clock::now() + std::chrono::milliseconds(80));
            const auto routing = route_conveyors(candidate, streams, width, height,
                                                 routing_deadline, options_.allow_overpasses);
            if (!routing.feasible)
            {
                if (trial.repairs < 2 && spacing.vertical <= 2 && height < problem.grid_h)
                {
                    const int gap =
                        busiest_gap(candidate, streams, routing.conflicted_stream_indices, shelf_of,
                                    trial.gaps, width);
                    if (gap >= 0)
                    {
                        ++trial.gaps[gap];
                        ++trial.repairs;
                        trials.push_front(std::move(trial));
                    }
                }
                continue;
            }
            ++routed_placements;
            if (electric_pylon_ && !place_electric_pylons(candidate, network, *electric_pylon_,
                                                          width, height, {}, deadline))
                continue;

            candidate.product_name = problem.name;
            candidate.depot_length = frontage;
            if (problem.standalone_plant)
                candidate.normalize();
            else
                compact_routed_blueprint(candidate, streams, {}, Clock::time_point::min());

            if (!best.is_conveyor_feasible)
            {
                deadline = until(options_.compact_seconds);
                log(LogLevel::Debug, problem.name, ": row expansion routed attempt ", attempts,
                    " in ", width, " x ", height);
            }
            if (!best.is_conveyor_feasible || score(candidate) < score(best))
                best = std::move(candidate);
            if (options_.compact_seconds == 0 || problem.standalone_plant)
                break;
        }
        if (Clock::now() >= deadline || width == problem.grid_w || best.is_conveyor_feasible)
            break;
        // Nearby widths matter most for fitting copies along the depot. Sample wider
        // boxes more coarsely so hard instances still reach larger placements.
        const int stride = width - min_width < 6 ? 1 : (width - min_width) / 2;
        width = std::min(problem.grid_w, width + stride);
    }
    if (best.is_conveyor_feasible)
    {
        layout = std::move(best);
        return true;
    }
    status_ =
        Clock::now() >= deadline ? BlueprintStatus::Timeout : BlueprintStatus::RoutingExhausted;
    log(LogLevel::Debug, problem.name, ": ", cut_rejections, " cut rejections and ",
        routed_placements, " placements with complete belts before power checks");
    log(LogLevel::Warning, problem.name, ": row expansion found no routed layout after ", attempts,
        " placements");
    return false;
}
} // namespace aic
