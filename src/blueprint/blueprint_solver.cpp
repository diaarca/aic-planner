#include "aic-planner/blueprint/blueprint_solver.hpp"
#include "aic-planner/blueprint/blueprint_compactor.hpp"
#include "aic-planner/blueprint/plant_module.hpp"
#include "aic-planner/logging.hpp"
#include "aic-planner/production/production_network.hpp"
#include "aic-planner/profiling.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>

namespace aic
{

namespace
{
struct LayoutSignature
{
    std::string key;
    std::vector<int> entity_order, stream_order;
};

std::string network_key(const ProductionPlan &plan, const std::string &target,
                        const Facility &output, const Facility &unloader)
{
    using nlohmann::json;
    // The catalog objects outlive the per-run cache and distinguish exact recipe definitions.
    const auto identity = [](const auto *entry) { return reinterpret_cast<std::uintptr_t>(entry); };
    auto steps = json::array();
    for (const auto &step : plan.steps)
        steps.push_back({identity(step.facility), identity(step.recipe), step.cycles_per_second,
                         step.instances, step.seed_loop, step.loop_role});
    auto disposal = json::array();
    for (const auto &[item, sink] : plan.disposal)
        disposal.push_back({item, identity(sink.first), sink.second});
    return json::array({target, plan.target_rate, identity(&output), identity(&unloader),
                        identity(plan.movable_conduit_outlet), identity(plan.coproduct_loader),
                        identity(plan.pipe_splitter), identity(plan.pipe_converger),
                        identity(plan.pipe_valve), plan.phases, plan.external_rates,
                        plan.coproduct_rates, plan.compact_pipe_distribution, steps, disposal})
        .dump();
}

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

std::vector<std::pair<int, int>>
compatible_origins(const BlueprintLayout &layout, const FactoryNetwork &network, const Area &area,
                   int loader_width, int grid_width, int grid_height, bool all_sites = false)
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

    std::vector<Cell> compatible;
    std::set<Cell> visited;
    for (const auto &origin : origins)
    {
        if (!visited.insert(origin).second)
            continue;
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
        if (!std::all_of(network.entities.begin(), network.entities.end(), connected) ||
            layout.overlaps_depot_bus(area.depot_bus, origin))
            continue;
        const auto contains = [&](const DepotBusPiece &piece, const Cell &cell)
        {
            return dx + cell.first >= piece.x && dx + cell.first < piece.x + piece.width &&
                   dy + cell.second >= piece.y && dy + cell.second < piece.y + piece.height;
        };
        const auto blocks_facility = [&](const DepotBusPiece &piece)
        {
            for (const auto &entity : layout.entities)
                if (dx + entity.x < piece.x + piece.width && piece.x < dx + entity.x + entity.width &&
                    dy + entity.y < piece.y + piece.height && piece.y < dy + entity.y + entity.height)
                    return true;
            return false;
        };
        if (const auto &port = area.rebuilding_port;
            port && (blocks_facility(*port) ||
                     std::any_of(layout.conveyor_cells.begin(), layout.conveyor_cells.end(),
                                 [&](const auto &entry) { return contains(*port, entry.first); })))
            continue;
        compatible.push_back(origin);
        if (!all_sites)
            break;
    }
    return compatible;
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

} // namespace

BlueprintSolver::BlueprintSolver(const std::vector<Facility> &facilities,
                                 const std::vector<Mineral> &minerals,
                                 const std::vector<Area> &areas, BlueprintOptions options,
                                 const BlueprintSolver *share_cache_with)
    : graph_(facilities, minerals, options.automatic_recipes, options.local_area, options.profile),
      options_(options), areas_(areas),
      routed_layouts_(share_cache_with && share_cache_with->options_.algorithm == options.algorithm &&
                              share_cache_with->options_.routing == options.routing &&
                              share_cache_with->options_.compaction == options.compaction &&
                              share_cache_with->options_.compact_seconds == options.compact_seconds
                          ? share_cache_with->routed_layouts_
                          : std::make_shared<LayoutCache>()),
      allocated_networks_(share_cache_with ? share_cache_with->allocated_networks_
                                           : std::make_shared<std::map<std::string, FactoryNetwork>>())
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
    const auto component_inputs =
        options_.depot_components
            ? graph_.depot_inputs_for(product.name, &areas_)
            : std::set<std::string>{};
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
            alternative = graph_.plan_target(product.name, {}, options_.depot_plants, true,
                                             component_inputs);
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
    if (!options_.depot_components && !product.rebuilding && !options_.local_area->depot_bus.empty())
    {
        const auto depot_inputs = graph_.depot_inputs_for(product.name);
        const bool shared_refinery = product.internal_supply_only && product.name == "cuprium";
        if (!depot_inputs.empty() || shared_refinery)
        {
            std::vector<int> batch_sizes{1};
            if (shared_refinery)
                batch_sizes = options_.local_area->source_limit("item_liquid_water") >= 120
                                  ? std::vector<int>{4, 2}
                                  : std::vector<int>{2};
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
            plan = graph_.plan_target(product.name, excluded, options_.depot_plants, false,
                                      component_inputs);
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
    const auto depot_inputs = options_.depot_components
                                  ? graph_.depot_inputs_for(product.name, &areas_)
                                  : base.depot_intermediates;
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
                                                 depot_inputs, 1, recipe);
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
    product.area_supply_rates.clear();
    product.coproduct_per_unit.clear();
    product.factory_facilities.clear();
    for (const auto &[item, rate] : plan.coproduct_rates)
        product.coproduct_per_unit[item] = rate / plan.target_rate;
    for (const auto &[item, rate] : plan.external_rates)
        if (plan.depot_plants.count(item))
            product.depot_plant_rates[item] = rate * 60;
        else if (plan.depot_intermediates.count(item))
            product.depot_intermediate_rates[item] = rate * 60;
        else if (plan.movable_conduit_outlet && plan.phases.at(item) != MaterialPhase::Solid)
            product.area_supply_rates[item] = rate * 60;
        else
            product.mineral_consumption[item] = rate / plan.target_rate;
    if (product.rebuilding && (!plan.area || !plan.area->rebuilding_port))
        throw std::invalid_argument("Missing areas.json rebuilding_port for " +
                                    (plan.area ? plan.area->name : blueprint_name));
    const auto *delivery = product.rebuilding ? &*plan.area->rebuilding_port : nullptr;
    const bool use_depot_loader =
        plan.area && !delivery &&
        (plan.area->output_to_depot_bus ||
         (options_.depot_components && !plan.area->depot_bus.empty() &&
          plan.phases.at(product.name) == MaterialPhase::Solid) ||
         (product.internal_supply_only && !plan.area->depot_bus.empty()));
    StageTimer network_timer(options_.profile, ProfileStage::ProductionNetwork);
    const auto &output =
        graph_.facility(delivery ? delivery->facility
                                 : (use_depot_loader ? "loader_1" : "protocol_stash"));
    const auto &unloader = graph_.facility("unloader");
    const bool reusable_network =
        plan.area && plan.movable_conduit_outlet && !delivery && !plan.disperser && !plan.projector;
    auto network = [&]
    {
        if (!reusable_network)
            return build_factory_network(plan, product.name, output, unloader, delivery);
        auto key = network_key(plan, product.name, output, unloader);
        if (const auto found = allocated_networks_->find(key); found != allocated_networks_->end())
        {
            log(LogLevel::Debug, product.layout_key(), ": reusing allocated production network");
            return found->second;
        }
        auto allocated = build_factory_network(plan, product.name, output, unloader);
        allocated_networks_->emplace(std::move(key), allocated);
        return allocated;
    }();
    if (!options_.depot_components && plan.compact_pipe_distribution &&
        plan.coproduct_rates.empty() && plan.area &&
        !plan.area->depot_bus.empty() && network.streams.size() >= 40 &&
        transfer_depot_intermediate(network, graph_.facility("loader_1"), graph_.facility("unloader")))
        log(LogLevel::Debug, blueprint_name, ": transferring ", network.streams.back().item,
            " between production stages through the Depot");
    if (plan.area && !electric_pylon_ &&
        std::any_of(network.entities.begin(), network.entities.end(),
                    [](const auto &entity) { return entity.needs_power; }))
        throw std::invalid_argument("No enabled power pylon in " + plan.area->name);
    const auto module_pylons = add_plant_pylons(network, electric_pylon_);
    network_timer.stop();
    if (!reuse_only && options_.show_production_network)
        network.print(std::cout, product.layout_key());
    const StageTimer blueprint_timer(options_.profile, ProfileStage::Blueprint);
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
        !plan.startup_stock.empty() ||
        std::any_of(plan.steps.begin(), plan.steps.end(),
                    [&](const ProductionStep &step)
                    {
                        return step.recipe->products.front().item != product.name &&
                               step.recipe->ingredients.size() > 1;
                    });

    const auto loader = std::find_if(entities.begin(), entities.end(), [](const auto &entity)
                                     { return entity.type == "loader_1"; });
    const int loader_width = loader == entities.end() ? 0 : loader->base_w;
    const auto turn_supported = [&](int rotation)
    {
        return rotation % 180 == 0 ||
               ((!electric_pylon_ ||
                 (electric_pylon_->width == electric_pylon_->height &&
                  electric_pylon_->power_range_extension->first ==
                      electric_pylon_->power_range_extension->second)) &&
                std::all_of(entities.begin(), entities.end(), [](const auto &entity)
                            { return !entity.climate || entity.climate->range_x == entity.climate->range_y; }));
    };
    auto finish = [&]
    {
        const StageTimer timer(options_.profile, ProfileStage::BlueprintLayout);
        layout.output_per_minute = plan.target_rate * 60;
        layout.startup_stock = plan.startup_stock;
        layout.coproducts_per_minute.clear();
        for (const auto &[item, rate] : plan.coproduct_rates)
            layout.coproducts_per_minute[item] = rate * 60;
        if (options_.algorithm == BlueprintAlgorithm::RowExpansion)
            add_plant_transit_stock(network, layout);
        for (const auto &stock : layout.startup_stock)
        {
            const auto &item = stock.first;
            const bool seed_feed = std::any_of(
                plan.steps.begin(), plan.steps.end(), [&](const auto &step)
                {
                    return step.facility->name == "seed_picking_unit" &&
                           std::any_of(step.recipe->ingredients.begin(), step.recipe->ingredients.end(),
                                       [&](const auto &ingredient) { return ingredient.item == item; });
                });
            log(LogLevel::Info, blueprint_name, ": initialize recycling with ", stock.second,
                " x ", item,
                seed_feed ? " in the seed-picking units (once)" : " in the recycling circuit (once)");
        }
        if (plan.area)
            for (auto &entity : layout.entities)
                entity.code = uppercase_facility_code(entity.code);
        if (electric_pylon_ && layout.entities.size() > entities.size())
            product.factory_facilities[electric_pylon_->name] +=
                layout.entities.size() - entities.size();
        if (anchored && !network.delivery && !plan.projector)
        {
            const auto add_sites = [&](const BlueprintLayout &pose, int rotation)
            {
                if (options_.blueprint_size &&
                    (pose.bounding_width > options_.blueprint_size->first ||
                     pose.bounding_height > options_.blueprint_size->second))
                    return;
                auto origins = compatible_origins(pose, network, *plan.area, loader_width,
                                                  grid_w, grid_h, true);
                // Spread choices along the bus so the regional solver can use several copies.
                std::vector<std::pair<int, int>> chosen;
                if (rotation == 0)
                    chosen.push_back(layout.area_origin);
                while (!origins.empty() && chosen.size() < 6)
                {
                    const auto separation = [&](const auto &site)
                    {
                        int nearest = grid_w + grid_h;
                        for (const auto &other : chosen)
                            nearest = std::min(nearest, std::abs(site.first - other.first) +
                                                           std::abs(site.second - other.second));
                        return nearest;
                    };
                    const auto best = std::max_element(
                        origins.begin(), origins.end(),
                        [&](const auto &a, const auto &b) { return separation(a) < separation(b); });
                    if (separation(*best) == 0)
                        break;
                    chosen.push_back(*best);
                    layout.alternate_sites.push_back({*best, rotation});
                    origins.erase(best);
                }
            };
            add_sites(layout, 0);
            for (const int rotation : {90, 180, 270})
            {
                if (!turn_supported(rotation))
                    continue;
                auto turned = layout;
                turned.rotate(rotation);
                add_sites(turned, rotation);
            }
        }
        if (plan.area)
            last_plan_ = plan;
        status_ = BlueprintStatus::Success;
        return true;
    };
    const bool cacheable = !network.delivery && !plan.projector;
    StageTimer cache_timer(cacheable ? options_.profile : nullptr, ProfileStage::BlueprintCache);
    auto signature = cacheable ? layout_signature(network, plan, grid_w, grid_h, complex_network,
                                                   standalone_plant, anchored, electric_pylon_,
                                                   options_.allow_overpasses)
                               : LayoutSignature{};
    const auto found = routed_layouts_->find(signature.key);
    const auto try_reuse = [&](const RoutedLayout &cached)
    {
        layout = cached.layout;
        const auto fits_requested_size = [&](const BlueprintLayout &pose)
        {
            return !options_.blueprint_size ||
                   (pose.bounding_width <= options_.blueprint_size->first &&
                    pose.bounding_height <= options_.blueprint_size->second);
        };
        if (!anchored && !fits_requested_size(layout))
            return false;
        for (size_t i = 0; i < signature.entity_order.size(); ++i)
            layout.entities[signature.entity_order[i]] =
                cached.layout.entities[cached.entity_order[i]];
        for (size_t i = 0; i < signature.stream_order.size(); ++i)
        {
            const int destination = signature.stream_order[i], source = cached.stream_order[i];
            layout.conveyor_paths[destination] = cached.layout.conveyor_paths[source];
            layout.path_phases[destination] = cached.layout.path_phases[source];
        }
        if (anchored)
        {
            const auto original = layout;
            bool bound = false;
            for (const int rotation : {0, 180, 90, 270})
            {
                if (!turn_supported(rotation))
                    continue;
                if (rotation)
                {
                    layout = original;
                    layout.rotate(rotation);
                }
                if (!fits_requested_size(layout))
                    continue;
                const auto origins =
                    compatible_origins(layout, network, *plan.area, loader_width, grid_w, grid_h);
                if (origins.empty())
                    continue;
                layout.bind_to_area(*plan.area, origins.front());
                bound = true;
                break;
            }
            if (!bound)
                return false;
        }
        log(LogLevel::Info, product.layout_key(), ": reusing routed layout from ",
            cached.layout.fixed_area.empty() ? "" : cached.layout.fixed_area + "/",
            cached.layout.product_name);
        layout.product_name = blueprint_name;
        relabel_layout(layout, network);
        return true;
    };
    const bool reused = cacheable && found != routed_layouts_->end() &&
                        std::any_of(found->second.begin(), found->second.end(), try_reuse);
    cache_timer.stop();
    if (reused)
        return finish();
    if (reuse_only)
        return false;

    layout = BlueprintLayout{};
    const PlacementProblem problem{
        blueprint_name, plan, module_pylons, grid_w, grid_h, complex_network, standalone_plant,
        anchored};
    if (!generate_layout(problem, network, layout))
        return false;
    if (cacheable)
    {
        const StageTimer timer(options_.profile, ProfileStage::BlueprintCache);
        (*routed_layouts_)[std::move(signature.key)].push_back(
            {layout, std::move(signature.entity_order), std::move(signature.stream_order)});
    }
    return finish();
}

bool BlueprintSolver::generate_layout(const PlacementProblem &problem, const FactoryNetwork &network,
                                      BlueprintLayout &layout)
{
    RoutedPlacement result;
    if (!place_factory(problem, network, result))
    {
        layout = std::move(result.layout);
        return false;
    }

    using Clock = std::chrono::steady_clock;
    const auto deadline_after = [](double seconds)
    {
        const auto now = Clock::now();
        const std::chrono::duration<double> budget(seconds);
        return budget < Clock::time_point::max() - now
                   ? now + std::chrono::duration_cast<Clock::duration>(budget)
                   : Clock::time_point::max();
    };
    switch (options_.compaction)
    {
    case CompactionAlgorithm::LineDeletion:
        if (!problem.plan.area && !problem.standalone_plant)
            compact_routed_blueprint(result.layout, result.streams,
                                     std::move(result.reserved_approaches),
                                     deadline_after(options_.compact_seconds), options_.profile,
                                     {options_.routing, options_.profile});
        break;
    case CompactionAlgorithm::DestroyRepair:
        compact_destroy_repair(problem, network, result,
                               deadline_after(options_.compact_seconds > 0
                                                  ? options_.compact_seconds : 0.1));
        break;
    case CompactionAlgorithm::ConstraintGraph:
        compact_constraint_graph(problem, network, result,
                                 deadline_after(options_.compact_seconds > 0
                                                    ? options_.compact_seconds : 0.1));
        break;
    case CompactionAlgorithm::None:
        break;
    }
    layout = std::move(result.layout);
    return true;
}

bool BlueprintSolver::place_factory(const PlacementProblem &problem, const FactoryNetwork &network,
                                    RoutedPlacement &result)
{
    switch (options_.algorithm)
    {
    case BlueprintAlgorithm::CpSatGrouped:
    case BlueprintAlgorithm::CpSat:
        return solve_cp_sat(problem, network, result);
    case BlueprintAlgorithm::Greedy:
        return solve_greedy(problem, network, result);
    case BlueprintAlgorithm::RowExpansion:
        if (problem.plan.area)
            throw std::invalid_argument("Row expansion requires a blueprint without area-local logistics");
        return solve_row_expansion(problem, network, result);
    }
    throw std::invalid_argument("Unknown blueprint algorithm");
}

} // namespace aic
