#include "aic-planner/blueprint/blueprint_solver.hpp"
#include "aic-planner/app/cli.hpp"
#include "aic-planner/data/dataset.hpp"
#include "aic-planner/output/enkad_export.hpp"
#include "aic-planner/logging.hpp"
#include "aic-planner/regional/solver.hpp"
#include <algorithm>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>

int main(int argc, char *argv[])
{
    using namespace aic;
    try
    {
        const auto options = parse_cli(argc, argv);
        log_level = options.verbosity;
        if (options.command == Command::Help)
        {
            std::cout << cli_usage();
            return 0;
        }
        Dataset data = Dataset::load(options.folder);
        if (!options.target.empty() && options.target_kind == TargetKind::SaleProduct)
        {
            const auto target_name = data.item_name(options.target);
            const auto found = std::find_if(data.products.begin(), data.products.end(),
                                            [&](const Product &product)
                                            { return product.name == target_name; });
            if (found == data.products.end())
                throw std::invalid_argument("Unknown sale product: " + options.target);
            data.products = {*found};
        }
        const bool wuling = data.region.market_region == "domain_2";
        const auto configured_area = [](const Area &area)
        { return area.pac_width > 0 && area.pac_height > 0; };
        std::vector<const Area *> area_contexts;
        if (wuling)
            for (const auto &area : data.areas)
                if (configured_area(area))
                    area_contexts.push_back(&area);
        if (!wuling)
            area_contexts.push_back(nullptr);
        RecipeGraph graph(data.facilities, data.region.resources, data.automatic_recipes,
                          area_contexts.empty() ? nullptr : area_contexts.front());
        if (options.command == Command::ListSeedLoops)
        {
            std::cout << "Seed output | Starter flower type\n";
            for (const auto &loop : graph.seed_loops())
                std::cout << loop.seed << " | " << loop.flower << '\n';
            return 0;
        }
        if (!options.target.empty() && options.target_kind != TargetKind::SaleProduct)
        {
            const auto loops = graph.seed_loops();
            const auto found = std::find_if(
                loops.begin(), loops.end(),
                [&](const SeedLoopSpec &loop) {
                    return options.target ==
                           (options.target_kind == TargetKind::Plant ? loop.flower : loop.seed);
                });
            if (found == loops.end())
                throw std::invalid_argument("Unknown plant/seed loop; use --list-seed-loops");
            Product target;
            target.name = options.target;
            target.internal_supply_only = wuling && options.target_kind == TargetKind::Plant &&
                                          options.depot_plants.value_or(true);
            data.products = {target};
        }
        if (options.command == Command::ListProducts)
        {
            std::cout << "Sellable products (price per item"
                      << (data.region.currency.empty() ? "" : ", " + data.region.currency) << ")\n";
            for (const auto &product : data.products)
                std::cout << product.name << ": " << product.value << '\n';
            return 0;
        }
        if (area_contexts.empty())
            throw std::invalid_argument(
                "Wuling areas.json needs an area with pac_width and pac_height");
        if (wuling && data.region.storage <= 0)
            throw std::invalid_argument("Wuling region.json needs a positive storage value");
        if (wuling && !data.region.base_power_configured)
            throw std::invalid_argument("Wuling region.json needs an explicit base_power value");
        if (!options.target.empty())
            data.region.rebuilding_orders.clear();
        for (const auto &order : data.region.rebuilding_orders)
        {
            Product target;
            target.name = order.first;
            target.rebuilding = true;
            data.products.push_back(std::move(target));
        }
        if (options.command == Command::Validate)
        {
            const bool depot_plants = options.depot_plants.value_or(true);
            const auto validate_plan = [&](const auto &validate, const Product &product,
                                           const Area *area, std::set<std::string> active) -> void
            {
                if (!active.insert(product.name).second)
                    throw std::invalid_argument("Cyclic Depot dependency for " + product.name);
                const RecipeGraph candidate(data.facilities, data.region.resources,
                                            data.automatic_recipes, area);
                const auto inputs = product.rebuilding ? std::set<std::string>{}
                                                       : candidate.depot_inputs_for(product.name);
                ProductionPlan plan;
                try
                {
                    plan = candidate.plan_target(product.name, {}, depot_plants);
                }
                catch (const std::invalid_argument &)
                {
                    if (inputs.empty())
                        throw;
                    plan = candidate.plan_target(product.name, {}, depot_plants, false, inputs);
                }
                auto suppliers = plan.depot_intermediates;
                suppliers.insert(plan.depot_plants.begin(), plan.depot_plants.end());
                for (const auto &item : suppliers)
                {
                    Product supplier;
                    supplier.name = item;
                    bool found = false;
                    for (const auto *supplier_area : area_contexts)
                    {
                        try
                        {
                            validate(validate, supplier, supplier_area, active);
                            found = true;
                            break;
                        }
                        catch (const std::invalid_argument &)
                        {
                            continue;
                        }
                    }
                    if (!found)
                        throw std::invalid_argument("No balanced Depot supplier for '" + item + "'");
                }
            };
            size_t supported = 0;
            for (const auto &product : data.products)
            {
                bool feasible = false;
                for (const auto *area : area_contexts)
                {
                    if (product.rebuilding && (!area || !area->rebuilding_port))
                        continue;
                    try
                    {
                        validate_plan(validate_plan, product, area, {});
                        feasible = true;
                        break;
                    }
                    catch (const std::invalid_argument &error)
                    {
                        if (!data.automatic_recipes && !wuling)
                            throw;
                        log(LogLevel::Warning, product.name, area ? " in " + area->name : "", ": ",
                            error.what());
                    }
                }
                supported += feasible;
            }
            log(LogLevel::Info, supported, " of ", data.products.size(),
                " targets have balanced production plans");
            log(LogLevel::Info, "Dataset valid; supported target dependencies checked");
            return 0;
        }
        std::map<std::string, double> facility_powers;
        for (const auto &facility : data.facilities)
            facility_powers[facility.name] = facility.power;
        BlueprintOptions blueprint_options;
        blueprint_options.automatic_recipes = data.automatic_recipes;
        blueprint_options.placement_seconds = options.placement_seconds;
        blueprint_options.compact_seconds = options.compact_seconds;
        blueprint_options.allow_overpasses = options.enkad_directory.empty();
        blueprint_options.blueprint_size = options.blueprint_size;
        blueprint_options.show_recipe_graph = options.show_recipe_graph;
        blueprint_options.show_production_network = options.show_production_network;
        blueprint_options.depot_plants = options.depot_plants.value_or(true);
        blueprint_options.algorithm = options.blueprint_algorithm.value_or(
            wuling ? BlueprintAlgorithm::CpSatGrouped : BlueprintAlgorithm::RowExpansion);
        if (wuling && blueprint_options.algorithm == BlueprintAlgorithm::RowExpansion)
            throw std::invalid_argument("Wuling requires CP-SAT placement");
        std::vector<std::unique_ptr<BlueprintSolver>> blueprint_solvers;
        for (const auto *area : area_contexts)
        {
            blueprint_options.local_area = area;
            blueprint_solvers.push_back(std::make_unique<BlueprintSolver>(
                data.facilities, data.region.resources, data.areas, blueprint_options,
                blueprint_solvers.empty() ? nullptr : blueprint_solvers.front().get()));
        }
        if (!options.enkad_directory.empty())
            std::filesystem::create_directories(options.enkad_directory);
        size_t exported = 0;
        size_t requested_blueprints = data.products.size();
        const bool inspect_blueprints = options.blueprints_only || !options.target.empty();
        const bool show_blueprints = !options.no_layouts &&
                                     (options.show_blueprints || inspect_blueprints);
        std::set<std::string> generated;
        std::vector<Product> producible_products;
        std::map<std::string, BlueprintLayout> layouts;
        log(LogLevel::Info, "Generating factory blueprints for ", data.products.size(),
            " product candidates");
        if (options.blueprint_size)
            log(LogLevel::Info, "Blueprint placement limit: ", options.blueprint_size->first, " x ",
                options.blueprint_size->second);
        const auto generate = [&](const Product &target, bool reuse_only)
        {
            bool target_exported = false;
            const auto save = [&](Product product, BlueprintLayout layout)
            {
                const bool new_target = generated.insert(target.layout_key()).second;
                if (inspect_blueprints)
                {
                    log(LogLevel::Info, "Blueprint generated for ", product.layout_key(), " at ",
                        layout.output_per_minute, " units/min");
                    for (const auto &[plant, rate] : product.depot_plant_rates)
                        log(LogLevel::Info, product.name, ": unload ", rate, " x ", plant,
                            " per minute from the depot per factory");
                    for (const auto &[item, rate] : product.depot_intermediate_rates)
                        log(LogLevel::Info, product.layout_key(), ": unload ", rate, " x ", item,
                            " per minute from the depot per factory");
                }
                else if (new_target)
                    log(LogLevel::Info, "Blueprint progress: ", generated.size(), "/",
                        requested_blueprints);
                if (show_blueprints)
                {
                    layout.print();
                    std::cout.flush();
                }
                if (!options.enkad_directory.empty() && !target_exported)
                    try
                    {
                        const auto destination =
                            write_enkad_blueprint(options.enkad_directory, layout, data.facilities);
                        ++exported;
                        target_exported = true;
                        log(LogLevel::Info, "EnKAD export: ", destination.string());
                    }
                    catch (const std::exception &error)
                    {
                        log(LogLevel::Error, "Could not export ", product.name, ": ", error.what());
                    }
                layouts.emplace(product.layout_key(), std::move(layout));
                producible_products.push_back(std::move(product));
            };
            for (size_t index = 0; index < blueprint_solvers.size(); ++index)
            {
                auto product = target;
                if (const auto *area = area_contexts[index])
                    product.candidate_area = area->name;
                BlueprintLayout layout;
                try
                {
                    if (!blueprint_solvers[index]->solve(product, layout, reuse_only))
                        continue;
                }
                catch (const std::invalid_argument &error)
                {
                    if (!reuse_only)
                        log(LogLevel::Warning, "Skipping ", product.layout_key(), ": ",
                            error.what());
                    continue;
                }
                save(product, std::move(layout));
                if (wuling && !reuse_only)
                    for (auto &[candidate, alternative] : blueprint_solvers[index]->solve_alternatives(product))
                        save(std::move(candidate), std::move(alternative));
            }
        };
        for (const auto &target : data.products)
            generate(target, false);
        for (const auto &target : data.products)
            if (!generated.count(target.layout_key()))
                generate(target, true);

        std::set<std::string> attempted_suppliers;
        for (size_t i = 0; i < producible_products.size(); ++i)
        {
            std::map<std::string, bool> required;
            const auto &product = producible_products[i];
            for (const auto &[plant, rate] : product.depot_plant_rates)
                required[plant] = true;
            for (const auto &[item, rate] : product.depot_intermediate_rates)
                required.try_emplace(item, false);
            for (const auto &[item, plant_loop] : required)
                if (!generated.count(item) && attempted_suppliers.insert(item).second)
                {
                    Product supplier;
                    const auto sale_target = std::find_if(
                        data.products.begin(), data.products.end(),
                        [&item_name = item](const Product &product)
                        { return !product.rebuilding && product.name == item_name; });
                    if (sale_target == data.products.end())
                    {
                        ++requested_blueprints;
                        supplier.name = item;
                        supplier.internal_supply_only = true;
                    }
                    else
                        supplier = *sale_target;
                    generate(supplier, false);
                    if (!generated.count(supplier.layout_key()))
                    {
                        if (plant_loop && !wuling)
                            throw std::runtime_error(
                                "Could not generate the required depot plant loop for " + item);
                        log(LogLevel::Warning, "Could not generate a Depot supplier for ", item);
                    }
                }
        }

        log(LogLevel::Info, "Blueprints generated: ", generated.size(), "/", requested_blueprints);
        if (producible_products.empty())
            throw std::runtime_error("No supported, successfully routed target blueprints");
        const bool blueprints_complete = generated.size() == requested_blueprints;
        const bool exports_complete =
            options.enkad_directory.empty() || exported == requested_blueprints;
        if (!options.enkad_directory.empty())
            log(exports_complete ? LogLevel::Info : LogLevel::Warning,
                "EnKAD blueprints exported: ", exported, "/", requested_blueprints);
        if (options.blueprints_only)
            return blueprints_complete && exports_complete ? 0 : 1;
        log(LogLevel::Info, "Optimizing regional production");
        Solver solver(producible_products, data.region.resources, data.areas, data.fuels,
                      facility_powers, data.region);
        solver.set_blueprint_layouts(layouts);
        solver.set_time_limit(options.solve_seconds);
        solver.set_render_layouts(!options.no_layouts);
        return solver.solve() && exports_complete ? 0 : 1;
    }
    catch (const std::exception &error)
    {
        log(LogLevel::Error, error.what());
        return 1;
    }
}
