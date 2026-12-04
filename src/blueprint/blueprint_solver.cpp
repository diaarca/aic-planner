#include "aic-planner/blueprint/blueprint_solver.hpp"
#include "aic-planner/blueprint/blueprint_compactor.hpp"
#include "aic-planner/blueprint/conveyor_router.hpp"
#include "aic-planner/logging.hpp"
#include "ortools/sat/cp_model.h"
#include "aic-planner/blueprint/plant_module.hpp"
#include "aic-planner/blueprint/power_coverage.hpp"
#include "aic-planner/production/production_network.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <iomanip>
#include <iostream>
#include <optional>
#include <queue>
#include <random>
#include <stdexcept>
#include <tuple>

namespace aic
{

using namespace operations_research;
using namespace operations_research::sat;

namespace
{
struct LayoutSignature
{
    std::string key;
    std::vector<int> entity_order, stream_order;
};

LayoutSignature layout_signature(const FactoryNetwork &network, const ProductionPlan &plan,
                                 int grid_width, int grid_height, bool complex,
                                 bool standalone_plant, bool anchored, const Facility *pylon,
                                 bool allow_overpasses)
{
    using nlohmann::json;
    const auto &entities = network.entities;
    const auto &streams = network.streams;
    std::vector<std::vector<std::pair<int, int>>> neighbors(entities.size());
    for (const auto &stream : streams)
    {
        // Visit each incoming port before the outgoing ports, in physical port order.
        neighbors[stream.dst_entity].emplace_back(stream.dst_port_idx, stream.src_entity);
        const int output = entities[stream.src_entity].inputs.size() + stream.src_port_idx;
        neighbors[stream.src_entity].emplace_back(output, stream.dst_entity);
    }
    for (const auto &entity : entities)
        if (entity.loop_role == SeedLoopRole::Pylon)
        {
            const auto &picker = entities[entity.loop_partner];
            neighbors[picker.id].emplace_back(picker.inputs.size() + picker.outputs.size(),
                                              entity.id);
        }

    LayoutSignature signature;
    std::vector<int> entity_ids(entities.size(), -1);
    auto visit = [&](int id)
    {
        if (entity_ids[id] < 0)
        {
            entity_ids[id] = signature.entity_order.size();
            signature.entity_order.push_back(id);
        }
    };
    visit(network.stash_entity_id);
    for (size_t i = 0; i < signature.entity_order.size(); ++i)
    {
        auto &adjacent = neighbors[signature.entity_order[i]];
        std::sort(adjacent.begin(), adjacent.end());
        for (const auto &link : adjacent)
            visit(link.second);
    }
    for (const auto &entity : entities)
        visit(entity.id);

    auto port_geometry = [](const std::vector<Port> &ports)
    {
        auto result = json::array();
        for (const auto &port : ports)
            result.push_back({port.x, port.y, port.fx, port.fy, port.type});
        return result;
    };

    auto machines = json::array();
    std::map<std::string, int> loop_ids;
    auto canonical_id = [&](int id) { return id < 0 ? -1 : entity_ids[id]; };
    for (const int id : signature.entity_order)
    {
        const auto &entity = entities[id];
        const int loop_id =
            entity.seed_loop.empty()
                ? -1
                : loop_ids.emplace(entity.seed_loop, canonical_id(id)).first->second;
        machines.push_back({entity.type, entity.base_w, entity.base_h, entity.base_rotation,
                            entity.is_unloader, entity.needs_power,
                            plan.external_rates.count(entity.item_consumed) != 0, entity.loop_role,
                            loop_id,
                            canonical_id(entity.loop_partner), canonical_id(entity.loop_harvest),
                            port_geometry(entity.inputs), port_geometry(entity.outputs),
                            entity.site != nullptr,
                            entity.climate ? json::array({entity.climate->environment,
                                                          entity.climate->range_x,
                                                          entity.climate->range_y,
                                                          canonical_id(entity.climate_provider)})
                                           : json()});
    }

    std::map<std::pair<int, int>, int> stream_by_port;
    for (size_t i = 0; i < streams.size(); ++i)
        stream_by_port.emplace(
            std::make_pair(canonical_id(streams[i].src_entity), streams[i].src_port_idx), i);
    auto links = json::array();
    for (const auto &[port, index] : stream_by_port)
    {
        signature.stream_order.push_back(index);
        const auto &stream = streams[index];
        links.push_back({port.first, port.second, canonical_id(stream.dst_entity), stream.dst_port_idx,
                         stream.phase, stream.fixed_ports});
    }
    signature.key =
        json::array({anchored ? 0 : grid_width, anchored ? 0 : grid_height, complex,
                     standalone_plant, anchored, plan.area != nullptr,
                     allow_overpasses, plan.area && plan.area->allow_pipe_over_belt,
                     pylon ? pylon->name : std::string{},
                     canonical_id(network.root_entity_id), network.unloader_width, machines, links})
            .dump();
    return signature;
}

std::optional<std::pair<int, int>> bind_layout(const BlueprintLayout &layout,
                                              const FactoryNetwork &network,
                                              const Area &area, int loader_width,
                                              int grid_width, int grid_height)
{
    using Cell = std::pair<int, int>;
    using Attachment = std::tuple<int, int, int>;
    const auto unloaders = depot_attachments(area, network.unloader_width);
    const auto loaders = loader_width ? depot_attachments(area, loader_width)
                                     : std::vector<Attachment>{};
    const auto attachment = [&](const FactoryEntity &entity)
        -> const std::vector<Attachment> *
    {
        if (entity.is_unloader)
            return &unloaders;
        return entity.type == "loader_1" ? &loaders : nullptr;
    };
    std::vector<Cell> origins;
    for (const auto &entity : network.entities)
        if (const auto *site = entity.site)
        {
            const auto &placed = layout.entities[entity.id];
            origins.emplace_back(site->x - placed.x, site->y - placed.y);
            break;
        }
    if (origins.empty())
        for (const auto &entity : network.entities)
            if (const auto *points = attachment(entity))
            {
                const auto &placed = layout.entities[entity.id];
                for (const auto &[x, y, rotation] : *points)
                    if ((rotation * 90 + entity.base_rotation) % 360 == placed.rotation)
                        origins.emplace_back(x - placed.x, y - placed.y);
                break;
            }
    origins.insert(origins.begin(), layout.area_origin);

    auto obstacles = area.depot_bus;
    if (area.rebuilding_port)
        obstacles.push_back(*area.rebuilding_port);
    for (const auto &origin : origins)
    {
        const int dx = origin.first, dy = origin.second;
        if (dx < 0 || dy < 0 || dx + layout.bounding_width > grid_width ||
            dy + layout.bounding_height > grid_height)
            continue;
        const auto connected = [&](const FactoryEntity &entity)
        {
            const auto &placed = layout.entities[entity.id];
            const int x = dx + placed.x, y = dy + placed.y;
            const int rotation = (placed.rotation - entity.base_rotation + 360) % 360 / 90;
            if (const auto *site = entity.site)
                return site->x == x && site->y == y && site->rotation == 90 * rotation;
            const auto *points = attachment(entity);
            return !points || std::find(points->begin(), points->end(), Attachment{x, y, rotation}) !=
                                  points->end();
        };
        if (!std::all_of(network.entities.begin(), network.entities.end(), connected))
            continue;
        const bool blocked = std::any_of(obstacles.begin(), obstacles.end(), [&](const auto &piece)
        {
            for (const auto &entity : layout.entities)
                if (dx + entity.x < piece.x + piece.width && piece.x < dx + entity.x + entity.width &&
                    dy + entity.y < piece.y + piece.height && piece.y < dy + entity.y + entity.height)
                    return true;
            for (const auto &[cell, directions] : layout.conveyor_cells)
                if (dx + cell.first >= piece.x && dx + cell.first < piece.x + piece.width &&
                    dy + cell.second >= piece.y && dy + cell.second < piece.y + piece.height)
                    return true;
            return false;
        });
        if (!blocked)
            return Cell{dx, dy};
    }
    return std::nullopt;
}

void set_entity_labels(PlacedBlueprintEntity &placed, const FactoryEntity &entity)
{
    placed.name = entity.name;
    placed.seed_loop = entity.seed_loop;
    placed.mineral = entity.item_produced;
    placed.recipe_name.clear();
    placed.operating_mode = entity.projection ? entity.projection->mode : "";
    if (entity.pipe_limit_per_minute > 0)
        placed.operating_mode =
            "flow limit " + std::to_string(std::llround(entity.pipe_limit_per_minute)) + "/min";
    placed.utilization = 0;
    if (entity.recipe)
    {
        placed.recipe_name = entity.recipe->name;
        const auto &output = entity.recipe->products.front();
        placed.utilization =
            entity.output_rates.at(output.item) / output.amount * entity.cycle_seconds;
    }
}

void relabel_layout(BlueprintLayout &layout, const FactoryNetwork &network)
{
    std::map<std::string, int> type_instance_count;
    for (const auto &entity : network.entities)
    {
        auto &placed = layout.entities[entity.id];
        set_entity_labels(placed, entity);
        placed.code = get_facility_code(entity.type, type_instance_count[entity.type]++);
        for (auto &port : placed.ports)
            port.item.clear();
    }

    auto label_port =
        [&](int entity_id, const std::pair<int, int> &cell, bool is_input, const std::string &item)
    {
        for (auto &port : layout.entities[entity_id].ports)
            if (port.x == cell.first && port.y == cell.second && port.is_input == is_input)
            {
                port.item = item;
                break;
            }
    };
    for (size_t i = 0; i < network.streams.size(); ++i)
    {
        const auto &stream = network.streams[i];
        const auto &path = layout.conveyor_paths[i];
        label_port(stream.src_entity, path.front(), false, stream.item);
        label_port(stream.dst_entity, path.back(), true, stream.item);
        for (auto cell = path.begin() + 1; cell != path.end() - 1; ++cell)
            layout.conveyor_items.at(*cell) = stream.item;
    }
}

std::map<int, std::vector<int>> dependency_rows(const FactoryNetwork &network, bool area_bound)
{
    const auto &entities = network.entities;
    const int count = entities.size();
    std::vector<std::vector<int>> successors(count);
    std::vector<int> incoming(count), depth(count, -1), latest(count, -1);
    auto in_rows = [&](int id)
    {
        const auto &entity = entities[id];
        return entity.seed_loop.empty() && id != network.stash_entity_id &&
               (!area_bound ||
                (!entity.site && !entity.array_field && entity.type != "seed_picking_unit"));
    };
    for (const auto &stream : network.streams)
        if (in_rows(stream.src_entity) && in_rows(stream.dst_entity) &&
            (!area_bound || stream.phase == MaterialPhase::Solid))
        {
            successors[stream.src_entity].push_back(stream.dst_entity);
            ++incoming[stream.dst_entity];
        }

    std::vector<int> order;
    int ranked_count = 0;
    for (const auto &entity : entities)
        if (in_rows(entity.id))
        {
            ++ranked_count;
            if (incoming[entity.id] == 0)
                order.push_back(entity.id);
            if (entity.is_unloader)
                depth[entity.id] = 0;
        }
    for (size_t index = 0; index < order.size(); ++index)
    {
        const int id = order[index];
        for (const int next : successors[id])
        {
            if (depth[id] >= 0)
                depth[next] = std::max(depth[next], depth[id] + 1);
            if (--incoming[next] == 0)
                order.push_back(next);
        }
    }

    const int sink = network.root_entity_id;
    if (order.size() != static_cast<size_t>(ranked_count) || depth[sink] < 1)
        return {};

    latest[sink] = depth[sink];
    std::map<int, std::vector<int>> rows;
    for (auto it = order.rbegin(); it != order.rend(); ++it)
    {
        const int id = *it;
        for (const int next : successors[id])
            if (latest[next] >= 0)
                latest[id] =
                    latest[id] < 0 ? latest[next] - 1 : std::min(latest[id], latest[next] - 1);
        if (entities[id].is_unloader)
            rows[0].push_back(id);
        else if (latest[id] >= 0)
        {
            // Keep shorter depot branches closer to assembly and place crop processors
            // as late as their consumers allow.
            const int stage = depth[id] < 0 ? latest[id] : std::min(depth[id] + 1, latest[id]);
            if (stage > 0)
                rows[stage].push_back(id);
        }
    }
    return rows;
}

std::map<int, std::vector<int>> dependency_columns(const FactoryNetwork &network)
{
    std::vector<std::vector<int>> predecessors(network.entities.size());
    for (const auto &stream : network.streams)
        predecessors[stream.dst_entity].push_back(stream.src_entity);
    std::vector<int> depth(network.entities.size(), -1), order{network.root_entity_id};
    depth[network.root_entity_id] = 0;
    for (size_t i = 0; i < order.size(); ++i)
        for (const int predecessor : predecessors[order[i]])
            if (depth[predecessor] < 0)
            {
                depth[predecessor] = depth[order[i]] + 1;
                order.push_back(predecessor);
            }
    const int deepest = depth[order.back()];
    std::map<int, std::vector<int>> stages;
    stages[0] = {};
    for (const auto &entity : network.entities)
    {
        if (entity.is_unloader)
            stages[0].push_back(entity.id);
        else if (entity.recipe && !entity.array_field && entity.seed_loop.empty() &&
                 depth[entity.id] >= 0)
            stages[deepest - depth[entity.id] + 1].push_back(entity.id);
    }
    if (stages[0].empty() || stages.size() < 3)
        return {};
    return stages;
}
} // namespace

BlueprintSolver::BlueprintSolver(const std::vector<Facility> &facilities,
                                 const std::vector<Mineral> &minerals,
                                 const std::vector<Area> &areas, BlueprintOptions options,
                                 const BlueprintSolver *share_cache_with)
    : graph_(facilities, minerals, options.automatic_recipes, options.local_area),
      options_(options), areas_(areas),
      routed_layouts_(share_cache_with ? share_cache_with->routed_layouts_
                                      : std::make_shared<LayoutCache>())
{
    if (!std::isfinite(options.placement_seconds) || options.placement_seconds < 0 ||
        !std::isfinite(options.compact_seconds) || options.compact_seconds < 0 ||
        options.max_attempts < 1 ||
        (options.blueprint_size &&
         (options.blueprint_size->first <= 0 || options.blueprint_size->second <= 0)))
        throw std::invalid_argument("Invalid blueprint search options");
    const auto id = options.local_area && !options.local_area->power_pylon.empty()
                        ? options.local_area->power_pylon
                        : (options.local_area ? "power_diffuser_2" : "power_diffuser_1");
    if (options.local_area && id == "power_diffuser_1")
        throw std::invalid_argument("Use the Xiranite Pylon for " + options.local_area->name);
    const auto pylon = std::find_if(facilities.begin(), facilities.end(),
                                    [&](const Facility &facility)
                                    {
                                        return (facility.id == id || facility.name == id) &&
                                               facility.power_range_extension.has_value();
                                    });
    if (pylon != facilities.end())
        electric_pylon_ = &*pylon;
}

PlacedBlueprintEntity BlueprintSolver::place_entity(const FactoryEntity &entity, int x, int y,
                                                      int rotation, int instance_index)
{
    PlacedBlueprintEntity placed;
    set_entity_labels(placed, entity);
    placed.type = entity.type;
    placed.x = x;
    placed.y = y;
    placed.width = rotation % 180 == 0 ? entity.base_w : entity.base_h;
    placed.height = rotation % 180 == 0 ? entity.base_h : entity.base_w;
    placed.rotation = (rotation + entity.base_rotation) % 360;
    placed.is_unloader = entity.is_unloader;
    placed.code = get_facility_code(entity.type, instance_index);
    placed.color_code = get_facility_color(entity.type);

    auto add_port = [&](const Port &port, bool input)
    {
        auto transformed = rotate_port({port.x, port.y, input, port.fx, port.fy, port.type, ""},
                                       entity.base_w, entity.base_h, rotation);
        transformed.x += x;
        transformed.y += y;
        placed.ports.push_back(transformed);
    };
    for (const auto &port : entity.inputs)
        add_port(port, true);
    for (const auto &port : entity.outputs)
        add_port(port, false);
    return placed;
}

bool BlueprintSolver::solve(Product &product, BlueprintLayout &layout, bool reuse_only)
{
    last_plan_.reset();
    if (!options_.local_area)
        return solve_plan(product, layout, graph_.plan_target(product.name, {}, options_.depot_plants),
                          reuse_only);
    std::set<const Recipe *> excluded;
    std::string failure;
    bool attempted_pipe_network = false;
    std::optional<ProductionPlan> alternative;
    bool prepared_alternative = false, routed_alternative = false;
    const auto prepare_alternative = [&]()
    {
        if (prepared_alternative)
            return;
        prepared_alternative = true;
        try
        {
            alternative = graph_.plan_target(product.name, {}, options_.depot_plants, true);
        }
        catch (const std::invalid_argument &error)
        {
            log(LogLevel::Debug, options_.local_area->name, "/", product.name,
                ": alternate production network unavailable: ", error.what());
        }
    };
    const auto route = [&](const ProductionPlan &plan)
    {
        try
        {
            return solve_plan(product, layout, plan, reuse_only);
        }
        catch (const std::invalid_argument &error)
        {
            failure = error.what();
            return false;
        }
    };
    if (!product.rebuilding && !options_.local_area->depot_bus.empty())
    {
        const auto depot_inputs = graph_.depot_inputs_for(product.name);
        const bool shared_refinery = product.internal_supply_only && product.name == "cuprium";
        if (!depot_inputs.empty() || shared_refinery)
        {
            std::vector<int> batch_sizes{1};
            if (shared_refinery)
            {
                double water = 0;
                for (const auto &source : options_.local_area->sources)
                    if (source.item == "item_liquid_water")
                        water += source.limit;
                batch_sizes = water >= 120 ? std::vector<int>{4, 2} : std::vector<int>{2};
            }
            for (const int final_instances : batch_sizes)
            {
                std::set<const Recipe *> excluded_split;
                for (int attempt = 0; attempt < 3; ++attempt)
                    try
                    {
                        const auto split = graph_.plan_target(product.name, excluded_split,
                                                              options_.depot_plants,
                                                              false, depot_inputs, final_instances);
                        if (route(split))
                            return true;
                        if (!split.final_recipe)
                            break;
                        excluded_split.insert(split.final_recipe);
                    }
                    catch (const std::invalid_argument &error)
                    {
                        log(LogLevel::Debug, product.layout_key(),
                            ": Depot-supplied plan unavailable: ", error.what());
                        break;
                    }
            }
        }
    }
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        ProductionPlan plan;
        try
        {
            plan = graph_.plan_target(product.name, excluded, options_.depot_plants);
        }
        catch (const std::invalid_argument &error)
        {
            if (excluded.empty())
                failure = error.what();
            break;
        }
        attempted_pipe_network |= std::any_of(plan.phases.begin(), plan.phases.end(),
                                               [](const auto &entry)
                                               { return entry.second != MaterialPhase::Solid; });
        if (attempt == 0 && !reuse_only && attempted_pipe_network && plan.steps.size() >= 10)
        {
            prepare_alternative();
            if (alternative)
            {
                log(LogLevel::Debug, product.name, ": trying the routing-oriented production network");
                routed_alternative = true;
                if (route(*alternative))
                    return true;
            }
        }
        if (route(plan))
            return true;
        if (!plan.final_recipe)
            break;
        excluded.insert(plan.final_recipe);
    }
    if (!reuse_only && !routed_alternative && (attempted_pipe_network || !failure.empty()))
    {
        prepare_alternative();
        if (alternative)
        {
            log(LogLevel::Debug, options_.local_area->name, "/", product.name,
                ": retrying with an alternative production network");
            if (route(*alternative))
                return true;
        }
    }
    if (!failure.empty())
        throw std::invalid_argument(failure);
    return false;
}

std::vector<std::pair<Product, BlueprintLayout>>
BlueprintSolver::solve_alternatives(const Product &product)
{
    std::vector<std::pair<Product, BlueprintLayout>> alternatives;
    if (!last_plan_ || !options_.local_area || !options_.automatic_recipes ||
        product.rebuilding || product.internal_supply_only)
        return alternatives;
    const auto base = *last_plan_;
    if (!base.final_recipe)
        return alternatives;
    std::vector<const Recipe *> choices{base.final_recipe};
    for (const auto &step : base.steps)
        if (step.recipe != base.final_recipe && graph_.has_alternative(*step.recipe) &&
            std::find(choices.begin(), choices.end(), step.recipe) == choices.end())
            choices.push_back(step.recipe);
    const auto rates = [](const auto &values)
    {
        std::map<std::string, long long> rounded;
        for (const auto &[item, rate] : values)
            rounded[item] = std::llround(rate * 1000000);
        return rounded;
    };
    const auto material_bill = [&](const ProductionPlan &plan)
    {
        return std::make_tuple(rates(plan.external_rates), rates(plan.coproduct_rates),
                               std::llround(plan.target_rate * 1000000));
    };
    std::set<decltype(material_bill(base))> tried{material_bill(base)};
    constexpr int max_balance_probes = 6, max_routing_probes = 2;
    int probes = 0, routes = 0;
    for (const auto *recipe : choices)
    {
        if (++probes > max_balance_probes || routes == max_routing_probes)
            break;
        if (!graph_.has_alternative(*recipe))
            continue;
        try
        {
            const auto plan = graph_.plan_target(product.name, {}, options_.depot_plants,
                                                 base.compact_pipe_distribution,
                                                 base.depot_intermediates, 1, recipe);
            if (!tried.insert(material_bill(plan)).second)
                continue;
            ++routes;
            auto candidate = product;
            candidate.recipe_variant = alternatives.size() + 1;
            BlueprintLayout layout;
            if (solve_plan(candidate, layout, plan))
                alternatives.emplace_back(std::move(candidate), std::move(layout));
        }
        catch (const std::invalid_argument &error)
        {
            log(LogLevel::Debug, product.layout_key(), ": recipe alternative unavailable: ", error.what());
        }
    }
    return alternatives;
}

bool BlueprintSolver::solve_plan(Product &product, BlueprintLayout &layout,
                                 const ProductionPlan &plan, bool reuse_only)
{
    layout = BlueprintLayout{};
    status_ = BlueprintStatus::Infeasible;
    const auto &blueprint_name = product.name;
    if (product.internal_supply_only && plan.area && plan.area->depot_bus.empty())
        throw std::invalid_argument("No Depot Bus configured for a supplier in " + plan.area->name);
    if (!reuse_only && options_.show_recipe_graph)
        plan.print(std::cout, product.layout_key());
    product.production_time = 1.0 / plan.target_rate;
    product.mineral_consumption.clear();
    product.depot_plant_rates.clear();
    product.depot_intermediate_rates.clear();
    product.coproduct_per_unit.clear();
    product.factory_facilities.clear();
    for (const auto &[item, rate] : plan.coproduct_rates)
        product.coproduct_per_unit[item] = rate / plan.target_rate;
    for (const auto &[item, rate] : plan.external_rates)
        if (plan.depot_plants.count(item))
            product.depot_plant_rates[item] = rate * 60;
        else if (plan.depot_intermediates.count(item))
            product.depot_intermediate_rates[item] = rate * 60;
        else
            product.mineral_consumption[item] = rate / plan.target_rate;
    if (product.rebuilding && (!plan.area || !plan.area->rebuilding_port))
        throw std::invalid_argument("Missing areas.json rebuilding_port for " +
                                    (plan.area ? plan.area->name : blueprint_name));
    const auto *delivery = product.rebuilding ? &*plan.area->rebuilding_port : nullptr;
    const bool use_depot_loader =
        plan.area && !delivery &&
        (plan.area->output_to_depot_bus ||
         (product.internal_supply_only && !plan.area->depot_bus.empty()));
    auto network = build_factory_network(
        plan, product.name,
        graph_.facility(delivery ? delivery->facility
                                 : (use_depot_loader ? "loader_1" : "protocol_stash")),
        graph_.facility("unloader"), delivery);
    if (plan.compact_pipe_distribution && plan.coproduct_rates.empty() && plan.area &&
        !plan.area->depot_bus.empty() && network.streams.size() >= 40 &&
        transfer_depot_intermediate(network, graph_.facility("loader_1"), graph_.facility("unloader")))
        log(LogLevel::Debug, blueprint_name, ": transferring ", network.streams.back().item,
            " between production stages through the Depot");
    if (plan.area && !electric_pylon_ &&
        std::any_of(network.entities.begin(), network.entities.end(),
                    [](const auto &entity) { return entity.needs_power; }))
        throw std::invalid_argument("No enabled power pylon in " + plan.area->name);
    const auto module_pylons = add_plant_pylons(network, electric_pylon_);
    if (!reuse_only && options_.show_production_network)
        network.print(std::cout, product.layout_key());
    const auto &entities = network.entities;
    for (const auto &entity : entities)
        if (!entity.array_field)
            ++product.factory_facilities[entity.type];
    const bool anchored =
        plan.area &&
        (plan.disperser || plan.area->rebuilding_port || !plan.area->depot_bus.empty() ||
         std::any_of(entities.begin(), entities.end(),
                     [](const FactoryEntity &entity) { return entity.site; }));
    const bool standalone_plant =
        !use_depot_loader && !delivery && module_pylons.size() == 1 && plan.steps.size() == 3 &&
        plan.external_rates.empty() &&
        entities[entities[module_pylons.begin()->first].loop_harvest].item_produced == product.name;
    // Determine grid bounds from area
    int grid_w = 30;
    int grid_h = 30;
    const auto *area = plan.area ? plan.area : (areas_.empty() ? nullptr : &areas_.front());
    if (area)
    {
        if (area->pac_width > 0)
            grid_w = static_cast<int>(area->pac_width);
        if (area->pac_height > 0)
            grid_h = static_cast<int>(area->pac_height);
    }
    if (options_.blueprint_size && !anchored)
    {
        grid_w = std::min(grid_w, options_.blueprint_size->first);
        grid_h = std::min(grid_h, options_.blueprint_size->second);
    }

    const bool complex_network =
        !plan.startup_items.empty() ||
        std::any_of(plan.steps.begin(), plan.steps.end(),
                    [&](const ProductionStep &step)
                    {
                        return step.recipe->products.front().item != product.name &&
                               step.recipe->ingredients.size() > 1;
                    });

    auto finish = [&]
    {
        layout.output_per_minute = plan.target_rate * 60;
        layout.startup_items = plan.startup_items;
        layout.startup_stock = plan.startup_stock;
        layout.coproducts_per_minute.clear();
        for (const auto &[item, rate] : plan.coproduct_rates)
            layout.coproducts_per_minute[item] = rate * 60;
        if (options_.algorithm == BlueprintAlgorithm::RowExpansion)
            add_plant_transit_stock(network, layout);
        for (const auto &item : layout.startup_items)
        {
            const bool seed_feed = std::any_of(plan.steps.begin(), plan.steps.end(), [&](const auto &step)
            {
                return step.facility->name == "seed_picking_unit" &&
                       std::any_of(step.recipe->ingredients.begin(), step.recipe->ingredients.end(),
                                   [&](const auto &ingredient) { return ingredient.item == item; });
            });
            log(LogLevel::Info, blueprint_name, ": initialize recycling with ",
                layout.startup_stock.at(item), " x ", item,
                seed_feed ? " in the seed-picking units (once)" : " in the recycling circuit (once)");
        }
        product.factory_width = layout.bounding_width;
        product.factory_height = layout.bounding_height;
        product.factory_depot = layout.depot_length;
        if (plan.area)
            for (auto &entity : layout.entities)
                entity.code = uppercase_facility_code(entity.code);
        if (electric_pylon_ && layout.entities.size() > entities.size())
            product.factory_facilities[electric_pylon_->name] +=
                layout.entities.size() - entities.size();
        if (plan.area)
            last_plan_ = plan;
        status_ = BlueprintStatus::Success;
        return true;
    };
    const bool cacheable = !network.delivery && !plan.projector;
    auto signature = cacheable ? layout_signature(network, plan, grid_w, grid_h, complex_network,
                                                   standalone_plant, anchored, electric_pylon_,
                                                   options_.allow_overpasses)
                               : LayoutSignature{};
    const auto found = routed_layouts_->find(signature.key);
    const auto try_reuse = [&](const RoutedLayout &cached)
    {
        layout = cached.layout;
        if (options_.blueprint_size && (layout.bounding_width > options_.blueprint_size->first ||
                                       layout.bounding_height > options_.blueprint_size->second))
            return false;
        for (size_t i = 0; i < signature.entity_order.size(); ++i)
            layout.entities[signature.entity_order[i]] =
                cached.layout.entities[cached.entity_order[i]];
        if (anchored)
        {
            const auto loader = std::find_if(entities.begin(), entities.end(), [](const auto &entity)
                                             { return entity.type == "loader_1"; });
            const int loader_width = loader == entities.end() ? 0 : loader->base_w;
            const auto origin = bind_layout(layout, network, *plan.area, loader_width, grid_w, grid_h);
            if (!origin)
                return false;
            for (auto *rectangles : {&layout.needed_climates, &layout.emitted_climates})
                for (auto &rectangle : *rectangles)
                {
                    rectangle.x += origin->first - layout.area_origin.first;
                    rectangle.y += origin->second - layout.area_origin.second;
                }
            layout.fixed_area = plan.area->name;
            layout.area_origin = *origin;
        }
        log(LogLevel::Info, product.layout_key(), ": reusing routed layout from ",
            cached.layout.fixed_area.empty() ? "" : cached.layout.fixed_area + "/",
            cached.layout.product_name);
        for (size_t i = 0; i < signature.stream_order.size(); ++i)
        {
            const int destination = signature.stream_order[i], source = cached.stream_order[i];
            layout.conveyor_paths[destination] = cached.layout.conveyor_paths[source];
            layout.path_phases[destination] = cached.layout.path_phases[source];
        }
        layout.product_name = blueprint_name;
        relabel_layout(layout, network);
        return finish();
    };
    if (cacheable && found != routed_layouts_->end() &&
        std::any_of(found->second.begin(), found->second.end(), try_reuse))
        return true;
    if (reuse_only)
        return false;

    layout = BlueprintLayout{};
    const PlacementProblem problem{
        blueprint_name, plan, module_pylons, grid_w, grid_h, complex_network, standalone_plant,
        anchored};
    if (!generate_layout(problem, network, layout))
        return false;
    if (cacheable)
        (*routed_layouts_)[std::move(signature.key)].push_back(
            {layout, std::move(signature.entity_order), std::move(signature.stream_order)});
    return finish();
}

bool BlueprintSolver::generate_layout(const PlacementProblem &problem, const FactoryNetwork &network,
                                      BlueprintLayout &layout)
{
    const bool routing_first = problem.anchored && problem.plan.compact_pipe_distribution &&
                               problem.plan.coproduct_rates.empty() && network.streams.size() >= 40 &&
                               options_.placement_seconds > 0 &&
                               options_.algorithm != BlueprintAlgorithm::RowExpansion;
    if (routing_first && solve_placement(problem, network, {}, layout, true))
        return true;
    switch (options_.algorithm)
    {
    case BlueprintAlgorithm::CpSatGrouped:
        if (const auto stages = dependency_rows(network, problem.anchored);
            !stages.empty() && options_.placement_seconds > 0)
        {
            log(LogLevel::Debug, problem.name, ": trying dependency rows");
            auto candidate = layout;
            if (solve_placement(problem, network, stages, candidate))
            {
                layout = std::move(candidate);
                return true;
            }
            log(LogLevel::Info, problem.name, ": retrying without dependency rows");
        }
        if (problem.anchored && options_.placement_seconds > 0)
        {
            const auto columns = dependency_columns(network);
            if (!columns.empty())
            {
                log(LogLevel::Debug, problem.name, ": trying mixed-material dependency columns");
                auto candidate = layout;
                if (solve_placement(problem, network, columns, candidate, false, true))
                {
                    layout = std::move(candidate);
                    return true;
                }
            }
        }
        [[fallthrough]];
    case BlueprintAlgorithm::CpSat:
        if (solve_placement(problem, network, {}, layout))
            return true;
        if (problem.anchored && options_.placement_seconds > 0 && !routing_first)
        {
            log(LogLevel::Debug, problem.plan.area->name, "/", problem.name,
                ": retrying placement for routing feasibility");
            return solve_placement(problem, network, {}, layout, true);
        }
        return false;
    case BlueprintAlgorithm::RowExpansion:
        if (problem.plan.area)
            throw std::invalid_argument("Row expansion requires a blueprint without area-local logistics");
        return solve_row_expansion(problem, network, layout);
    }
    throw std::invalid_argument("Unknown blueprint algorithm");
}

bool BlueprintSolver::solve_placement(const PlacementProblem &problem, FactoryNetwork network,
                                      const std::map<int, std::vector<int>> &stages,
                                      BlueprintLayout &layout, bool feasibility_only, bool columns)
{
    const auto depot_input = [&](const std::string &item)
    { return problem.plan.external_rates.count(item) != 0; };
    const auto &blueprint_name = problem.name;
    const auto &plan = problem.plan;
    const auto placement_name = plan.area ? plan.area->name + "/" + blueprint_name : blueprint_name;
    const auto &module_pylons = problem.module_pylons;
    const int grid_w = problem.grid_w, grid_h = problem.grid_h;
    const bool complex_network = problem.complex_network,
               standalone_plant = problem.standalone_plant;
    const bool staged = !stages.empty();
    const auto &entities = network.entities;
    auto &streams = network.streams;
    const bool minimize_wiring = feasibility_only && streams.size() >= 25;
    const int root_entity_id = network.root_entity_id, stash_entity_id = network.stash_entity_id;
    const int total_unloaders = network.total_unloaders, unloader_width = network.unloader_width;
    const bool local_bus = plan.area && !plan.area->depot_bus.empty();
    const auto is_loader = [&](int id) { return plan.area && entities[id].type == "loader_1"; };
    const int loader_count = std::count_if(entities.begin(), entities.end(),
                                          [&](const auto &entity) { return is_loader(entity.id); });
    const int loader_width = loader_count ? graph_.facility("loader_1").width : 0;
    auto obstacles = plan.area ? plan.area->depot_bus : std::vector<DepotBusPiece>{};
    if (plan.area && plan.area->rebuilding_port && !network.delivery)
        obstacles.push_back(*plan.area->rebuilding_port);
    std::set<std::pair<int, int>> fixed_tiles;
    for (const auto &piece : obstacles)
        for (int x = piece.x; x < piece.x + piece.width; ++x)
            for (int y = piece.y; y < piece.y + piece.height; ++y)
                fixed_tiles.emplace(x, y);
    const auto attachment_points = local_bus ? depot_attachments(*plan.area, unloader_width)
                                             : std::vector<std::tuple<int, int, int>>{};
    const auto loader_points = loader_count
                                   ? depot_attachments(*plan.area, loader_width)
                                   : std::vector<std::tuple<int, int, int>>{};
    if (total_unloaders && plan.area && !local_bus)
        throw std::invalid_argument("No Depot Bus configured in " + plan.area->name);

    // Build CP-SAT Model
    CpModelBuilder model;
    int N = entities.size();

    std::vector<IntVar> posX, posY, effW, effH;
    std::vector<std::vector<BoolVar>> rotB;
    std::vector<IntervalVar> intX, intY;

    for (int i = 0; i < N; ++i)
    {
        posX.push_back(model.NewIntVar(Domain(0, grid_w - 1)).WithName(entities[i].name + "x_"));
        posY.push_back(model.NewIntVar(Domain(0, grid_h - 1)).WithName(entities[i].name + "y_"));

        std::vector<BoolVar> b;
        for (int r = 0; r < 4; ++r)
        {
            b.push_back(
                model.NewBoolVar().WithName(entities[i].name + "rot__" + std::to_string(r)));
        }
        rotB.push_back(b);

        // Stable port banks leave predictable routing lanes in complex networks.
        // Ground-only routing can vary orientations outside fixed plant modules.
        if (complex_network && !entities[i].is_unloader && !problem.anchored)
        {
            const bool upright =
                entities[i].loop_role == SeedLoopRole::Picker && entities[i].loop_harvest >= 0;
            const int rotation =
                standalone_plant && i == stash_entity_id
                    ? 3
                    : (upright || entities[i].loop_role == SeedLoopRole::Pylon ? 0 : 2);
            if ((!staged || i != stash_entity_id) &&
                (options_.allow_overpasses || standalone_plant || entities[i].loop_harvest >= 0 ||
                 entities[i].loop_role == SeedLoopRole::Pylon))
                model.AddEquality(b[rotation], 1);
            if (!standalone_plant && !staged)
            {
                model.AddGreaterOrEqual(posX[i], 2);
                model.AddGreaterOrEqual(posY[i], 2);
            }
        }

        LinearExpr rot_sum;
        for (const auto &bv : b)
            rot_sum += bv;
        model.AddEquality(rot_sum, 1);
        if (const auto *site = entities[i].site)
        {
            model.AddEquality(posX[i], site->x);
            model.AddEquality(posY[i], site->y);
            model.AddEquality(b[site->rotation / 90], 1);
        }
        if (i == stash_entity_id && network.delivery)
        {
            model.AddEquality(posX[i], network.delivery->x);
            model.AddEquality(posY[i], network.delivery->y);
            model.AddEquality(b[network.delivery->rotation / 90], 1);
        }
        if (const auto *field = entities[i].array_field)
            model.AddEquality(b[field->belt_rotation / 90], 1);
        if (const auto *projector = entities[i].projection)
            model.AddEquality(b[projector->rotation / 90], 1);

        int bw = entities[i].base_w;
        int bh = entities[i].base_h;

        // Unloaders attach to top depot: line Y = grid_h - 1, rotation 0
        if (entities[i].is_unloader && !local_bus)
        {
            model.AddEquality(b[0], 1);
            model.AddEquality(posY[i], grid_h - 1);
            model.AddLessOrEqual(posX[i], grid_w - bw);
        }
        if ((entities[i].is_unloader && local_bus) || is_loader(i))
        {
            IntVar rotation = model.NewIntVar(Domain(0, 3));
            LinearExpr value;
            for (int r = 0; r < 4; ++r)
                value += LinearExpr::Term(b[r], r);
            model.AddEquality(rotation, value);
            auto allowed = model.AddAllowedAssignments({posX[i], posY[i], rotation});
            for (const auto &[x, y, r] :
                 entities[i].is_unloader ? attachment_points : loader_points)
                allowed.AddTuple({x, y, r});
        }

        IntVar w = model.NewIntVar(Domain(std::min(bw, bh), std::max(bw, bh)));
        IntVar h = model.NewIntVar(Domain(std::min(bw, bh), std::max(bw, bh)));

        LinearExpr expr_w = LinearExpr::Term(b[0], bw) + LinearExpr::Term(b[2], bw) +
                            LinearExpr::Term(b[1], bh) + LinearExpr::Term(b[3], bh);
        LinearExpr expr_h = LinearExpr::Term(b[0], bh) + LinearExpr::Term(b[2], bh) +
                            LinearExpr::Term(b[1], bw) + LinearExpr::Term(b[3], bw);

        model.AddEquality(w, expr_w);
        model.AddEquality(h, expr_h);

        effW.push_back(w);
        effH.push_back(h);
        if (complex_network && !entities[i].is_unloader && !standalone_plant && !staged &&
            !problem.anchored)
        {
            model.AddLessOrEqual(posX[i] + w, grid_w - 2);
            model.AddLessOrEqual(posY[i] + h, grid_h - 4);
        }

        IntVar end_x = model.NewIntVar(Domain(0, grid_w));
        IntVar end_y = model.NewIntVar(Domain(0, grid_h));
        model.AddEquality(end_x, posX[i] + w);
        model.AddEquality(end_y, posY[i] + h);

        intX.push_back(model.NewIntervalVar(posX[i], w, end_x));
        intY.push_back(model.NewIntervalVar(posY[i], h, end_y));
    }

    // Contiguous unloaders along top depot with flexible slot assignment
    std::vector<int> unloader_indices;
    for (int i = 0; i < N; ++i)
    {
        if (entities[i].is_unloader)
            unloader_indices.push_back(i);
    }
    int K = static_cast<int>(unloader_indices.size());
    if (K > 0 && !local_bus)
    {
        LinearExpr depot_offset;
        if (staged)
            depot_offset = model.NewIntVar(Domain(0, grid_w - 1));
        std::vector<IntVar> unloader_slots;
        for (int k = 0; k < K; ++k)
        {
            unloader_slots.push_back(
                model.NewIntVar(Domain(0, K - 1)).WithName("u_slot_" + std::to_string(k)));
        }
        model.AddAllDifferent(unloader_slots);
        for (int k = 0; k < K; ++k)
        {
            int u_idx = unloader_indices[k];
            model.AddEquality(posX[u_idx],
                              depot_offset + LinearExpr::Term(unloader_slots[k], unloader_width));
        }
    }

    // Non-overlapping
    NoOverlap2DConstraint no_overlap = model.AddNoOverlap2D();
    for (size_t i = 0; i < intX.size(); ++i)
    {
        no_overlap.AddRectangle(intX[i], intY[i]);
    }
    if (problem.anchored && !options_.blueprint_size && !feasibility_only)
    {
        // The area can afford routing channels between free-standing machines.
        auto channels = model.AddNoOverlap2D();
        for (const auto &entity : entities)
        {
            if (entity.is_unloader || entity.site || entity.projection || entity.array_field ||
                !entity.seed_loop.empty() ||
                is_loader(entity.id) || (entity.id == stash_entity_id && network.delivery))
                continue;
            const int id = entity.id;
            constexpr int gap = 2;
            const auto right = model.NewIntVar(Domain(0, grid_w + gap));
            const auto top = model.NewIntVar(Domain(0, grid_h + gap));
            channels.AddRectangle(model.NewIntervalVar(posX[id], effW[id] + gap, right),
                                  model.NewIntervalVar(posY[id], effH[id] + gap, top));
        }
    }
    for (const auto &entity : entities)
    {
        if (entity.climate)
        {
            const int target = entity.id, provider = entity.climate_provider;
            model.AddGreaterOrEqual(posX[target], posX[provider] - entity.climate->range_x);
            model.AddGreaterOrEqual(posY[target], posY[provider] - entity.climate->range_y);
            model.AddLessOrEqual(posX[target] + effW[target],
                                 posX[provider] + effW[provider] + entity.climate->range_x);
            model.AddLessOrEqual(posY[target] + effH[target],
                                 posY[provider] + effH[provider] + entity.climate->range_y);
            for (const auto &other : entities)
                if (other.climate && other.climate->environment != entity.climate->environment)
                {
                    const int source = other.climate_provider;
                    const auto left = model.NewBoolVar(), right = model.NewBoolVar();
                    const auto below = model.NewBoolVar(), above = model.NewBoolVar();
                    model
                        .AddLessOrEqual(posX[target] + effW[target],
                                        posX[source] - other.climate->range_x)
                        .OnlyEnforceIf(left);
                    model
                        .AddGreaterOrEqual(posX[target],
                                           posX[source] + effW[source] + other.climate->range_x)
                        .OnlyEnforceIf(right);
                    model
                        .AddLessOrEqual(posY[target] + effH[target],
                                        posY[source] - other.climate->range_y)
                        .OnlyEnforceIf(below);
                    model
                        .AddGreaterOrEqual(posY[target],
                                           posY[source] + effH[source] + other.climate->range_y)
                        .OnlyEnforceIf(above);
                    model.AddBoolOr({left, right, below, above});
                }
        }
        if (const auto *projector = entity.projection)
        {
            model.AddEquality(posX[entity.id], posX[entity.projection_target] + projector->dx);
            model.AddEquality(posY[entity.id], posY[entity.projection_target] + projector->dy);
        }
    }
    for (const auto &piece : obstacles)
        no_overlap.AddRectangle(model.NewFixedSizeIntervalVar(LinearExpr(piece.x), piece.width),
                                model.NewFixedSizeIntervalVar(LinearExpr(piece.y), piece.height));

    if (complex_network && !staged && !problem.anchored)
        for (int i = 0; i < N; ++i)
            for (int j = i + 1; j < N; ++j)
            {
                if (entities[i].is_unloader || entities[j].is_unloader)
                    continue;
                if (!entities[i].seed_loop.empty() &&
                    entities[i].seed_loop == entities[j].seed_loop &&
                    (entities[i].loop_harvest >= 0 ||
                     entities[i].loop_role == SeedLoopRole::Pylon ||
                     entities[j].loop_role == SeedLoopRole::Pylon))
                    continue;
                if (standalone_plant)
                    continue;
                const bool both_primary =
                    depot_input(entities[i].item_consumed) && depot_input(entities[j].item_consumed);
                const int horizontal_gap = both_primary ? 0 : 2;
                const int vertical_gap = 3;
                const auto left = model.NewBoolVar(), right = model.NewBoolVar();
                const auto below = model.NewBoolVar(), above = model.NewBoolVar();
                model.AddLessOrEqual(posX[i] + effW[i] + horizontal_gap, posX[j])
                    .OnlyEnforceIf(left);
                model.AddLessOrEqual(posX[j] + effW[j] + horizontal_gap, posX[i])
                    .OnlyEnforceIf(right);
                model.AddLessOrEqual(posY[i] + effH[i] + vertical_gap, posY[j])
                    .OnlyEnforceIf(below);
                model.AddLessOrEqual(posY[j] + effH[j] + vertical_gap, posY[i])
                    .OnlyEnforceIf(above);
                model.AddBoolOr({left, right, below, above});
            }

    // Keep each autonomous seed module together; no boundary/depot alignment is needed.
    for (const auto &entity : entities)
        if (entity.loop_role == SeedLoopRole::Picker)
        {
            const int partner = entity.loop_partner;
            model.AddEquality(posY[entity.id], posY[partner]);
            if (entity.loop_harvest >= 0)
            {
                const int harvest = entity.loop_harvest;
                const int pole = module_pylons.at(entity.id);
                model.AddEquality(rotB[entity.id][0], 1);
                model.AddEquality(rotB[partner][2], 1);
                model.AddEquality(rotB[harvest][2], 1);
                model.AddEquality(rotB[pole][0], 1);
                model.AddEquality(posX[entity.id], posX[partner] + 5);
                model.AddEquality(posX[harvest], posX[partner] + 10);
                model.AddEquality(posY[harvest], posY[partner]);
                model.AddEquality(posX[pole], posX[partner] + 9);
                model.AddEquality(posY[pole], posY[partner] - 3);
                // Reserve the entire module envelope so unrelated machines cannot
                // occupy the top loops or the export lane above the pylon.
                for (int other = 0; other < N; ++other)
                {
                    if (entities[other].seed_loop == entity.seed_loop ||
                        (standalone_plant && other == stash_entity_id))
                        continue;
                    const auto left = model.NewBoolVar(), right = model.NewBoolVar();
                    const auto below = model.NewBoolVar(), above = model.NewBoolVar();
                    model.AddLessOrEqual(posX[other] + effW[other], posX[partner])
                        .OnlyEnforceIf(left);
                    model.AddLessOrEqual(posX[partner] + plant_module_width, posX[other])
                        .OnlyEnforceIf(right);
                    model.AddLessOrEqual(posY[other] + effH[other], posY[partner] - 3)
                        .OnlyEnforceIf(below);
                    model.AddLessOrEqual(posY[partner] + 6, posY[other]).OnlyEnforceIf(above);
                    model.AddBoolOr({left, right, below, above});
                }
                if (standalone_plant)
                {
                    model.AddEquality(rotB[stash_entity_id][3], 1);
                    model.AddEquality(posX[partner], 0);
                    model.AddEquality(posY[partner], 3);
                    model.AddEquality(posX[stash_entity_id], posX[partner] + 6);
                    model.AddEquality(posY[stash_entity_id], posY[partner] - 3);
                    for (auto &stream : streams)
                        if (stream.dst_entity == stash_entity_id)
                            stream.dst_port_idx = 2;
                }
                continue;
            }
            auto picker_left = model.NewBoolVar();
            model.AddEquality(posX[entity.id] + effW[entity.id] + 4, posX[partner])
                .OnlyEnforceIf(picker_left);
            model.AddEquality(posX[partner] + effW[partner] + 4, posX[entity.id])
                .OnlyEnforceIf(picker_left.Not());
        }

    // Topological Tier 1: Primary mineral consumers form a contiguous row under unloaders
    std::vector<int> primary_consumer_ids;
    int primary_total_w = 0;
    for (const auto &ent : entities)
    {
        if (!ent.is_unloader && ent.type != "protocol_stash" && ent.id != root_entity_id)
        {
            if (ent.loop_role == SeedLoopRole::None && depot_input(ent.item_consumed))
            {
                primary_consumer_ids.push_back(ent.id);
                primary_total_w += ent.base_w;
            }
        }
    }

    if (!problem.anchored && !staged && (!complex_network || options_.allow_overpasses) &&
        !primary_consumer_ids.empty() && primary_total_w <= grid_w)
    {
        IntVar tier1_y = model.NewIntVar(Domain(0, grid_h - 1)).WithName("tier1_y");
        for (int cid : primary_consumer_ids)
        {
            model.AddEquality(posY[cid], tier1_y);
            model.AddEquality(rotB[cid][2],
                              1); // rot 180: inputs North (facing unloaders), outputs South
        }
        for (int i = 0; i < N; ++i)
        {
            if (!entities[i].is_unloader &&
                std::find(primary_consumer_ids.begin(), primary_consumer_ids.end(), i) ==
                    primary_consumer_ids.end())
            {
                model.AddLessOrEqual(posY[i] + effH[i], tier1_y);
            }
        }
    }

    std::optional<IntVar> extra_row_gap;
    if (staged && columns)
    {
        const auto *previous = &stages.at(0);
        for (const auto &[stage, column] : stages)
        {
            if (stage == 0)
                continue;
            for (const int id : column)
            {
                model.AddEquality(posX[id], posX[column.front()]);
                model.AddGreaterOrEqual(posX[id], posX[previous->front()] + effW[previous->front()] + 3);
            }
            previous = &column;
        }
    }
    else if (staged)
    {
        if (problem.anchored)
            extra_row_gap = model.NewIntVar(Domain(0, 3));
        std::vector<int> projected_x(N, -1);
        const auto *previous = &stages.at(0);
        bool depot_row_fits = !local_bus;
        if (local_bus)
        {
            // Rotation-zero attachments are ordered by X. Count disjoint slots on each row.
            std::map<int, std::pair<int, int>> slots;
            for (const auto &[x, y, rotation] : attachment_points)
            {
                if (rotation != 0)
                    continue;
                auto &[next_x, count] = slots[y];
                if (x >= next_x)
                {
                    next_x = x + unloader_width;
                    depot_row_fits |= ++count >= K;
                }
            }
        }
        if (local_bus && depot_row_fits)
            for (const int id : *previous)
            {
                model.AddEquality(posY[id], posY[previous->front()]);
                model.AddEquality(rotB[id][0], 1);
            }
        for (const auto &[stage, row] : stages)
        {
            if (stage == 0)
                continue;
            // Wide rows need room for lateral movement between their port banks.
            LinearExpr gap = previous->size() >= 8 || row.size() >= 8 ? 4 : problem.anchored ? 2 : 1;
            if (extra_row_gap)
                gap += *extra_row_gap;
            for (const int id : row)
            {
                model.AddEquality(posY[id], posY[row.front()]);
                model.AddLessOrEqual(posY[id] + effH[id] + gap, posY[previous->front()]);
                model.AddEquality(rotB[id][2], 1);
            }
            previous = &row;
        }

        // Order each row by the X coordinates of its downstream port banks.
        for (auto stage = stages.rbegin(); stage != stages.rend(); ++stage)
        {
            if (stage->first == 0 && !depot_row_fits)
                continue;
            std::vector<std::pair<int, int>> ordered;
            int width = 0;
            for (const int id : stage->second)
            {
                int sum = 0, links = 0;
                for (const auto &stream : streams)
                    if (stream.src_entity == id && projected_x[stream.dst_entity] >= 0)
                    {
                        const auto &dst = entities[stream.dst_entity];
                        const auto &src = entities[id];
                        const int input_x = dst.base_w - 1 - dst.inputs[stream.dst_port_idx].x;
                        const int output_x =
                            src.is_unloader ? src.outputs[stream.src_port_idx].x
                                            : src.base_w - 1 - src.outputs[stream.src_port_idx].x;
                        sum += projected_x[dst.id] + input_x - output_x;
                        ++links;
                    }
                ordered.emplace_back(links ? sum / links : (grid_w - entities[id].base_w) / 2, id);
                width += entities[id].base_w;
            }
            if (width > grid_w)
                continue;
            std::sort(ordered.begin(), ordered.end());
            int x = std::clamp(ordered.front().first, 0, grid_w - width);
            int left = -1;
            for (const auto &entry : ordered)
            {
                const int id = entry.second;
                projected_x[id] = x;
                x += entities[id].base_w;
                if (left >= 0)
                    model.AddLessOrEqual(posX[left] + effW[left], posX[id]);
                left = id;
            }
        }
    }

    // Root packaging unit: inputs face North toward intermediate converters, outputs face South
    if (entities[root_entity_id].type == "packaging_unit" && !columns && !feasibility_only)
    {
        model.AddEquality(rotB[root_entity_id][2], 1); // rot 180: inputs North, outputs South
    }

    // Protocol stash is at or below root facility
    if (!problem.anchored)
        model.AddLessOrEqual(posY[stash_entity_id], posY[root_entity_id]);

    // Port Access Tiles & Clearance
    struct PortAccessVar
    {
        int entity_id;
        bool is_input;
        int port_idx;
        IntVar ax;
        IntVar ay;
        LinearExpr x;
        LinearExpr y;
    };
    std::vector<PortAccessVar> port_accesses;
    std::vector<std::pair<IntVar, IntVar>> reserved_approaches;

    for (int i = 0; i < N; ++i)
    {
        const auto &ent = entities[i];
        int bw = ent.base_w;
        int bh = ent.base_h;
        const auto &b = rotB[i];

        auto add_ports = [&](const std::vector<Port> &ports, bool is_input)
        {
            for (size_t p = 0; p < ports.size(); ++p)
            {
                const auto link =
                    std::find_if(streams.begin(), streams.end(),
                                 [&](const StreamLink &stream)
                                 {
                                     return is_input
                                                ? stream.dst_entity == i &&
                                                      stream.dst_port_idx == static_cast<int>(p)
                                                : stream.src_entity == i &&
                                                      stream.src_port_idx == static_cast<int>(p);
                                 });
                if (link == streams.end())
                    continue;
                const auto &port = ports[p];
                LinearExpr px, py, fx, fy;
                for (int rotation = 0; rotation < 4; ++rotation)
                {
                    const auto placed =
                        rotate_port({port.x, port.y, is_input, port.fx, port.fy, port.type, ""}, bw,
                                    bh, rotation * 90);
                    px += LinearExpr::Term(b[rotation], placed.x);
                    py += LinearExpr::Term(b[rotation], placed.y);
                    fx += LinearExpr::Term(b[rotation], placed.fx);
                    fy += LinearExpr::Term(b[rotation], placed.fy);
                }

                IntVar ax = model.NewIntVar(Domain(0, grid_w - 1));
                IntVar ay = model.NewIntVar(Domain(0, grid_h - 1));
                model.AddEquality(ax, posX[i] + px + fx);
                model.AddEquality(ay, posY[i] + py + fy);
                // Compact placement reserves a straight approach to busy input banks.
                // The feasibility pass lets routes turn on the first tile.
                if (!feasibility_only && is_input && ent.inputs.size() > 2 &&
                    ent.loop_harvest < 0 && !standalone_plant &&
                    !allows_adjacent_pipe_connection(link->phase, entities[link->src_entity].type,
                                                     ent.type))
                {
                    IntVar ax2 = model.NewIntVar(Domain(0, grid_w - 1));
                    IntVar ay2 = model.NewIntVar(Domain(0, grid_h - 1));
                    model.AddEquality(ax2, posX[i] + px + 2 * fx);
                    model.AddEquality(ay2, posY[i] + py + 2 * fy);
                    reserved_approaches.emplace_back(ax2, ay2);

                    for (int j = 0; j < N; ++j)
                    {
                        if (j == i)
                            continue;
                        BoolVar left2 = model.NewBoolVar();
                        BoolVar right2 = model.NewBoolVar();
                        BoolVar below2 = model.NewBoolVar();
                        BoolVar above2 = model.NewBoolVar();

                        model.AddLessOrEqual(ax2, posX[j] - 1).OnlyEnforceIf(left2);
                        model.AddGreaterOrEqual(ax2, posX[j] + effW[j]).OnlyEnforceIf(right2);
                        model.AddLessOrEqual(ay2, posY[j] - 1).OnlyEnforceIf(below2);
                        model.AddGreaterOrEqual(ay2, posY[j] + effH[j]).OnlyEnforceIf(above2);

                        model.AddBoolOr({left2, right2, below2, above2});
                    }
                }

                port_accesses.push_back({i, is_input, static_cast<int>(p), ax, ay,
                                         posX[i] + px, posY[i] + py});
            }
        };

        add_ports(ent.inputs, true);
        add_ports(ent.outputs, false);
    }

    // Bounding Box variables
    IntVar max_x = model.NewIntVar(Domain(0, grid_w)).WithName("max_x");
    IntVar max_y = model.NewIntVar(Domain(0, grid_h)).WithName("max_y");
    IntVar min_x = model.NewIntVar(Domain(0, grid_w)).WithName("min_x");
    IntVar min_y = model.NewIntVar(Domain(0, grid_h)).WithName("min_y");

    for (int i = 0; i < N; ++i)
    {
        model.AddGreaterOrEqual(max_x, posX[i] + effW[i]);
        model.AddGreaterOrEqual(max_y, posY[i] + effH[i]);
        model.AddLessOrEqual(min_x, posX[i]);
        model.AddLessOrEqual(min_y, posY[i]);
    }

    IntVar bbox_w = model.NewIntVar(Domain(1, grid_w)).WithName("bbox_w");
    IntVar bbox_h = model.NewIntVar(Domain(1, grid_h)).WithName("bbox_h");
    model.AddEquality(bbox_w, max_x - min_x);
    model.AddEquality(bbox_h, max_y - min_y);

    int total_fac_area = 0;
    for (const auto &ent : entities)
        total_fac_area += ent.base_w * ent.base_h;
    int max_dim =
        std::min(grid_w, std::max(total_unloaders * unloader_width + 8,
                                  static_cast<int>(std::ceil(std::sqrt(total_fac_area) * 2.3))));
    if (!complex_network && !problem.anchored && max_dim < grid_w)
    {
        model.AddLessOrEqual(bbox_w, max_dim);
        model.AddLessOrEqual(bbox_h, max_dim);
    }
    if (problem.anchored && options_.blueprint_size)
    {
        model.AddLessOrEqual(bbox_w, options_.blueprint_size->first);
        model.AddLessOrEqual(bbox_h, options_.blueprint_size->second);
    }

    // Minimize Manhattan conveyor distances as regularization
    auto find_access = [&](int ent_id, bool is_in, int p_idx) -> const PortAccessVar *
    {
        for (const auto &pa : port_accesses)
        {
            if (pa.entity_id == ent_id && pa.is_input == is_in && pa.port_idx == p_idx)
            {
                return &pa;
            }
        }
        return nullptr;
    };

    LinearExpr stream_dist, metered_dist, direct_connections;
    std::vector<LinearExpr> stream_lengths(streams.size());
    for (size_t s_idx = 0; s_idx < streams.size(); ++s_idx)
    {
        const auto &s = streams[s_idx];
        const auto *src_pa = find_access(s.src_entity, false, s.src_port_idx);
        const auto *dst_pa = find_access(s.dst_entity, true, s.dst_port_idx);
        if (src_pa && dst_pa)
        {
            IntVar dx = model.NewIntVar(Domain(0, grid_w));
            IntVar dy = model.NewIntVar(Domain(0, grid_h));
            model.AddAbsEquality(dx, src_pa->ax - dst_pa->ax);
            model.AddAbsEquality(dy, src_pa->ay - dst_pa->ay);
            stream_lengths[s_idx] = dx + dy;
            stream_dist += stream_lengths[s_idx];

            if (minimize_wiring)
            {
                // Keep dedicated waste treatment local so its pipe needs only one tile.
                const auto waste = plan.disposal.find(s.item);
                const bool dedicated_waste = waste != plan.disposal.end() &&
                    entities[s.dst_entity].type == waste->second.first->name &&
                    std::abs(s.rate - entities[s.dst_entity].input_rates.at(s.item)) < 1e-8;
                if (dedicated_waste)
                    model.AddEquality(dx + dy, 0);
                if (entities[s.src_entity].pipe_limit_per_minute > 0)
                    metered_dist += dx + dy;
            }

            // Both ports of one stream may face the same access tile.
            const auto separate = model.NewBoolVar();
            model.AddEquality(dx + dy, 0).OnlyEnforceIf(separate.Not());
            model.AddGreaterThan(dx + dy, 0).OnlyEnforceIf(separate);
            auto source_access = model.TrueVar();
            auto destination_access = separate;
            if (s.fixed_path.empty() &&
                allows_adjacent_pipe_connection(s.phase, entities[s.src_entity].type,
                                                 entities[s.dst_entity].type))
            {
                // A control port can dock against a facing facility port with no pipe tile.
                const auto adjacent = model.NewBoolVar();
                model.AddEquality(src_pa->ax, dst_pa->x).OnlyEnforceIf(adjacent);
                model.AddEquality(src_pa->ay, dst_pa->y).OnlyEnforceIf(adjacent);
                model.AddEquality(dst_pa->ax, src_pa->x).OnlyEnforceIf(adjacent);
                model.AddEquality(dst_pa->ay, src_pa->y).OnlyEnforceIf(adjacent);
                direct_connections += adjacent;
                source_access = adjacent.Not();
                destination_access = model.NewBoolVar();
                model.AddBoolAnd({separate, source_access}).OnlyEnforceIf(destination_access);
                model.AddBoolOr({separate.Not(), adjacent, destination_access});
            }
            no_overlap.AddRectangle(
                model.NewOptionalFixedSizeIntervalVar(src_pa->ax, 1, source_access),
                model.NewOptionalFixedSizeIntervalVar(src_pa->ay, 1, source_access));
            no_overlap.AddRectangle(
                model.NewOptionalFixedSizeIntervalVar(dst_pa->ax, 1, destination_access),
                model.NewOptionalFixedSizeIntervalVar(dst_pa->ay, 1, destination_access));
        }
    }

    // Objective: prioritize compact bounding box and wirelength
    if (minimize_wiring)
        model.Minimize(stream_dist + metered_dist * 8 - direct_connections * 18);
    else if (!feasibility_only)
    {
        LinearExpr footprint = (bbox_w + bbox_h) * (columns ? 10 : 100);
        if (problem.anchored)
        {
            const auto longest_side = model.NewIntVar(Domain(1, std::max(grid_w, grid_h)));
            model.AddMaxEquality(longest_side, {bbox_w, bbox_h});
            footprint += longest_side * 30;
        }
        model.Minimize(footprint + (stream_dist - direct_connections * 2) *
                                      (columns ? 20 : staged ? 25 : 5));
    }

    if (complex_network && !standalone_plant && !staged && !problem.anchored)
    {
        // Feed CP-SAT a spacious shelf layout ordered by material dependency.
        // It remains a hint: all placement and access constraints are still checked.
        std::function<int(const std::string &, std::set<std::string>)> depth;
        depth = [&](const std::string &item, std::set<std::string> path) -> int
        {
            if (depot_input(item) || !path.insert(item).second)
                return 0;
            int value = 0;
            for (const auto &step : plan.steps)
                if (step.recipe->products.front().item == item)
                    for (const auto &ingredient : step.recipe->ingredients)
                        value = std::max(value, depth(ingredient.item, path));
            return value + 1;
        };
        std::vector<std::pair<int, int>> hints(N, {-1, -1});
        const int primary_height =
            primary_consumer_ids.empty() ? 0 : entities[primary_consumer_ids.front()].base_h;
        const int primary_y = grid_h - 4 - primary_height;
        int primary_x = 2;
        for (const int index : primary_consumer_ids)
        {
            hints[index] = {primary_x, primary_y};
            primary_x += entities[index].base_w;
        }
        std::vector<int> order;
        for (int index = 0; index < N; ++index)
            if (!entities[index].is_unloader &&
                std::find(primary_consumer_ids.begin(), primary_consumer_ids.end(), index) ==
                    primary_consumer_ids.end())
                order.push_back(index);
        std::stable_sort(order.begin(), order.end(),
                         [&](int a, int b)
                         {
                             if (a == stash_entity_id || b == stash_entity_id)
                                 return b == stash_entity_id && a != stash_entity_id;
                             return depth(entities[a].item_produced, {}) <
                                    depth(entities[b].item_produced, {});
                         });
        std::vector<int> grouped;
        std::set<int> grouped_ids;
        for (const int index : order)
        {
            if (grouped_ids.count(index))
                continue;
            const auto &entity = entities[index];
            if (entity.loop_role != SeedLoopRole::None)
            {
                const int picker =
                    entity.loop_role == SeedLoopRole::Picker ? index : entity.loop_partner;
                const int planter = entities[picker].loop_partner;
                grouped.push_back(picker);
                grouped.push_back(planter);
                grouped_ids.insert(picker);
                grouped_ids.insert(planter);
                if (entities[picker].loop_harvest >= 0)
                {
                    const int harvest = entities[picker].loop_harvest,
                              pole = module_pylons.at(picker);
                    grouped.push_back(harvest);
                    grouped.push_back(pole);
                    grouped_ids.insert(harvest);
                    grouped_ids.insert(pole);
                }
            }
            else
            {
                grouped.push_back(index);
                grouped_ids.insert(index);
            }
        }
        order = std::move(grouped);
        int x = 2, top = primary_consumer_ids.empty() ? grid_h - 4 : primary_y - 4, row_height = 0;
        for (const int index : order)
        {
            if (hints[index].first >= 0)
                continue;
            const auto &entity = entities[index];
            if (entity.loop_role == SeedLoopRole::Picker && entity.loop_harvest >= 0)
            {
                if (x + plant_module_width > grid_w - 2 && row_height > 0)
                {
                    x = 2;
                    top -= row_height + 4;
                    row_height = 0;
                }
                hints[entity.loop_partner] = {x, top - 5};
                hints[index] = {x + 5, top - 5};
                hints[entity.loop_harvest] = {x + 10, top - 5};
                hints[module_pylons.at(index)] = {x + 9, top - 8};
                x += plant_module_width + 4;
                row_height = std::max(row_height, plant_module_height);
                continue;
            }
            const int group_width = entity.loop_role == SeedLoopRole::Picker
                                        ? entity.base_w + 4 + entities[entity.loop_partner].base_w
                                        : entity.base_w;
            if ((x + group_width > grid_w - 2 || index == stash_entity_id) && row_height > 0)
            {
                x = 2;
                top -= row_height + 4;
                row_height = 0;
            }
            hints[index] = {x, top - entity.base_h};
            x += entity.base_w + 4;
            row_height = std::max(row_height, entity.base_h);
        }
        if (std::all_of(order.begin(), order.end(),
                        [&](int index) { return hints[index].second >= 2; }))
            for (int index = 0; index < N; ++index)
                if (!entities[index].is_unloader)
                {
                    model.AddHint(posX[index], hints[index].first);
                    model.AddHint(posY[index], hints[index].second);
                }
    }

    if (minimize_wiring && streams.size() >= 40)
    {
        // Warm-start packing with a force-directed embedding of the material connections.
        std::vector<std::pair<double, double>> centers;
        const int slots = static_cast<int>(std::ceil(std::sqrt(N)));
        for (const auto &entity : entities)
        {
            if (entity.site)
                centers.emplace_back(entity.site->x + entity.base_w / 2.0,
                                     entity.site->y + entity.base_h / 2.0);
            else
                centers.emplace_back((entity.id % slots + 1.0) * grid_w / (slots + 1),
                                     (entity.id / slots + 1.0) * grid_h / (slots + 1));
        }
        for (int iteration = 0; iteration < 100; ++iteration)
        {
            std::vector<std::pair<double, double>> moves(N);
            for (const auto &stream : streams)
            {
                const int from = stream.src_entity, to = stream.dst_entity;
                const double dx = (centers[to].first - centers[from].first) * 0.06;
                const double dy = (centers[to].second - centers[from].second) * 0.06;
                moves[from].first += dx;
                moves[from].second += dy;
                moves[to].first -= dx;
                moves[to].second -= dy;
            }
            for (int a = 0; a < N; ++a)
                for (int b = a + 1; b < N; ++b)
                {
                    const double dx = centers[b].first - centers[a].first;
                    const double dy = centers[b].second - centers[a].second;
                    const double span_x = (entities[a].base_w + entities[b].base_w) / 2.0 + 3;
                    const double span_y = (entities[a].base_h + entities[b].base_h) / 2.0 + 3;
                    if (std::abs(dx) >= span_x || std::abs(dy) >= span_y)
                        continue;
                    if (span_x - std::abs(dx) < span_y - std::abs(dy))
                    {
                        const double shift = std::copysign((span_x - std::abs(dx)) * 0.5, dx);
                        moves[a].first -= shift;
                        moves[b].first += shift;
                    }
                    else
                    {
                        const double shift = std::copysign((span_y - std::abs(dy)) * 0.5, dy);
                        moves[a].second -= shift;
                        moves[b].second += shift;
                    }
                }
            for (const auto &entity : entities)
                if (!entity.site)
                {
                    const int id = entity.id;
                    centers[id].first = std::clamp(centers[id].first + moves[id].first, 0.0,
                                                   double(grid_w - 1));
                    centers[id].second = std::clamp(centers[id].second + moves[id].second, 0.0,
                                                    double(grid_h - 1));
                }
        }
        for (const auto &entity : entities)
            if (!entity.site && !entity.is_unloader && !entity.projection && !entity.array_field &&
                entity.seed_loop.empty() && entity.id != stash_entity_id)
            {
                const int id = entity.id;
                const int x = std::lround(centers[id].first - entity.base_w / 2.0);
                const int y = std::lround(centers[id].second - entity.base_h / 2.0);
                model.AddHint(posX[id], std::clamp(x, 0, std::max(0, grid_w - entity.base_w)));
                model.AddHint(posY[id], std::clamp(y, 0, std::max(0, grid_h - entity.base_h)));
            }
    }

    SatParameters params;
    const double placement_limit =
        options_.placement_seconds <= 0
            ? 0
            : (problem.anchored
                   ? std::max(options_.placement_seconds, std::clamp(N * 0.5, 10.0, 30.0))
                   : (complex_network ? std::max(options_.placement_seconds, 6.0)
                                      : options_.placement_seconds));
    params.set_max_time_in_seconds(placement_limit);
    params.set_stop_after_first_solution((feasibility_only && !minimize_wiring) ||
                                         (complex_network && !staged && !problem.anchored));
    if (feasibility_only)
    {
        params.set_cp_model_probing_level(0);
        params.set_linearization_level(0);
    }
    if (minimize_wiring)
        params.set_repair_hint(true);
    params.set_num_search_workers(8);
    params.set_random_seed(42);

    log(LogLevel::Debug, placement_name, ": placement model with ", N, " entities and ",
        streams.size(), " streams");

    const int max_conveyor_attempts = options_.max_attempts;
    int attempted_placements = 0;
    bool power_coverage_failed = false;
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::time_point::max();
    auto set_deadline = [&](double seconds)
    {
        const auto now = Clock::now();
        const std::chrono::duration<double> budget(seconds);
        deadline = budget < Clock::time_point::max() - now
                       ? now + std::chrono::duration_cast<Clock::duration>(budget)
                       : Clock::time_point::max();
    };
    if (staged || problem.anchored)
        set_deadline(placement_limit);
    std::optional<BlueprintLayout> best_layout;
    std::optional<CpModelProto> pending_repair;
    std::pair<int, int> initial_dimensions;
    IntVar placement_area;
    const int64_t area_weight = int64_t{grid_w} + grid_h + 1;
    auto footprint_score = [&](const BlueprintLayout &candidate)
    {
        const int64_t w = candidate.bounding_width, h = candidate.bounding_height;
        return std::make_tuple(w * h, candidate.belt_tiles(), w + h);
    };

    for (int attempt = 1; best_layout || attempt <= max_conveyor_attempts; ++attempt)
    {
        params.set_random_seed(42 + attempt * 17 + (plan.compact_pipe_distribution ? 101 : 0));
        const bool repairing = pending_repair.has_value();
        auto placement_model = repairing ? std::move(*pending_repair) : model.Build();
        pending_repair.reset();
        auto attempt_params = params;
        if (staged || problem.anchored || best_layout)
        {
            const double remaining = std::chrono::duration<double>(deadline - Clock::now()).count();
            if (remaining <= 0)
                break;
            // Leave time in the initial staged budget for routing and another placement.
            double candidate_time = placement_limit / 2;
            if (minimize_wiring)
                candidate_time = std::min(candidate_time, remaining * 0.75);
            else if (feasibility_only)
                candidate_time = remaining;
            else if (problem.anchored)
                candidate_time = placement_limit / (attempt == 1 ? 3 : 6);
            if (repairing)
                candidate_time = std::min(3.0, remaining / 2);
            attempt_params.set_max_time_in_seconds(best_layout ? remaining
                                                               : std::min(remaining, candidate_time));
        }
        if (repairing)
            attempt_params.set_stop_after_first_solution(false);
        Model cp_model;
        cp_model.Add(NewSatParameters(attempt_params));
        CpSolverResponse response = SolveCpModel(placement_model, &cp_model);

        if (response.status() != CpSolverStatus::OPTIMAL &&
            response.status() != CpSolverStatus::FEASIBLE)
        {
            if (response.status() == CpSolverStatus::MODEL_INVALID)
                throw std::runtime_error("Invalid blueprint model: " + response.solution_info());
            if (repairing)
                continue;
            if (best_layout)
                break;
            if (problem.anchored && response.status() == CpSolverStatus::UNKNOWN &&
                Clock::now() < deadline)
                continue;
            status_ = response.status() == CpSolverStatus::INFEASIBLE ? BlueprintStatus::Infeasible
                                                                      : BlueprintStatus::Timeout;
            log(staged ? LogLevel::Debug : LogLevel::Warning, placement_name, ": ",
                status_ == BlueprintStatus::Timeout ? "placement search timed out"
                                                    : "placement model infeasible");
            return false;
        }

        ++attempted_placements;
        layout.entities.clear();
        std::map<std::string, int> type_instance_count;
        for (int i = 0; i < N; ++i)
        {
            int rotation = 0;
            for (int r = 0; r < 4; ++r)
                if (SolutionBooleanValue(response, rotB[i][r]))
                {
                    rotation = r * 90;
                    break;
                }
            const auto &entity = entities[i];
            layout.entities.push_back(
                place_entity(entity, SolutionIntegerValue(response, posX[i]),
                             SolutionIntegerValue(response, posY[i]), rotation,
                             type_instance_count[entity.type]++));
        }

        fix_plant_paths(network, layout, standalone_plant);
        layout.blocked_tiles.assign(fixed_tiles.begin(), fixed_tiles.end());
        auto candidate_streams = streams;
        const bool mixed_crossings = plan.area && plan.area->allow_pipe_over_belt;
        auto routing = route_conveyors(layout, candidate_streams, grid_w, grid_h, deadline,
                                       options_.allow_overpasses, mixed_crossings);
        if (mixed_crossings && !routing.feasible && !routing.conflicted_stream_indices.empty() &&
            routing.conflicted_stream_indices.size() <= std::max<size_t>(3, streams.size() / 5))
        {
            auto reordered_streams = streams;
            auto retry = route_conveyors(layout, reordered_streams, grid_w, grid_h, deadline,
                                         options_.allow_overpasses, mixed_crossings,
                                         routing.conflicted_stream_indices);
            if (retry.feasible ||
                (!retry.conflicted_stream_indices.empty() &&
                 retry.conflicted_stream_indices.size() < routing.conflicted_stream_indices.size()))
            {
                candidate_streams = std::move(reordered_streams);
                routing = std::move(retry);
            }
        }
        const auto &conflicted_stream_indices = routing.conflicted_stream_indices;
        bool complete = routing.feasible;
        std::vector<std::pair<int, int>> reserved_cells;
        if (complete)
        {
            for (const auto &[x, y] : reserved_approaches)
                reserved_cells.emplace_back(SolutionIntegerValue(response, x),
                                            SolutionIntegerValue(response, y));
            reserved_cells.insert(reserved_cells.end(), fixed_tiles.begin(), fixed_tiles.end());
            if (electric_pylon_)
                complete = place_electric_pylons(layout, network, *electric_pylon_, grid_w, grid_h,
                                                 reserved_cells, deadline);
        }
        if (!complete && Clock::now() >= deadline)
            break;
        if (complete)
        {
            if (!best_layout && attempt > 1)
            {
                log(LogLevel::Debug, "Routing feasible for ", placement_name, " on attempt ",
                    attempt);
            }

            layout.product_name = blueprint_name;
            layout.depot_length = total_unloaders * unloader_width + loader_count * loader_width;
            layout.needed_climates.clear();
            layout.emitted_climates.clear();
            for (const auto &entity : entities)
                if (const auto *climate = entity.climate)
                {
                    const auto &target = layout.entities[entity.id];
                    const auto &provider = layout.entities[entity.climate_provider];
                    layout.needed_climates.push_back(
                        {climate->environment, target.x, target.y, target.width, target.height});
                    layout.emitted_climates.push_back(
                        {climate->environment, provider.x - climate->range_x,
                         provider.y - climate->range_y, provider.width + 2 * climate->range_x,
                         provider.height + 2 * climate->range_y});
                }
            const auto normalization_offset = layout.normalize();
            if (problem.anchored && options_.blueprint_size &&
                (layout.bounding_width > options_.blueprint_size->first ||
                 layout.bounding_height > options_.blueprint_size->second))
                continue;
            layout.blocked_tiles.clear();
            if (problem.anchored)
            {
                layout.fixed_area = plan.area->name;
                layout.area_origin = normalization_offset;
            }

            if (!best_layout)
            {
                set_deadline(options_.compact_seconds);
                initial_dimensions = {layout.bounding_width, layout.bounding_height};
            }
            if (!standalone_plant && !plan.area)
            {
                const auto [x, y] = normalization_offset;
                for (auto &cell : reserved_cells)
                {
                    cell.first -= x;
                    cell.second -= y;
                }
                const auto repair_deadline =
                    best_layout ? Clock::time_point::min()
                                : std::min(deadline, Clock::now() + std::chrono::seconds(1));
                compact_routed_blueprint(layout, candidate_streams, std::move(reserved_cells),
                                         repair_deadline);
            }
            if (!best_layout)
            {
                best_layout = layout;
                if (options_.compact_seconds == 0 || standalone_plant || problem.anchored)
                    break;
                params.set_stop_after_first_solution(true);
                model.ClearHints();
                model.AddLessOrEqual(bbox_w, initial_dimensions.first);
                model.AddLessOrEqual(bbox_h, initial_dimensions.second);
                for (const auto &port : port_accesses)
                {
                    model.AddLessOrEqual(min_x, port.ax);
                    model.AddLessOrEqual(min_y, port.ay);
                    model.AddGreaterThan(max_x, port.ax);
                    model.AddGreaterThan(max_y, port.ay);
                }
                // The machines and their belt endpoints give a lower bound on the routed area.
                placement_area = model.NewIntVar(Domain(total_fac_area, int64_t{grid_w} * grid_h));
                model.AddMultiplicationEquality(placement_area, {bbox_w, bbox_h});
                model.Minimize(placement_area * area_weight + bbox_w + bbox_h);
                model.AddLessOrEqual(placement_area, std::get<0>(footprint_score(*best_layout)));
            }
            else if (layout.bounding_width <= initial_dimensions.first &&
                     layout.bounding_height <= initial_dimensions.second &&
                     footprint_score(layout) < footprint_score(*best_layout))
            {
                best_layout = layout;
                model.AddLessOrEqual(placement_area, std::get<0>(footprint_score(*best_layout)));
            }
        }
        else if (routing.feasible)
        {
            power_coverage_failed = true;
            log(LogLevel::Debug, placement_name,
                ": could not place pylons for routed layout on attempt ", attempt);
        }
        else
        {
            log(LogLevel::Debug, "Routing conflict for ", placement_name, " on attempt ", attempt,
                ": ", conflicted_stream_indices.size(), " conflicted streams, ",
                SolutionIntegerValue(response, stream_dist), " tiles of Manhattan wirelength");
            if (problem.anchored && conflicted_stream_indices.size() <= 4)
                for (const int index : conflicted_stream_indices)
                {
                    const auto &stream = candidate_streams[index];
                    log(LogLevel::Debug, "  ", stream.item, " from ", entities[stream.src_entity].name,
                        " to ", entities[stream.dst_entity].name);
                }
            if (extra_row_gap && attempted_placements % 2 == 0 && attempted_placements <= 6)
                model.AddGreaterOrEqual(*extra_row_gap, attempted_placements / 2);
        }

        std::vector<BoolVar> entity_matches(N);
        std::vector<BoolVar> not_matches;
        if (minimize_wiring)
            model.ClearHints();
        for (int i = 0; i < N; ++i)
        {
            int sol_x = SolutionIntegerValue(response, posX[i]);
            int sol_y = SolutionIntegerValue(response, posY[i]);
            int sol_r = 0;
            for (int r = 0; r < 4; ++r)
            {
                if (SolutionBooleanValue(response, rotB[i][r]))
                {
                    sol_r = r;
                    break;
                }
            }

            if (minimize_wiring)
            {
                model.AddHint(posX[i], sol_x);
                model.AddHint(posY[i], sol_y);
                model.AddHint(rotB[i][sol_r], true);
            }

            BoolVar match_x = model.NewBoolVar();
            BoolVar match_y = model.NewBoolVar();
            model.AddEquality(posX[i], sol_x).OnlyEnforceIf(match_x);
            model.AddNotEqual(posX[i], sol_x).OnlyEnforceIf(match_x.Not());
            model.AddEquality(posY[i], sol_y).OnlyEnforceIf(match_y);
            model.AddNotEqual(posY[i], sol_y).OnlyEnforceIf(match_y.Not());

            BoolVar match_i = model.NewBoolVar();
            model.AddBoolAnd({match_x, match_y, rotB[i][sol_r]}).OnlyEnforceIf(match_i);
            model.AddBoolOr({match_x.Not(), match_y.Not(), rotB[i][sol_r].Not()})
                .OnlyEnforceIf(match_i.Not());

            entity_matches[i] = match_i;
            not_matches.push_back(match_i.Not());
        }

        // Global cut: forbid the exact full placement
        model.AddBoolOr(not_matches);
        if (mixed_crossings && !repairing && !routing.feasible &&
            !conflicted_stream_indices.empty() && conflicted_stream_indices.size() <= 8)
        {
            // Search around the routable part of the incumbent before starting another placement.
            std::set<int> movable;
            std::vector<std::pair<int, int>> conflict_access;
            const auto collect_access = [&](int id, bool is_input, int port)
            {
                movable.insert(id);
                if (const auto *access = find_access(id, is_input, port))
                    conflict_access.emplace_back(SolutionIntegerValue(response, access->ax),
                                                 SolutionIntegerValue(response, access->ay));
            };
            for (const int index : conflicted_stream_indices)
            {
                const auto &stream = candidate_streams[index];
                collect_access(stream.src_entity, false, stream.src_port_idx);
                collect_access(stream.dst_entity, true, stream.dst_port_idx);
            }
            for (int i = 0; i < N; ++i)
            {
                const auto &entity = layout.entities[i];
                if (std::any_of(conflict_access.begin(), conflict_access.end(), [&](const auto &cell)
                    {
                        const auto [x, y] = cell;
                        const int dx = x - std::clamp(x, entity.x, entity.x + entity.width - 1);
                        const int dy = y - std::clamp(y, entity.y, entity.y + entity.height - 1);
                        return std::abs(dx) + std::abs(dy) <= 2;
                    }))
                    movable.insert(i);
            }
            if (movable.size() < entities.size())
            {
                CpModelBuilder repair;
                *repair.MutableProto() = model.Build();
                for (int i = 0; i < N; ++i)
                    if (!movable.count(i))
                        repair.AddEquality(entity_matches[i], 1);
                LinearExpr congested_length;
                for (const int index : conflicted_stream_indices)
                    congested_length += stream_lengths[index];
                repair.Minimize(stream_dist + congested_length * 10 - direct_connections * 2);
                pending_repair = repair.Build();
                log(LogLevel::Debug, placement_name, ": repairing placement around ",
                    conflicted_stream_indices.size(), " conflicted streams with up to ",
                    movable.size(), " movable facilities");
            }
        }
        if (complete || problem.anchored)
            continue;

        // Targeted cuts on conflicted streams (Recommendation 5: Relative displacement cuts)
        for (int s_idx : conflicted_stream_indices)
        {
            int u = streams[s_idx].src_entity;
            int v = streams[s_idx].dst_entity;
            if (u >= 0 && u < N && v >= 0 && v < N)
            {
                // Absolute placement cut
                model.AddBoolOr({entity_matches[u].Not(), entity_matches[v].Not()});

                // Relative displacement cut: forbid relative delta (dx, dy) and rotations
                int sol_xu = SolutionIntegerValue(response, posX[u]);
                int sol_yu = SolutionIntegerValue(response, posY[u]);
                int sol_xv = SolutionIntegerValue(response, posX[v]);
                int sol_yv = SolutionIntegerValue(response, posY[v]);
                int dx_star = sol_xu - sol_xv;
                int dy_star = sol_yu - sol_yv;

                int ru = 0, rv = 0;
                for (int r = 0; r < 4; ++r)
                {
                    if (SolutionBooleanValue(response, rotB[u][r]))
                        ru = r;
                    if (SolutionBooleanValue(response, rotB[v][r]))
                        rv = r;
                }

                LinearExpr diff_x = posX[u] - posX[v];
                LinearExpr diff_y = posY[u] - posY[v];
                BoolVar match_dx = model.NewBoolVar();
                BoolVar match_dy = model.NewBoolVar();
                model.AddEquality(diff_x, dx_star).OnlyEnforceIf(match_dx);
                model.AddNotEqual(diff_x, dx_star).OnlyEnforceIf(match_dx.Not());
                model.AddEquality(diff_y, dy_star).OnlyEnforceIf(match_dy);
                model.AddNotEqual(diff_y, dy_star).OnlyEnforceIf(match_dy.Not());

                model.AddBoolOr(
                    {match_dx.Not(), match_dy.Not(), rotB[u][ru].Not(), rotB[v][rv].Not()});
            }
        }

        // Pairwise cuts for streams sharing a conflicted cell.
        for (const auto &s_indices : routing.conflict_groups)
        {
            if (s_indices.size() >= 2)
            {
                int u1 = streams[s_indices[0]].src_entity;
                int v1 = streams[s_indices[0]].dst_entity;
                int u2 = streams[s_indices[1]].src_entity;
                int v2 = streams[s_indices[1]].dst_entity;
                std::vector<BoolVar> cut_terms;
                if (u1 >= 0 && u1 < N)
                    cut_terms.push_back(entity_matches[u1].Not());
                if (v1 >= 0 && v1 < N)
                    cut_terms.push_back(entity_matches[v1].Not());
                if (u2 >= 0 && u2 < N)
                    cut_terms.push_back(entity_matches[u2].Not());
                if (v2 >= 0 && v2 < N)
                    cut_terms.push_back(entity_matches[v2].Not());
                if (!cut_terms.empty())
                {
                    model.AddBoolOr(cut_terms);
                }
            }
        }
    }

    if (best_layout)
    {
        layout = std::move(*best_layout);
        if (initial_dimensions.first > 0 &&
            initial_dimensions != std::make_pair(layout.bounding_width, layout.bounding_height))
            log(LogLevel::Info, blueprint_name, ": compacted blueprint from ",
                initial_dimensions.first, " x ", initial_dimensions.second, " to ",
                layout.bounding_width, " x ", layout.bounding_height);
        return true;
    }

    if (attempted_placements == 0)
    {
        status_ = BlueprintStatus::Timeout;
        log(staged ? LogLevel::Debug : LogLevel::Warning, placement_name,
            ": placement search timed out");
        return false;
    }
    status_ = BlueprintStatus::RoutingExhausted;
    log(staged ? LogLevel::Debug : LogLevel::Warning, placement_name,
        power_coverage_failed ? ": routing and power coverage search exhausted after "
                              : ": routing search exhausted after ",
        attempted_placements, " placements");
    return false;
}

} // namespace aic
