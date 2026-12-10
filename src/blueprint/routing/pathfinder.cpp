#include "aic-planner/blueprint/conveyor_router.hpp"
#include "aic-planner/profiling.hpp"
#include "routing_internal.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numeric>
#include <queue>
#include <random>
#include <set>
#include <tuple>

namespace aic
{
namespace
{
// Match each port bank to neighboring machines without changing its active ports.
void normalize_port_order(const BlueprintLayout &layout, std::vector<StreamLink> &streams,
                          bool input, const std::set<std::pair<int, int>> &direct_access)
{
    std::map<std::pair<int, MaterialPhase>, std::vector<size_t>> banks;
    for (size_t index = 0; index < streams.size(); ++index)
        banks[{input ? streams[index].dst_entity : streams[index].src_entity, streams[index].phase}]
            .push_back(index);
    for (const auto &[bank, indices] : banks)
    {
        const int entity = bank.first;
        if (entity < 0 || entity >= static_cast<int>(layout.entities.size()) || indices.size() < 2)
            continue;
        if (std::any_of(indices.begin(), indices.end(),
                        [&](size_t index) {
                            return streams[index].fixed_ports || !streams[index].fixed_path.empty();
                        }))
            continue;
        std::set<int> assigned;
        for (const auto index : indices)
            assigned.insert(input ? streams[index].dst_port_idx : streams[index].src_port_idx);
        std::vector<std::pair<PlacedPort, int>> ports;
        int port_index = 0;
        for (const auto &port : layout.entities[entity].ports)
            if (port.is_input == input)
            {
                if (assigned.count(port_index))
                    ports.push_back({port, port_index});
                ++port_index;
            }
        if (ports.size() != indices.size())
            continue;
        if (std::any_of(ports.begin(), ports.end(),
                        [&](const auto &entry)
                        {
                            const auto &port = entry.first;
                            return direct_access.count({port.x + port.fx, port.y + port.fy});
                        }))
            continue;
        const bool horizontal = std::abs(ports.back().first.x - ports.front().first.x) >=
                                std::abs(ports.back().first.y - ports.front().first.y);
        std::sort(ports.begin(), ports.end(),
                  [&](const auto &a, const auto &b)
                  { return horizontal ? a.first.x < b.first.x : a.first.y < b.first.y; });
        auto order = indices;
        std::sort(order.begin(), order.end(),
                  [&](size_t a, size_t b)
                  {
                      const auto &first =
                          layout.entities[input ? streams[a].src_entity : streams[a].dst_entity];
                      const auto &second =
                          layout.entities[input ? streams[b].src_entity : streams[b].dst_entity];
                      const int x = horizontal ? first.x : first.y,
                                y = horizontal ? second.x : second.y;
                      return x == y ? a < b : x < y;
                  });
        for (size_t index = 0; index < order.size(); ++index)
        {
            auto &stream = streams[order[index]];
            (input ? stream.dst_port_idx : stream.src_port_idx) = ports[index].second;
        }
    }
}
} // namespace

bool allows_adjacent_pipe_connection(MaterialPhase phase, const std::string &source_type,
                                     const std::string &destination_type)
{
    return phase != MaterialPhase::Solid &&
           (source_type == "log_pipe_conditioner" || destination_type == "log_pipe_conditioner");
}

RoutingResult route_conveyors(BlueprintLayout &layout, std::vector<StreamLink> &streams, int grid_w,
                              int grid_h, std::chrono::steady_clock::time_point deadline,
                              bool allow_overpasses, bool allow_pipe_over_belt,
                              const std::vector<int> &priority_streams, RoutingOptions options)
{
    // -------------------------------------------------------------
    // PathFinder Negotiated Congestion Conveyor Router
    // -------------------------------------------------------------
    layout.conveyor_cells.clear();
    layout.conveyor_items.clear();
    layout.conveyor_paths.clear();
    layout.path_phases.clear();
    layout.conveyor_overpasses.clear();
    layout.pipe_overpasses.clear();
    layout.pipe_belt_crossings.clear();
    layout.is_conveyor_feasible = false;
    auto expired = [&]
    {
        using Clock = std::chrono::steady_clock;
        return deadline != Clock::time_point::max() && Clock::now() >= deadline;
    };
    if (expired() || grid_w <= 0 || grid_h <= 0)
        return {};
    const bool hybrid = options.algorithm == RoutingAlgorithm::Hybrid;
    auto *profile = hybrid ? options.profile : nullptr;
    if (profile)
        ++profile->hybrid_calls;

    std::set<std::pair<int, int>> facility_cells(layout.blocked_tiles.begin(),
                                                 layout.blocked_tiles.end());
    for (const auto &pe : layout.entities)
    {
        for (int dy = 0; dy < pe.height; ++dy)
        {
            for (int dx = 0; dx < pe.width; ++dx)
            {
                facility_cells.insert({pe.x + dx, pe.y + dy});
            }
        }
    }
    std::set<std::pair<int, int>> depot_cells;
    for (const auto &piece : layout.depot_bus)
        for (int dy = 0; dy < piece.height; ++dy)
            for (int dx = 0; dx < piece.width; ++dx)
                depot_cells.emplace(piece.x + dx, piece.y + dy);

    auto get_dir_mask = [](int dx, int dy) -> int
    {
        if (dy == 1)
            return CONV_NORTH;
        if (dy == -1)
            return CONV_SOUTH;
        if (dx == 1)
            return CONV_EAST;
        if (dx == -1)
            return CONV_WEST;
        return 0;
    };

    auto get_dir_from_delta = [](int dx, int dy) -> int
    {
        if (dy == 1)
            return 0; // North
        if (dy == -1)
            return 1; // South
        if (dx == 1)
            return 2; // East
        if (dx == -1)
            return 3; // West
        return -1;
    };

    struct StreamEndpoints
    {
        PlacedPort src_port;
        PlacedPort dst_port;
        std::pair<int, int> start_pt;
        std::pair<int, int> target_pt;
        int dir_from_src_port;
        int dir_to_dst_port;
        bool valid;
        bool adjacent;
    };

    std::vector<StreamEndpoints> stream_endpoints(streams.size());
    std::set<std::pair<int, int>> all_port_access_cells;

    std::set<std::pair<int, int>> direct_access;
    if (allow_pipe_over_belt)
    {
        const auto access = [&](int id, int index, bool input) -> std::optional<std::pair<int, int>>
        {
            if (id < 0 || id >= static_cast<int>(layout.entities.size()))
                return std::nullopt;
            for (const auto &port : layout.entities[id].ports)
                if (port.is_input == input && index-- == 0)
                    return std::make_pair(port.x + port.fx, port.y + port.fy);
            return std::nullopt;
        };
        for (const auto &stream : streams)
        {
            const auto source = access(stream.src_entity, stream.src_port_idx, false);
            if (source && source == access(stream.dst_entity, stream.dst_port_idx, true))
                direct_access.insert(*source);
        }
    }
    normalize_port_order(layout, streams, false, direct_access);
    normalize_port_order(layout, streams, true, direct_access);

    for (size_t s_idx = 0; s_idx < streams.size(); ++s_idx)
    {
        const auto &s = streams[s_idx];
        if (s.src_entity < 0 || s.dst_entity < 0 ||
            s.src_entity >= static_cast<int>(layout.entities.size()) ||
            s.dst_entity >= static_cast<int>(layout.entities.size()))
        {
            stream_endpoints[s_idx].valid = false;
            continue;
        }

        const auto &pe_src = layout.entities[s.src_entity];
        std::vector<PlacedPort> src_outputs;
        for (const auto &p : pe_src.ports)
        {
            if (!p.is_input)
                src_outputs.push_back(p);
        }
        if (s.src_port_idx < 0 || s.src_port_idx >= static_cast<int>(src_outputs.size()))
        {
            stream_endpoints[s_idx].valid = false;
            continue;
        }
        const auto &src_port = src_outputs[s.src_port_idx];

        const auto &pe_dst = layout.entities[s.dst_entity];
        std::vector<PlacedPort> dst_inputs;
        for (const auto &p : pe_dst.ports)
        {
            if (p.is_input)
                dst_inputs.push_back(p);
        }
        if (s.dst_port_idx < 0 || s.dst_port_idx >= static_cast<int>(dst_inputs.size()))
        {
            stream_endpoints[s_idx].valid = false;
            continue;
        }
        const auto &dst_port = dst_inputs[s.dst_port_idx];
        const auto medium =
            s.phase == MaterialPhase::Solid ? TransportMedium::Solid : TransportMedium::Pipe;
        if (src_port.type != medium || dst_port.type != medium)
            continue;

        int src_ax = src_port.x + src_port.fx;
        int src_ay = src_port.y + src_port.fy;
        int dst_ax = dst_port.x + dst_port.fx;
        int dst_ay = dst_port.y + dst_port.fy;

        if (src_ax < 0 || src_ay < 0 || src_ax >= grid_w || src_ay >= grid_h || dst_ax < 0 ||
            dst_ay < 0 || dst_ax >= grid_w || dst_ay >= grid_h)
        {
            stream_endpoints[s_idx].valid = false;
            continue;
        }

        int d_from_src = get_dir_from_delta(src_port.fx, src_port.fy);
        int d_to_dst = get_dir_from_delta(-dst_port.fx, -dst_port.fy);

        const bool adjacent = s.fixed_path.empty() &&
                              allows_adjacent_pipe_connection(s.phase, pe_src.type, pe_dst.type) &&
                              src_ax == dst_port.x && src_ay == dst_port.y &&
                              dst_ax == src_port.x && dst_ay == src_port.y;
        stream_endpoints[s_idx] = {
            src_port, dst_port, {src_ax, src_ay}, {dst_ax, dst_ay}, d_from_src,
            d_to_dst, true,     adjacent};
        if (!adjacent)
        {
            all_port_access_cells.insert({src_ax, src_ay});
            all_port_access_cells.insert({dst_ax, dst_ay});
        }
    }

    struct PathNode
    {
        int x, y, layer; // 0: Ground, 1: Overpass Bridge
    };

    struct OccSegment
    {
        int stream_idx;
        int dir_in;
        int dir_out;
        bool is_straight;
    };

    const int W = grid_w;
    const int H = grid_h;
    if (hybrid && std::all_of(stream_endpoints.begin(), stream_endpoints.end(),
                              [](const auto &ep) { return ep.valid; }))
    {
        std::vector<char> open(W * H, 1);
        const auto mark = [&](const auto &cells, bool available)
        {
            for (const auto &[x, y] : cells)
                if (x >= 0 && x < W && y >= 0 && y < H)
                    open[y * W + x] = available;
        };
        mark(facility_cells, false);
        if (std::all_of(streams.begin(), streams.end(),
                        [](const auto &stream) { return stream.phase == MaterialPhase::Solid; }))
            mark(depot_cells, false);
        std::vector<std::pair<routing::Cell, routing::Cell>> endpoints;
        for (const auto &ep : stream_endpoints)
            endpoints.push_back({{ep.src_port.x, ep.src_port.y}, {ep.dst_port.x, ep.dst_port.y}});
        for (const auto &entity : layout.entities)
            for (const auto &port : entity.ports)
                if (port.x >= 0 && port.x < W && port.y >= 0 && port.y < H)
                    open[port.y * W + port.x] = true;
        auto conflicts = routing::overloaded_cut(W, H, open, endpoints);
        if (!conflicts.empty())
        {
            if (profile)
                ++profile->cut_rejections;
            return {false, conflicts, {conflicts}};
        }
    }
    const bool dense_mixed_routes = allow_pipe_over_belt && streams.size() >= 40;
    // cell_occ[W][H][2]: layer 0 = Ground, layer 1 = Bridge
    std::vector<std::vector<std::vector<std::vector<OccSegment>>>> cell_occ(
        W, std::vector<std::vector<std::vector<OccSegment>>>(
               H, std::vector<std::vector<OccSegment>>(2)));
    std::vector<std::vector<int>> cell_history_penalty(W, std::vector<int>(H, 0));
    const auto bridge_compatible = [&](int lower, int upper, int x, int y)
    {
        const bool bottom_belt = streams[lower].phase == MaterialPhase::Solid;
        const bool top_belt = streams[upper].phase == MaterialPhase::Solid;
        return bottom_belt == top_belt || (allow_pipe_over_belt && bottom_belt && !top_belt &&
                                           !all_port_access_cells.count({x, y}));
    };

    const auto incompatible_crossing =
        [&](const OccSegment &below, const OccSegment &above, int x, int y)
    {
        return !below.is_straight || !above.is_straight ||
               (below.dir_in < 2) == (above.dir_in < 2) ||
               !bridge_compatible(below.stream_idx, above.stream_idx, x, y);
    };
    auto is_conflicted = [&](int x, int y) -> bool
    {
        const auto &occ0 = cell_occ[x][y][0];
        const auto &occ1 = cell_occ[x][y][1];
        if (occ0.size() > 1 || occ1.size() > 1)
            return true;
        if (occ0.empty() || occ1.empty())
            return false;
        return incompatible_crossing(occ0.front(), occ1.front(), x, y);
    };

    std::vector<std::vector<PathNode>> stream_paths(streams.size());

    const auto visit_segments = [&](int s_idx, const std::vector<PathNode> &path, auto visit)
    {
        if (path.empty())
            return;
        int m = static_cast<int>(path.size()) - 1;
        int d_from_src = stream_endpoints[s_idx].dir_from_src_port;
        int d_to_dst = stream_endpoints[s_idx].dir_to_dst_port;

        for (int k = 0; k <= m; ++k)
        {
            int d_in =
                (k == 0) ? d_from_src
                         : get_dir_from_delta(path[k].x - path[k - 1].x, path[k].y - path[k - 1].y);
            int d_out =
                (k == m) ? d_to_dst
                         : get_dir_from_delta(path[k + 1].x - path[k].x, path[k + 1].y - path[k].y);
            visit(path[k], OccSegment{s_idx, d_in, d_out, d_in == d_out});
        }
    };

    auto add_path_to_occ = [&](int s_idx)
    {
        visit_segments(s_idx, stream_paths[s_idx],
                       [&](const PathNode &node, OccSegment segment)
                       { cell_occ[node.x][node.y][node.layer].push_back(segment); });
    };

    auto remove_path_from_occ = [&](int s_idx)
    {
        const auto &path = stream_paths[s_idx];
        for (const auto &node : path)
        {
            auto &occ = cell_occ[node.x][node.y][node.layer];
            occ.erase(std::remove_if(occ.begin(), occ.end(),
                                     [&](const OccSegment &seg)
                                     { return seg.stream_idx == s_idx; }),
                      occ.end());
        }
    };

    std::map<std::pair<int, int>, int> reserved_paths;
    for (size_t index = 0; index < streams.size(); ++index)
        for (const auto &cell : streams[index].fixed_path)
            if (!reserved_paths.emplace(cell, index).second)
                return {false, {static_cast<int>(index)}, {}};
    auto blocked = [&](int x, int y, int stream, bool elevated = false)
    {
        const auto found = reserved_paths.find({x, y});
        const auto &endpoints = stream_endpoints[stream];
        const std::pair<int, int> cell{x, y};
        return facility_cells.count(cell) ||
               (streams[stream].phase == MaterialPhase::Solid && depot_cells.count(cell)) ||
               (found != reserved_paths.end() && found->second != stream) ||
               ((!allow_overpasses || (allow_pipe_over_belt && !elevated)) &&
                cell != endpoints.start_pt && cell != endpoints.target_pt &&
                all_port_access_cells.count(cell));
    };

    std::vector<int> blocked_streams;
    for (size_t index = 0; index < stream_endpoints.size(); ++index)
    {
        const auto &endpoint = stream_endpoints[index];
        if (!endpoint.valid ||
            (!endpoint.adjacent &&
             (blocked(endpoint.start_pt.first, endpoint.start_pt.second, index) ||
              blocked(endpoint.target_pt.first, endpoint.target_pt.second, index))))
            blocked_streams.push_back(index);
    }
    if (!blocked_streams.empty())
        return {false, std::move(blocked_streams), {}};

    struct Parent
    {
        int x, y, layer, dir;
    };
    constexpr int ground_step_cost = 10;
    constexpr int bridge_step_cost = 30;
    constexpr int unreachable = 1'000'000'000;
    // Contiguous storage indexed by tile, then layer and incoming direction.
    std::vector<std::array<int, 8>> dist(W * H);
    std::vector<std::array<Parent, 8>> parent(W * H);

    auto route_stream = [&](int s_idx, double p_k,
                            routing::Clock::time_point slice =
                                routing::Clock::time_point::max()) -> bool
    {
        const auto &ep = stream_endpoints[s_idx];
        const auto search_deadline = std::min(deadline, slice);
        if (!ep.valid)
            return false;
        if (ep.adjacent)
            return true;

        std::pair<int, int> start_pt = ep.start_pt;
        std::pair<int, int> target_pt = ep.target_pt;
        int d_from_src = ep.dir_from_src_port;
        int d_to_dst = ep.dir_to_dst_port;
        if (!streams[s_idx].fixed_path.empty())
        {
            const auto &fixed = streams[s_idx].fixed_path;
            if (fixed.front() != start_pt || fixed.back() != target_pt)
                return false;
            for (size_t index = 0; index < fixed.size(); ++index)
            {
                const auto [x, y] = fixed[index];
                if (x < 0 || y < 0 || x >= grid_w || y >= grid_h || blocked(x, y, s_idx))
                    return false;
                if (index > 0 &&
                    std::abs(x - fixed[index - 1].first) + std::abs(y - fixed[index - 1].second) !=
                        1)
                    return false;
            }
            stream_paths[s_idx].clear();
            for (const auto &[x, y] : fixed)
                stream_paths[s_idx].push_back({x, y, 0});
            add_path_to_occ(s_idx);
            return true;
        }

        if (start_pt == target_pt)
        {
            stream_paths[s_idx] = {{start_pt.first, start_pt.second, 0}};
            add_path_to_occ(s_idx);
            return true;
        }

        const auto ground_crossing_cost = [&](int x, int y, int incoming, int outgoing)
        {
            const auto &above = cell_occ[x][y][1];
            if (!dense_mixed_routes || above.empty())
                return 0;
            const auto &segment = above.front();
            if (above.size() == 1 && incoming == outgoing && segment.is_straight &&
                (incoming < 2) != (segment.dir_in < 2) &&
                bridge_compatible(s_idx, segment.stream_idx, x, y))
                return 0;
            return static_cast<int>((1000.0 + 50.0 * cell_history_penalty[x][y]) * p_k);
        };

        // Every transition advances one tile and costs at least 10.
        auto lower_bound = [&](int x, int y) {
            return ground_step_cost *
                   (std::abs(x - target_pt.first) + std::abs(y - target_pt.second));
        };
        struct QNode
        {
            int cost;
            int estimate;
            int x, y, layer, dir;
            bool operator>(const QNode &other) const
            {
                return estimate == other.estimate ? cost < other.cost : estimate > other.estimate;
            }
        };

        for (auto &tile : dist)
            tile.fill(unreachable);

        std::priority_queue<QNode, std::vector<QNode>, std::greater<QNode>> pq;

        dist[start_pt.first * H + start_pt.second][d_from_src] = 0;
        pq.push({0, lower_bound(start_pt.first, start_pt.second), start_pt.first, start_pt.second,
                 0, d_from_src});

        const int dxy[4][2] = {{0, 1}, {0, -1}, {1, 0}, {-1, 0}}; // 0: N, 1: S, 2: E, 3: W

        int best_target_cost = unreachable;
        int best_target_dir = -1;

        while (!pq.empty())
        {
            if (search_deadline != routing::Clock::time_point::max() &&
                routing::Clock::now() >= search_deadline)
                return false;
            auto [c, estimate, x, y, layer, dir] = pq.top();
            pq.pop();

            if (c > dist[x * H + y][layer * 4 + dir])
                continue;
            if (estimate >= best_target_cost)
                break;

            // Docking at target: must be on Ground (layer 0)
            if (x == target_pt.first && y == target_pt.second && layer == 0)
            {
                int turn_p = (dir != d_to_dst) ? 20 : 0;
                int total_c = c + turn_p + ground_crossing_cost(x, y, dir, d_to_dst);
                if (total_c < best_target_cost)
                {
                    best_target_cost = total_c;
                    best_target_dir = dir;
                }
                continue;
            }

            if (layer == 0)
            {
                // 1. Move on Ground (Layer 0)
                for (int next_d = 0; next_d < 4; ++next_d)
                {
                    if (next_d == (dir ^ 1))
                        continue; // Cannot 180 reverse

                    int nx = x + dxy[next_d][0];
                    int ny = y + dxy[next_d][1];

                    if (nx < 0 || nx >= W || ny < 0 || ny >= H)
                        continue;
                    if (blocked(nx, ny, s_idx))
                        continue;

                    int turn_cost = (next_d != dir) ? 15 : 0;
                    int h_cost = cell_history_penalty[nx][ny];

                    int occ_cost = 0;
                    const auto &occ0 = cell_occ[nx][ny][0];
                    if (!occ0.empty())
                    {
                        occ_cost = static_cast<int>((1000.0 + 50.0 * h_cost) * p_k);
                    }
                    if (all_port_access_cells.count({nx, ny}) &&
                        std::pair<int, int>{nx, ny} != target_pt)
                    {
                        occ_cost += 500;
                    }

                    int nc = c + ground_step_cost + turn_cost + h_cost + occ_cost +
                             ground_crossing_cost(x, y, dir, next_d);
                    if (nc < dist[nx * H + ny][next_d])
                    {
                        dist[nx * H + ny][next_d] = nc;
                        parent[nx * H + ny][next_d] = {x, y, layer, dir};
                        pq.push({nc, nc + lower_bound(nx, ny), nx, ny, 0, next_d});
                    }
                }

                // 2. Ramp Up to Overpass Bridge (Layer 1)
                // Must continue straight ahead in current direction 'dir'
                if (allow_overpasses)
                {
                    int nx = x + dxy[dir][0];
                    int ny = y + dxy[dir][1];

                    if (nx >= 0 && nx < W && ny >= 0 && ny < H && !blocked(nx, ny, s_idx, true) &&
                        std::pair<int, int>{nx, ny} != target_pt)
                    {
                        int h_cost = cell_history_penalty[nx][ny];
                        int occ_cost = 0;
                        const auto &occ1 = cell_occ[nx][ny][1];
                        if (!occ1.empty())
                        {
                            occ_cost = static_cast<int>((1500.0 + 50.0 * h_cost) * p_k);
                        }
                        else
                        {
                            const auto &occ0 = cell_occ[nx][ny][0];
                            if (!occ0.empty())
                            {
                                bool is_v = (dir == 0 || dir == 1);
                                bool other_v = (occ0[0].dir_in == 0 || occ0[0].dir_in == 1);
                                if (occ0[0].is_straight && (is_v != other_v) &&
                                    bridge_compatible(occ0[0].stream_idx, s_idx, nx, ny))
                                {
                                    occ_cost = 0; // Valid perpendicular bridge over Layer 0!
                                }
                                else
                                {
                                    occ_cost = static_cast<int>((1000.0 + 50.0 * h_cost) * p_k);
                                }
                            }
                        }

                        int nc = c + bridge_step_cost + h_cost + occ_cost +
                                 ground_crossing_cost(x, y, dir, dir);
                        if (nc < dist[nx * H + ny][4 + dir])
                        {
                            dist[nx * H + ny][4 + dir] = nc;
                            parent[nx * H + ny][4 + dir] = {x, y, layer, dir};
                            pq.push({nc, nc + lower_bound(nx, ny), nx, ny, 1, dir});
                        }
                    }
                }
            }
            else // layer == 1 (Currently on Overpass Bridge)
            {
                // Physical rule: Bridges CANNOT turn! Must continue straight ahead in direction
                // 'dir'.
                int nx = x + dxy[dir][0];
                int ny = y + dxy[dir][1];

                if (nx >= 0 && nx < W && ny >= 0 && ny < H && !blocked(nx, ny, s_idx, true))
                {
                    int h_cost = cell_history_penalty[nx][ny];

                    // Choice A: Ramp Down to Ground (Layer 0)
                    if (!blocked(nx, ny, s_idx))
                    {
                        int occ_cost = 0;
                        const auto &occ0 = cell_occ[nx][ny][0];
                        if (!occ0.empty())
                        {
                            occ_cost = static_cast<int>((1000.0 + 50.0 * h_cost) * p_k);
                        }
                        if (all_port_access_cells.count({nx, ny}) &&
                            std::pair<int, int>{nx, ny} != target_pt)
                        {
                            occ_cost += 500;
                        }

                        int nc = c + ground_step_cost + h_cost + occ_cost;
                        if (nc < dist[nx * H + ny][dir])
                        {
                            dist[nx * H + ny][dir] = nc;
                            parent[nx * H + ny][dir] = {x, y, layer, dir};
                            pq.push({nc, nc + lower_bound(nx, ny), nx, ny, 0, dir});
                        }
                    }

                    // Choice B: Continue on Bridge (Layer 1) over another parallel belt
                    if (std::pair<int, int>{nx, ny} != target_pt)
                    {
                        int occ_cost = 0;
                        const auto &occ1 = cell_occ[nx][ny][1];
                        if (!occ1.empty())
                        {
                            occ_cost = static_cast<int>((1500.0 + 50.0 * h_cost) * p_k);
                        }
                        else
                        {
                            const auto &occ0 = cell_occ[nx][ny][0];
                            if (!occ0.empty())
                            {
                                bool is_v = (dir == 0 || dir == 1);
                                bool other_v = (occ0[0].dir_in == 0 || occ0[0].dir_in == 1);
                                if (occ0[0].is_straight && (is_v != other_v) &&
                                    bridge_compatible(occ0[0].stream_idx, s_idx, nx, ny))
                                {
                                    occ_cost = 0;
                                }
                                else
                                {
                                    occ_cost = static_cast<int>((1000.0 + 50.0 * h_cost) * p_k);
                                }
                            }
                        }

                        int nc = c + bridge_step_cost + h_cost + occ_cost;
                        if (nc < dist[nx * H + ny][4 + dir])
                        {
                            dist[nx * H + ny][4 + dir] = nc;
                            parent[nx * H + ny][4 + dir] = {x, y, layer, dir};
                            pq.push({nc, nc + lower_bound(nx, ny), nx, ny, 1, dir});
                        }
                    }
                }
            }
        }

        if (best_target_dir == -1)
        {
            return false;
        }

        std::vector<PathNode> path;
        int cx = target_pt.first;
        int cy = target_pt.second;
        int clayer = 0;
        int cdir = best_target_dir;

        while (true)
        {
            path.push_back({cx, cy, clayer});
            if (cx == start_pt.first && cy == start_pt.second && clayer == 0 && cdir == d_from_src)
            {
                break;
            }
            Parent p = parent[cx * H + cy][clayer * 4 + cdir];
            cx = p.x;
            cy = p.y;
            clayer = p.layer;
            cdir = p.dir;
        }
        std::reverse(path.begin(), path.end());
        stream_paths[s_idx] = path;
        add_path_to_occ(s_idx);
        return true;
    };

    const auto route_pattern = [&](int s_idx)
    {
        const auto &ep = stream_endpoints[s_idx];
        if (ep.adjacent || !streams[s_idx].fixed_path.empty())
            return false;
        for (const auto &cells : routing::ground_patterns(ep.start_pt, ep.target_pt))
        {
            if (std::any_of(cells.begin(), cells.end(),
                            [&](const auto &cell)
                            {
                                const auto [x, y] = cell;
                                return blocked(x, y, s_idx) || !cell_occ[x][y][0].empty() ||
                                       !cell_occ[x][y][1].empty() ||
                                       (cell != ep.start_pt && cell != ep.target_pt &&
                                        all_port_access_cells.count(cell));
                            }))
                continue;
            int direction = ep.dir_from_src_port;
            bool reverses = false;
            for (size_t i = 1; i < cells.size(); ++i)
            {
                const int next = get_dir_from_delta(cells[i].first - cells[i - 1].first,
                                                    cells[i].second - cells[i - 1].second);
                reverses |= next == (direction ^ 1);
                direction = next;
            }
            if (reverses || ep.dir_to_dst_port == (direction ^ 1))
                continue;
            for (const auto &[x, y] : cells)
                stream_paths[s_idx].push_back({x, y, 0});
            add_path_to_occ(s_idx);
            if (profile)
                ++profile->pattern_routes;
            return true;
        }
        return false;
    };

    const auto joint_repair = [&](const std::vector<int> &conflicts,
                                  const std::set<routing::Cell> &conflict_cells, int margin)
    {
        using namespace std::chrono;
        const auto until = std::min(deadline, routing::Clock::now() + milliseconds(35));
        if (conflicts.size() > 8 || conflict_cells.empty() ||
            until - routing::Clock::now() < milliseconds(3))
            return false;

        int left = W, right = 0, bottom = H, top = 0;
        for (const auto &[x, y] : conflict_cells)
        {
            left = std::min(left, x);
            right = std::max(right, x);
            bottom = std::min(bottom, y);
            top = std::max(top, y);
        }
        std::vector<int> repair;
        std::vector<std::pair<int, int>> nearby;
        for (size_t s = 0; s < streams.size(); ++s)
        {
            if (!streams[s].fixed_path.empty() || stream_endpoints[s].adjacent)
                continue;
            if (std::binary_search(conflicts.begin(), conflicts.end(), static_cast<int>(s)))
            {
                repair.push_back(static_cast<int>(s));
                continue;
            }
            const auto touches =
                std::count_if(stream_paths[s].begin(), stream_paths[s].end(),
                              [&](const auto &node)
                              {
                                  return node.x >= left - margin && node.x <= right + margin &&
                                         node.y >= bottom - margin && node.y <= top + margin;
                              });
            if (touches > 0)
                nearby.emplace_back(-touches, static_cast<int>(s));
        }
        if (repair.empty())
            return false;
        std::sort(nearby.begin(), nearby.end());
        for (size_t i = 0; i < std::min<size_t>(nearby.size(), 10 - repair.size()); ++i)
            repair.push_back(nearby[i].second);
        if (profile)
            ++profile->joint_repairs;

        std::vector<std::vector<PathNode>> original;
        for (const int s : repair)
        {
            remove_path_from_occ(s);
            original.push_back(std::move(stream_paths[s]));
            stream_paths[s].clear();
        }
        const auto legal = [&](int s)
        {
            const auto &path = stream_paths[s];
            return !path.empty() &&
                   std::none_of(path.begin(), path.end(),
                                [&](const auto &node) { return is_conflicted(node.x, node.y); });
        };
        const auto generation_end =
            std::min(until - milliseconds(2), routing::Clock::now() + milliseconds(20));
        using Paths = std::vector<std::vector<PathNode>>;
        std::vector<Paths> alternatives(repair.size());
        for (size_t i = 0; i < repair.size(); ++i)
        {
            const int s = repair[i];
            auto &choices = alternatives[i];
            const auto collect = [&]
            {
                const auto &path = stream_paths[s];
                if (legal(s) &&
                    std::none_of(choices.begin(), choices.end(),
                                 [&](const auto &candidate)
                                 {
                                     return candidate.size() == path.size() &&
                                            std::equal(candidate.begin(), candidate.end(),
                                                       path.begin(),
                                                       [](const auto &a, const auto &b) {
                                                           return a.x == b.x && a.y == b.y &&
                                                                  a.layer == b.layer;
                                                       });
                                 }))
                    choices.push_back(path);
            };
            stream_paths[s] = original[i];
            add_path_to_occ(s);
            collect();
            remove_path_from_occ(s);
            stream_paths[s].clear();
            const auto history = cell_history_penalty;
            for (int attempt = 0; attempt < 5 && routing::Clock::now() < generation_end; ++attempt)
            {
                if (!route_stream(s, 15, generation_end))
                    break;
                collect();
                for (const auto &node : stream_paths[s])
                    cell_history_penalty[node.x][node.y] += 60;
                remove_path_from_occ(s);
                stream_paths[s].clear();
            }
            cell_history_penalty = history;
        }

        bool success = false;
        if (routing::Clock::now() < until &&
            std::none_of(alternatives.begin(), alternatives.end(),
                         [](const auto &paths) { return paths.empty(); }))
        {
            struct Use
            {
                int choice, layer;
                OccSegment segment;
            };
            std::map<routing::Cell, std::vector<Use>> by_tile;
            std::vector<std::vector<int>> costs(repair.size());
            int choice = 0;
            for (size_t i = 0; i < repair.size(); ++i)
                for (const auto &path : alternatives[i])
                {
                    int cost = 10 * static_cast<int>(path.size());
                    visit_segments(
                        repair[i], path,
                        [&](const PathNode &node, OccSegment segment)
                        {
                            by_tile[{node.x, node.y}].push_back({choice, node.layer, segment});
                            cost += 2 * !segment.is_straight + 4 * (node.layer == 1);
                        });
                    costs[i].push_back(cost);
                    ++choice;
                }
            std::set<std::pair<int, int>> incompatible;
            for (const auto &[cell, uses] : by_tile)
                for (size_t a = 0; a < uses.size(); ++a)
                    for (size_t b = a + 1; b < uses.size(); ++b)
                    {
                        const auto &first = uses[a], &second = uses[b];
                        if (first.segment.stream_idx == second.segment.stream_idx)
                            continue;
                        const auto &below = first.layer == 0 ? first : second;
                        const auto &above = first.layer == 0 ? second : first;
                        if (first.layer == second.layer ||
                            incompatible_crossing(below.segment, above.segment, cell.first,
                                                  cell.second))
                            incompatible.emplace(first.choice, second.choice);
                    }
            const std::vector<std::pair<int, int>> exclusions(incompatible.begin(),
                                                              incompatible.end());
            if (const auto selected = routing::select_joint_paths(costs, exclusions, until))
            {
                for (size_t i = 0; i < repair.size(); ++i)
                {
                    stream_paths[repair[i]] = std::move(alternatives[i][(*selected)[i]]);
                    add_path_to_occ(repair[i]);
                }
                success = std::all_of(repair.begin(), repair.end(), legal) &&
                          std::none_of(conflict_cells.begin(), conflict_cells.end(),
                                       [&](const auto &cell)
                                       { return is_conflicted(cell.first, cell.second); });
                for (size_t s = 0; success && s < streams.size(); ++s)
                    success = stream_endpoints[s].adjacent || !stream_paths[s].empty();
            }
        }
        if (!success)
            for (size_t i = 0; i < repair.size(); ++i)
            {
                const int s = repair[i];
                remove_path_from_occ(s);
                stream_paths[s] = std::move(original[i]);
                add_path_to_occ(s);
            }
        else if (profile)
            ++profile->joint_successes;
        return success;
    };

    // Initial routing pass with soft congestion (p_0 = 1.0)
    double p_k = 1.0;
    std::vector<int> order(streams.size());
    std::iota(order.begin(), order.end(), 0);
    if (!priority_streams.empty())
    {
        const std::set<int> priority(priority_streams.begin(), priority_streams.end());
        const auto rank = [&](int id)
        { return std::make_tuple(streams[id].phase != MaterialPhase::Solid, !priority.count(id)); };
        std::stable_sort(order.begin(), order.end(),
                         [&](int a, int b) { return rank(a) < rank(b); });
    }
    for (const int s_idx : order)
    {
        if (expired())
            return {};
        if (!hybrid || !route_pattern(s_idx))
            route_stream(s_idx, p_k);
    }

    bool pf_feasible = false;
    std::vector<int> conflicted_stream_indices;
    std::set<std::pair<int, int>> final_conflicted_cells;
    std::vector<std::vector<PathNode>> best_paths;
    std::vector<int> best_conflicts;
    std::set<std::pair<int, int>> best_conflicted_cells;

    const int max_pf_iters = allow_overpasses && !dense_mixed_routes ? 12 : 24;
    for (int iter = 0; iter <= max_pf_iters; ++iter)
    {
        if (expired())
            return {};
        std::set<std::pair<int, int>> conflicted_cells;
        std::vector<int> cur_conflicted_streams;

        for (int y = 0; y < H; ++y)
        {
            for (int x = 0; x < W; ++x)
            {
                if (is_conflicted(x, y))
                {
                    conflicted_cells.insert({x, y});
                    for (const auto &occ : cell_occ[x][y][0])
                        cur_conflicted_streams.push_back(occ.stream_idx);
                    for (const auto &occ : cell_occ[x][y][1])
                        cur_conflicted_streams.push_back(occ.stream_idx);
                }
            }
        }

        for (size_t index = 0; index < stream_paths.size(); ++index)
            if (stream_paths[index].empty() && !stream_endpoints[index].adjacent)
                cur_conflicted_streams.push_back(static_cast<int>(index));

        if (cur_conflicted_streams.empty())
        {
            pf_feasible = true;
            break;
        }

        std::sort(cur_conflicted_streams.begin(), cur_conflicted_streams.end());
        cur_conflicted_streams.erase(
            std::unique(cur_conflicted_streams.begin(), cur_conflicted_streams.end()),
            cur_conflicted_streams.end());

        conflicted_stream_indices = cur_conflicted_streams;
        final_conflicted_cells = conflicted_cells;
        if (hybrid && (iter == 3 || iter == 7) &&
            joint_repair(cur_conflicted_streams, conflicted_cells, iter == 3 ? 1 : 3))
        {
            pf_feasible = true;
            conflicted_stream_indices.clear();
            final_conflicted_cells.clear();
            break;
        }
        if (allow_pipe_over_belt && cur_conflicted_streams.size() <= 12 &&
            (best_paths.empty() ||
             std::make_pair(cur_conflicted_streams.size(), conflicted_cells.size()) <
                 std::make_pair(best_conflicts.size(), best_conflicted_cells.size())))
        {
            best_paths = stream_paths;
            best_conflicts = cur_conflicted_streams;
            best_conflicted_cells = conflicted_cells;
        }
        if (iter == max_pf_iters)
            break;

        // Increase historical penalty on conflicted cells
        for (const auto &[cx, cy] : conflicted_cells)
        {
            cell_history_penalty[cx][cy] += 35;
        }

        // Exponential VPR schedule for present congestion: p_{k+1} = min(25.0, 1.3 * p_k)
        p_k = std::min(25.0, p_k * 1.3);

        // Slack-based rip-up sorting (Recommendation 4):
        // On even iterations: sort ascending by slack (critical tight streams claim lane first).
        // On odd iterations: random shuffle to break cyclic locks.
        if (iter % 2 == 0)
        {
            std::sort(cur_conflicted_streams.begin(), cur_conflicted_streams.end(),
                      [&](int a, int b)
                      {
                          int dist_a = std::abs(stream_endpoints[a].start_pt.first -
                                                stream_endpoints[a].target_pt.first) +
                                       std::abs(stream_endpoints[a].start_pt.second -
                                                stream_endpoints[a].target_pt.second);
                          int dist_b = std::abs(stream_endpoints[b].start_pt.first -
                                                stream_endpoints[b].target_pt.first) +
                                       std::abs(stream_endpoints[b].start_pt.second -
                                                stream_endpoints[b].target_pt.second);
                          int slack_a = static_cast<int>(stream_paths[a].size()) - dist_a;
                          int slack_b = static_cast<int>(stream_paths[b].size()) - dist_b;
                          return slack_a < slack_b;
                      });
        }
        else
        {
            std::mt19937 rng(42 + iter);
            std::shuffle(cur_conflicted_streams.begin(), cur_conflicted_streams.end(), rng);
        }

        if (!dense_mixed_routes)
            for (int s_idx : cur_conflicted_streams)
                remove_path_from_occ(s_idx);

        // Immediately reroute each conflicted stream one by one
        for (int s_idx : cur_conflicted_streams)
        {
            if (expired())
                return {};
            // Keep the other congested routes visible while repairing dense mixed networks.
            if (dense_mixed_routes)
                remove_path_from_occ(s_idx);
            if (!route_stream(s_idx, p_k))
                stream_paths[s_idx].clear();
        }
    }

    if (!pf_feasible && !best_paths.empty() && !expired())
    {
        for (size_t i = 0; i < stream_paths.size(); ++i)
            remove_path_from_occ(i);
        stream_paths = std::move(best_paths);
        for (size_t i = 0; i < stream_paths.size(); ++i)
            add_path_to_occ(i);
        conflicted_stream_indices = std::move(best_conflicts);
        final_conflicted_cells = std::move(best_conflicted_cells);

        // Keep the clean routes fixed and try different orders for the small residue.
        auto repair_order = conflicted_stream_indices;
        if (repair_order.size() <= 4)
        {
            auto focus = final_conflicted_cells;
            for (const int index : repair_order)
            {
                focus.insert(stream_endpoints[index].start_pt);
                focus.insert(stream_endpoints[index].target_pt);
            }
            std::vector<std::pair<int, int>> nearby;
            for (size_t index = 0; index < stream_paths.size(); ++index)
                if (!std::binary_search(conflicted_stream_indices.begin(),
                                        conflicted_stream_indices.end(), index) &&
                    streams[index].fixed_path.empty())
                {
                    int count = 0;
                    for (const auto &node : stream_paths[index])
                        for (const auto &[x, y] : focus)
                            count += std::abs(node.x - x) + std::abs(node.y - y) <= 2;
                    if (count > 0)
                        nearby.emplace_back(-count, static_cast<int>(index));
                }
            std::sort(nearby.begin(), nearby.end());
            for (size_t i = 0; i < std::min<size_t>(4, nearby.size()); ++i)
                repair_order.push_back(nearby[i].second);
        }
        std::stable_sort(repair_order.begin(), repair_order.end(),
                         [&](int a, int b)
                         { return stream_paths[a].size() > stream_paths[b].size(); });
        std::map<int, std::vector<PathNode>> original;
        for (const int index : repair_order)
            original.emplace(index, stream_paths[index]);
        const auto clear = [&]
        {
            for (const int index : repair_order)
            {
                remove_path_from_occ(index);
                stream_paths[index].clear();
            }
        };
        const auto clear_path = [&](int index)
        {
            return std::none_of(stream_paths[index].begin(), stream_paths[index].end(),
                                [&](const auto &node) { return is_conflicted(node.x, node.y); });
        };
        constexpr double repair_penalty = 2000.0;
        for (size_t attempt = 0; attempt < std::min<size_t>(6, repair_order.size()) && !expired();
             ++attempt)
        {
            clear();
            pf_feasible =
                std::all_of(repair_order.begin(), repair_order.end(),
                            [&](int index)
                            { return route_stream(index, repair_penalty) && clear_path(index); });
            if (pf_feasible)
            {
                conflicted_stream_indices.clear();
                final_conflicted_cells.clear();
                break;
            }
            std::rotate(repair_order.begin(), repair_order.begin() + 1, repair_order.end());
        }
        if (!pf_feasible && conflicted_stream_indices.size() <= 6 && !expired())
        {
            // Generate routes independently, then search for a compatible combination.
            clear();
            const auto until = std::min(deadline, std::chrono::steady_clock::now() +
                                                      std::chrono::milliseconds(400));
            const auto history = cell_history_penalty;
            std::vector<std::vector<std::vector<PathNode>>> alternatives(streams.size());
            for (const int index : repair_order)
            {
                for (int attempt = 0; attempt < 6 && std::chrono::steady_clock::now() < until;
                     ++attempt)
                {
                    if (!route_stream(index, repair_penalty))
                        break;
                    auto &path = stream_paths[index];
                    if (clear_path(index))
                        alternatives[index].push_back(path);
                    for (size_t i = 1; i + 1 < path.size(); ++i)
                        cell_history_penalty[path[i].x][path[i].y] += 50;
                    remove_path_from_occ(index);
                    path.clear();
                }
                cell_history_penalty = history;
            }
            std::stable_sort(repair_order.begin(), repair_order.end(),
                             [&](int a, int b)
                             { return alternatives[a].size() < alternatives[b].size(); });
            const auto select = [&](const auto &search, size_t position) -> bool
            {
                if (position == repair_order.size())
                    return true;
                if (std::chrono::steady_clock::now() >= until)
                    return false;
                const int index = repair_order[position];
                for (const auto &path : alternatives[index])
                {
                    stream_paths[index] = path;
                    add_path_to_occ(index);
                    if (clear_path(index) && search(search, position + 1))
                        return true;
                    remove_path_from_occ(index);
                    stream_paths[index].clear();
                }
                return false;
            };
            if ((pf_feasible = select(select, 0)))
            {
                conflicted_stream_indices.clear();
                final_conflicted_cells.clear();
            }
        }
        if (!pf_feasible)
        {
            clear();
            for (auto &[index, path] : original)
            {
                stream_paths[index] = std::move(path);
                add_path_to_occ(index);
            }
        }
    }

    if (expired())
        return {};
    if (pf_feasible)
    {
        // Assemble conveyor cells and items
        for (size_t s_idx = 0; s_idx < streams.size(); ++s_idx)
        {
            const auto &s = streams[s_idx];
            const auto &path = stream_paths[s_idx];
            const auto &ep = stream_endpoints[s_idx];
            int m = static_cast<int>(path.size()) - 1;
            auto &directed = layout.conveyor_paths.emplace_back();
            layout.path_phases.push_back(s.phase);
            directed.emplace_back(ep.src_port.x, ep.src_port.y);

            for (int k = 0; k <= m; ++k)
            {
                auto pt = std::make_pair(path[k].x, path[k].y);
                directed.push_back(pt);
                if (path[k].layer == 1)
                {
                    const auto &underlay = cell_occ[pt.first][pt.second][0];
                    if (s.phase == MaterialPhase::Solid)
                        layout.conveyor_overpasses.push_back(pt);
                    else if (!underlay.empty() &&
                             streams[underlay.front().stream_idx].phase == MaterialPhase::Solid)
                        layout.pipe_belt_crossings.push_back(pt);
                    else
                        layout.pipe_overpasses.push_back(pt);
                }
                int mask = 0;
                if (k == 0)
                {
                    int to_src_dx = -ep.src_port.fx;
                    int to_src_dy = -ep.src_port.fy;
                    mask |= get_dir_mask(to_src_dx, to_src_dy);
                }
                else
                {
                    int prev_dx = path[k - 1].x - pt.first;
                    int prev_dy = path[k - 1].y - pt.second;
                    mask |= get_dir_mask(prev_dx, prev_dy);
                }

                if (k == m)
                {
                    int to_dst_dx = -ep.dst_port.fx;
                    int to_dst_dy = -ep.dst_port.fy;
                    mask |= get_dir_mask(to_dst_dx, to_dst_dy);
                }
                else
                {
                    int next_dx = path[k + 1].x - pt.first;
                    int next_dy = path[k + 1].y - pt.second;
                    mask |= get_dir_mask(next_dx, next_dy);
                }

                layout.conveyor_cells[pt] |= mask;
                layout.conveyor_items[pt] = s.item;
            }
            directed.emplace_back(ep.dst_port.x, ep.dst_port.y);

            // Assign item to src and dst ports for color visualization
            for (auto &p : layout.entities[s.src_entity].ports)
            {
                if (!p.is_input && p.type == ep.src_port.type && p.x == ep.src_port.x &&
                    p.y == ep.src_port.y)
                {
                    p.item = s.item;
                    break;
                }
            }
            for (auto &p : layout.entities[s.dst_entity].ports)
            {
                if (p.is_input && p.type == ep.dst_port.type && p.x == ep.dst_port.x &&
                    p.y == ep.dst_port.y)
                {
                    p.item = s.item;
                    break;
                }
            }
        }
    }
    layout.is_conveyor_feasible = pf_feasible;
    RoutingResult result;
    result.feasible = pf_feasible;
    result.conflicted_stream_indices = conflicted_stream_indices;
    for (const auto &[x, y] : final_conflicted_cells)
    {
        std::vector<int> indices;
        for (int layer = 0; layer < 2; ++layer)
            for (const auto &occupant : cell_occ[x][y][layer])
                indices.push_back(occupant.stream_idx);
        result.conflict_groups.push_back(std::move(indices));
    }
    return result;
}
} // namespace aic
