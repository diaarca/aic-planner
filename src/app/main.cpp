#include "aic-planner/app/cli.hpp"
#include "aic-planner/blueprint/blueprint_solver.hpp"
#include "aic-planner/data/dataset.hpp"
#include "aic-planner/logging.hpp"
#include "aic-planner/output/enkad_export.hpp"
#include "aic-planner/profiling.hpp"
#include "aic-planner/regional/solver.hpp"
#include <algorithm>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace aic;

constexpr auto profile_log_level = LogLevel::Info;

void select_target(Dataset &data, const CliOptions &options, const RecipeGraph &graph, bool wuling)
{
    if (options.target.empty())
        return;
    if (options.target_kind == TargetKind::SaleProduct)
    {
        const auto target_name = data.item_name(options.target);
        const auto found =
            std::find_if(data.products.begin(), data.products.end(),
                         [&](const Product &product) { return product.name == target_name; });
        if (found == data.products.end())
            throw std::invalid_argument("Unknown sale product: " + options.target);
        data.products = {*found};
    }
    else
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
}

void validate_production(const Dataset &data, const std::vector<const Area *> &area_contexts,
                         bool depot_plants, bool depot_components, bool wuling, PlannerProfile *profile)
{
    const auto validate_plan = [&](const auto &validate, const Product &product, const Area *area,
                                   std::set<std::string> active) -> void
    {
        if (!active.insert(product.name).second)
            throw std::invalid_argument("Cyclic Depot dependency for " + product.name);
        const RecipeGraph candidate(data.facilities, data.region.resources, data.automatic_recipes,
                                    area, profile);
        const auto inputs =
            product.rebuilding && !depot_components
                ? std::set<std::string>{}
                : candidate.depot_inputs_for(product.name, depot_components ? &data.areas : nullptr);
        ProductionPlan plan;
        try
        {
            plan = candidate.plan_target(product.name, {}, depot_plants, false,
                                         depot_components ? inputs : std::set<std::string>{});
        }
        catch (const std::invalid_argument &)
        {
            if (depot_components || inputs.empty())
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
}

struct BlueprintPortfolio
{
    std::vector<Product> products;
    std::map<std::string, BlueprintLayout> layouts;
    bool blueprints_complete = false;
    bool exports_complete = false;
};

BlueprintPortfolio generate_blueprints(const Dataset &data, const CliOptions &options,
                                       const std::vector<const Area *> &area_contexts, bool wuling,
                                       bool depot_components, PlannerProfile *profile)
{
    BlueprintOptions blueprint_options;
    blueprint_options.automatic_recipes = data.automatic_recipes;
    blueprint_options.placement_seconds = options.placement_seconds;
    blueprint_options.compact_seconds = options.compact_seconds;
    blueprint_options.compaction = options.compaction_algorithm.value_or(
        wuling ? CompactionAlgorithm::ConstraintGraph : CompactionAlgorithm::LineDeletion);
    blueprint_options.routing = options.routing_algorithm.value_or(
        wuling ? RoutingAlgorithm::Hybrid : RoutingAlgorithm::Pathfinder);
    blueprint_options.allow_overpasses = options.enkad_directory.empty();
    blueprint_options.blueprint_size = options.blueprint_size;
    blueprint_options.show_recipe_graph = options.show_recipe_graph;
    blueprint_options.show_production_network = options.show_production_network;
    blueprint_options.profile = profile;
    blueprint_options.depot_plants = options.depot_plants.value_or(true);
    blueprint_options.depot_components = depot_components;
    blueprint_options.algorithm = options.blueprint_algorithm.value_or(
        wuling ? BlueprintAlgorithm::Greedy : BlueprintAlgorithm::RowExpansion);
    if (wuling && blueprint_options.algorithm == BlueprintAlgorithm::RowExpansion)
        throw std::invalid_argument("Wuling requires placement with area-local logistics");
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
    std::set<std::string> generated;
    BlueprintPortfolio portfolio;
    log(LogLevel::Info, "Generating factory blueprints for ", data.products.size(),
        " product candidates");
    if (options.blueprint_size)
        log(LogLevel::Info, "Blueprint placement limit: ", options.blueprint_size->first, " x ",
            options.blueprint_size->second);
    const auto generate = [&](const Product &target, bool reuse_only)
    {
        bool target_exported = false;
        const auto save = [&](Product product, BlueprintLayout layout, const Area *area)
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
                for (const auto &[item, rate] : product.area_supply_rates)
                    log(LogLevel::Info, product.layout_key(), ": supply ", rate, " x ", item,
                        " per minute from area conduits per factory");
            }
            else if (new_target)
                log(LogLevel::Info, "Blueprint progress: ", generated.size(), "/",
                    requested_blueprints);
            if (options.show_blueprints)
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
            auto sites = std::move(layout.alternate_sites);
            for (size_t site = 0; site < sites.size(); ++site)
            {
                auto alternate = layout;
                alternate.rotate(sites[site].rotation);
                alternate.bind_to_area(*area, sites[site].origin);
                auto candidate = product;
                candidate.site_variant = static_cast<int>(site) + 1;
                portfolio.layouts.emplace(candidate.layout_key(), std::move(alternate));
                portfolio.products.push_back(std::move(candidate));
            }
            portfolio.layouts.emplace(product.layout_key(), std::move(layout));
            portfolio.products.push_back(std::move(product));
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
                    log(LogLevel::Warning, "Skipping ", product.layout_key(), ": ", error.what());
                continue;
            }
            save(product, std::move(layout), area_contexts[index]);
            if (wuling && !reuse_only)
                for (auto &[candidate, alternative] :
                     blueprint_solvers[index]->solve_alternatives(product))
                    save(std::move(candidate), std::move(alternative), area_contexts[index]);
        }
    };
    for (const auto &target : data.products)
        generate(target, false);
    for (const auto &target : data.products)
        if (!generated.count(target.layout_key()))
            generate(target, true);

    std::set<std::string> attempted_suppliers;
    for (size_t i = 0; i < portfolio.products.size(); ++i)
    {
        std::map<std::string, bool> required;
        const auto &product = portfolio.products[i];
        for (const auto &[plant, rate] : product.depot_plant_rates)
            required[plant] = true;
        for (const auto &[item, rate] : product.depot_intermediate_rates)
            required.try_emplace(item, false);
        for (const auto &[item, plant_loop] : required)
            if (!generated.count(item) && attempted_suppliers.insert(item).second)
            {
                Product supplier;
                const auto sale_target =
                    std::find_if(data.products.begin(), data.products.end(),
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
    if (portfolio.products.empty() && options.minimum_production.empty())
        throw std::runtime_error("No supported, successfully routed target blueprints");
    portfolio.blueprints_complete = generated.size() == requested_blueprints;
    portfolio.exports_complete =
        options.enkad_directory.empty() || exported == requested_blueprints;
    if (!options.enkad_directory.empty())
        log(portfolio.exports_complete ? LogLevel::Info : LogLevel::Warning,
            "EnKAD blueprints exported: ", exported, "/", requested_blueprints);
    return portfolio;
}

bool solve_region(const Dataset &data, const CliOptions &options,
                  const BlueprintPortfolio &portfolio, std::map<std::string, int> minimum_production,
                  PlannerProfile *profile)
{
    std::map<std::string, double> facility_powers;
    for (const auto &facility : data.facilities)
        facility_powers[facility.name] = facility.power;
    log(LogLevel::Info, "Optimizing regional production");
    Solver solver(portfolio.products, data.region.resources, data.areas, data.fuels,
                  facility_powers, data.region, std::move(minimum_production));
    solver.set_blueprint_layouts(portfolio.layouts);
    solver.set_time_limit(options.solve_seconds);
    solver.set_render_layouts(options.show_blueprints);
    return solver.solve(profile) && portfolio.exports_complete;
}

void report_profile(const PlannerProfile &profile)
{
    using Duration = PlannerProfile::Clock::duration;
    const auto total = PlannerProfile::Clock::now() - profile.started;
    const auto report = [](const char *name, std::optional<Duration> elapsed)
    {
        if (elapsed)
        {
            const auto seconds = std::chrono::duration<double>(*elapsed).count();
            log(profile_log_level, "Profile | ", name, " | ", std::fixed, std::setprecision(6),
                seconds, " s");
        }
        else
            log(profile_log_level, "Profile | ", name, " | skipped");
    };
    report("Dataset extraction", profile[ProfileStage::Dataset]);
    report("Recipe graph generation", profile[ProfileStage::RecipeGraph]);
    report("Production network generation", profile[ProfileStage::ProductionNetwork]);
    const auto blueprint = profile[ProfileStage::Blueprint];
    report("Blueprint generation", blueprint);
    if (blueprint)
    {
        auto remaining = *blueprint;
        const auto report_detail = [&](const char *name, std::optional<Duration> elapsed)
        {
            report(name, elapsed);
            remaining -= elapsed.value_or(Duration{});
        };
        report_detail("  Placement model construction (CP-SAT)",
                      profile[ProfileStage::BlueprintPlacementModel]);
        const std::pair<ProfileStage, const char *> placement_stages[] = {
            {ProfileStage::BlueprintPlacementGreedy, "  Facility placement (greedy)"},
            {ProfileStage::BlueprintPlacementRowExpansion, "  Facility placement (row-expansion)"},
            {ProfileStage::BlueprintPlacementCpSatGrouped, "  Facility placement (cp-sat-grouped)"},
            {ProfileStage::BlueprintPlacementCpSatCompactProbe,
             "  Facility placement (CP-SAT compact probe)"},
            {ProfileStage::BlueprintPlacementCpSat, "  Facility placement (cp-sat)"},
        };
        bool placement_measured = false;
        for (const auto &[stage, name] : placement_stages)
            if (const auto elapsed = profile[stage])
            {
                report_detail(name, elapsed);
                placement_measured = true;
            }
        if (!placement_measured)
            report("  Facility placement", std::nullopt);

        const std::pair<ProfileStage, const char *> stages[] = {
            {ProfileStage::BlueprintRouting, profile.hybrid_calls ? "  Candidate routing (hybrid)"
                                                                 : "  Candidate routing (pathfinder)"},
            {ProfileStage::BlueprintPowerCoverage, "  Power coverage"},
            {ProfileStage::BlueprintCompaction, "  Compaction (line-deletion)"},
            {ProfileStage::BlueprintCompactionDestroyRepair, "  Compaction (destroy-repair)"},
            {ProfileStage::BlueprintCompactionConstraintGraph, "  Compaction (constraint-graph)"},
            {ProfileStage::BlueprintCompactionRouting, "  Compaction routing (line-deletion)"},
            {ProfileStage::BlueprintCompactionDestroyRepairRouting,
             "  Compaction routing (destroy-repair)"},
            {ProfileStage::BlueprintCompactionConstraintGraphRouting,
             "  Compaction routing (constraint-graph)"},
            {ProfileStage::BlueprintLayout, "  Layout assembly"},
            {ProfileStage::BlueprintCache, "  Layout cache"},
        };
        for (const auto &[stage, name] : stages)
        {
            auto elapsed = profile[stage];
            // Report compaction repair routing in its own row.
            if (stage == ProfileStage::BlueprintCompaction && elapsed)
                *elapsed -= profile[ProfileStage::BlueprintCompactionRouting].value_or(Duration{});
            report_detail(name, elapsed);
        }
        report("  Other blueprint work", remaining);
        if (profile.hybrid_calls)
            log(profile_log_level, "Profile | Hybrid routing | ", profile.hybrid_calls,
                " calls, ", profile.cut_rejections, " cut rejections, ", profile.pattern_routes,
                " pattern routes, ", profile.joint_successes, "/", profile.joint_repairs,
                " successful joint repairs");
    }
    report("Global regional optimization", profile[ProfileStage::Regional]);
    report("Total planner runtime", total);
}
int run_planner(const CliOptions &options, PlannerProfile *profile)
{
    Dataset data = measure_stage(profile, ProfileStage::Dataset,
                                 [&] { return Dataset::load(options.folder); });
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
                      area_contexts.empty() ? nullptr : area_contexts.front(), profile);
    select_target(data, options, graph, wuling);
    std::map<std::string, int> minimum_production;
    for (const auto &[target, rate] : options.minimum_production)
    {
        const auto name = data.item_name(target);
        if (std::none_of(data.products.begin(), data.products.end(),
                         [&](const Product &product) { return product.name == name; }))
            throw std::invalid_argument("Unknown sale product for --min-production: " + target);
        if (!minimum_production.emplace(name, rate).second)
            throw std::invalid_argument("Duplicate --min-production target: " + name);
    }
    if (options.command == Command::ListSeedLoops)
    {
        std::cout << "Seed output | Starter flower type\n";
        for (const auto &loop : graph.seed_loops())
            std::cout << loop.seed << " | " << loop.flower << '\n';
        return 0;
    }
    if (options.command == Command::ListProducts)
    {
        std::cout << "Sellable products (price per item"
                  << (data.region.currency.empty() ? "" : ", " + data.region.currency) << ")\n";
        for (const auto &product : data.products)
            std::cout << product.name << ": " << product.value << '\n';
        return 0;
    }
    const bool depot_components = options.depot_components.value_or(wuling);
    if (depot_components && !wuling)
        throw std::invalid_argument("--depot-components requires Wuling Depot Bus logistics");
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
        validate_production(data, area_contexts, options.depot_plants.value_or(true),
                            depot_components, wuling, profile);
        return 0;
    }
    const auto portfolio =
        generate_blueprints(data, options, area_contexts, wuling, depot_components, profile);
    if (options.blueprints_only)
        return portfolio.blueprints_complete && portfolio.exports_complete ? 0 : 1;
    return solve_region(data, options, portfolio, std::move(minimum_production), profile) ? 0 : 1;
}
} // namespace

int main(int argc, char *argv[])
{
    using namespace aic;
    std::optional<PlannerProfile> profile;
    int exit_code = 1;
    try
    {
        const auto options = parse_cli(argc, argv);
        log_level = options.verbosity;
        if (options.command == Command::Help)
        {
            std::cout << cli_usage();
            return 0;
        }
        if (options.profile && log_level >= profile_log_level)
            profile.emplace();
        exit_code = run_planner(options, profile ? &*profile : nullptr);
    }
    catch (const std::exception &error)
    {
        log(LogLevel::Error, error.what());
    }
    if (profile)
        report_profile(*profile);
    return exit_code;
}
