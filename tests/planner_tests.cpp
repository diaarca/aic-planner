#include "aic-planner/blueprint/blueprint_compactor.hpp"
#include "aic-planner/blueprint/conveyor_router.hpp"
#include "aic-planner/blueprint/blueprint_solver.hpp"
#include "aic-planner/app/cli.hpp"
#include "aic-planner/data/dataset.hpp"
#include "aic-planner/output/enkad_export.hpp"
#include "aic-planner/logging.hpp"
#include "aic-planner/production/production_network.hpp"
#include "aic-planner/profiling.hpp"
#include "aic-planner/regional/solver.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>

using namespace aic;
void check(bool value, const std::string &message)
{
    if (!value)
        throw std::runtime_error(message);
}
void rejects(const std::function<void()> &action, const std::string &expected)
{
    try
    {
        action();
    }
    catch (const std::invalid_argument &error)
    {
        check(std::string(error.what()).find(expected) != std::string::npos,
              "Unexpected diagnostic: " + std::string(error.what()));
        return;
    }
    throw std::runtime_error("Expected rejection: " + expected);
}
void command_line()
{
    auto parse = [](std::initializer_list<const char *> arguments)
    {
        std::vector<const char *> argv{"aic_planner"};
        argv.insert(argv.end(), arguments);
        return parse_cli(static_cast<int>(argv.size()), argv.data());
    };
    check(parse({"--help"}).command == Command::Help, "Help must work without a dataset");
    const auto profiled = parse({"--profile", "--log-level", "debug", "--validate", "data/test"});
    check(profiled.profile && profiled.verbosity == LogLevel::Debug &&
              profiled.command == Command::Validate && !parse({"data/test"}).profile,
          "Profiling must be opt-in and available during validation");
    const auto crop = parse({"--plant-loop", "sandleaf", "data/valley_iv"});
    check(crop.target_kind == TargetKind::Plant && crop.target == "sandleaf" &&
              crop.blueprints_only && !crop.show_blueprints,
          "Plant helper must select a blueprint target without starting regional optimization");
    const auto displays = parse({"--show-recipe-graph", "--show-production-network",
                                 "--show-blueprints", "data/test"});
    check(displays.show_recipe_graph && displays.show_production_network &&
              displays.show_blueprints && !displays.blueprints_only,
          "Display options can be combined during regional planning");
    rejects([&] { parse({"--validate", "--show-recipe-graph", "data/test"}); },
            "require planning");
    check(parse({"--validate", "--product", "ferrium_part", "data/test"}).command ==
              Command::Validate,
          "Product selection remains available during validation");
    rejects([&] { parse({"--no-layouts", "data/test"}); }, "Unknown argument");
    rejects([&] { parse({"--product", "--show-blueprints", "data/test"}); }, "Missing value");
    const auto minimums = parse({"--min-production", "ferrium_part=4", "--min-production",
                                 "sc_valley_battery=6", "data/test"});
    check(minimums.minimum_production ==
              std::map<std::string, int>{{"ferrium_part", 4}, {"sc_valley_battery", 6}},
          "Regional planning accepts minimum rates for multiple sale products");
    for (const auto *invalid : {"part", "=4", "part=", "part=0", "part=-1", "part=1.5",
                                "part=99999999999"})
        rejects([&] { parse({"--min-production", invalid, "data/test"}); }, "positive whole rate");
    rejects([&] { parse({"--min-production", "part=4", "--min-production", "part=5", "data/test"}); },
            "Duplicate --min-production target");
    rejects([&] { parse({"--min-production", "part=4", "--product", "part", "data/test"}); },
            "requires regional planning");
    rejects([&] { parse({"--validate", "--min-production", "part=4", "data/test"}); },
            "requires regional planning");
    rejects([&] { parse({"--blueprints-only", "--min-production", "part=4", "data/test"}); },
            "requires regional planning");
    rejects(
        [&] {
            parse({"--seed-loop", "sandleaf_seed", "--plant-loop", "sandleaf", "data/valley_iv"});
        },
        "Choose one target");
    rejects([&] { parse({"--list-products", "--validate", "data/test"}); }, "Choose one");
    rejects(
        [&] {
            parse({"--plant-loop", "sandleaf", "--list-seed-loops", "data/valley_iv"});
        },
        "cannot be combined");
    for (const auto *seconds : {"0", "-1", "nan", "inf", "1e999", "invalid", "3s"})
    {
        rejects([&] { parse({"--solve-seconds", seconds, "data/test"}); }, "positive finite");
        rejects([&] { parse({"--compact-seconds", seconds, "data/test"}); }, "positive finite");
    }
    const auto compact = parse({"--compact-seconds", "0.5", "--solve-seconds", "12", "data/test"});
    check(compact.compact_seconds == 0.5 && compact.solve_seconds == 12,
          "Blueprint compaction and regional solving have separate time limits");
    check(parse({"--export-enkad", "exports", "--plant-loop", "sandleaf", "data/valley_iv"})
                  .enkad_directory == "exports",
          "EnKAD export is available for plant and seed targets");
    rejects(
        [&] {
            parse({"--validate", "--export-enkad", "exports", "data/test"});
        },
        "requires blueprint generation");
    rejects([&] { parse({"--share-crops", "data/valley_iv"}); }, "Unknown argument");
    check(parse({"--blueprint-algorithm", "cp-sat", "data/test"}).blueprint_algorithm ==
              BlueprintAlgorithm::CpSat &&
              parse({"--blueprint-algorithm", "cp-sat-grouped", "data/test"}).blueprint_algorithm ==
                  BlueprintAlgorithm::CpSatGrouped &&
              parse({"--blueprint-algorithm", "row-expansion", "data/test"}).blueprint_algorithm ==
                  BlueprintAlgorithm::RowExpansion &&
              parse({"--blueprint-algorithm", "greedy", "data/test"}).blueprint_algorithm ==
                  BlueprintAlgorithm::Greedy,
          "Blueprint algorithm selection must distinguish the placement modes");
    const auto combined = parse({"--blueprint-algorithm", "row-expansion",
                                 "--compaction-algorithm", "destroy-repair", "data/test"});
    check(combined.blueprint_algorithm == BlueprintAlgorithm::RowExpansion &&
              combined.compaction_algorithm == CompactionAlgorithm::DestroyRepair &&
              parse({"--compaction-algorithm", "line-deletion", "data/test"}).compaction_algorithm ==
                  CompactionAlgorithm::LineDeletion &&
              parse({"--compaction-algorithm", "none", "data/test"}).compaction_algorithm ==
                  CompactionAlgorithm::None,
          "Compaction and placement must be independently selectable");
    rejects([&] { parse({"--compaction-algorithm", "invalid", "data/test"}); },
            "Unknown compaction algorithm");
    check(parse({"--routing-algorithm", "hybrid", "--compaction-algorithm", "constraint-graph",
                 "data/test"}).routing_algorithm == RoutingAlgorithm::Hybrid &&
              parse({"--compaction-algorithm", "constraint-graph", "data/test"}).compaction_algorithm ==
                  CompactionAlgorithm::ConstraintGraph,
          "Hybrid routing and constraint-graph compaction can be selected independently");
    rejects([&] { parse({"--routing-algorithm", "invalid", "data/test"}); },
            "Unknown routing algorithm");
    rejects([&] { parse({"--validate", "--compaction-algorithm", "none", "data/test"}); },
            "requires blueprint generation");
    rejects([&] { parse({"--blueprint-algorithm", "invalid", "data/test"}); },
            "choose cp-sat");
    rejects([&] { parse({"--validate", "--blueprint-algorithm", "cp-sat", "data/test"}); },
            "requires blueprint generation");
    check(parse({"--depot-plants", "data/test"}).depot_plants == true &&
              parse({"--embedded-plants", "data/test"}).depot_plants == false,
          "Plant supply flags must select distinct modes");
    rejects([&] { parse({"--depot-plants", "--embedded-plants", "data/test"}); },
            "Choose one of --depot-plants or --embedded-plants");
    check(!parse({"data/wuling"}).depot_components.has_value() &&
              parse({"--depot-components", "data/wuling"}).depot_components == true &&
              parse({"--validate", "--no-depot-components", "data/wuling"}).depot_components == false,
          "Component supply defaults to the region and supports explicit overrides");
    rejects([&] { parse({"--depot-components", "--no-depot-components", "data/wuling"}); },
            "Choose one of --depot-components or --no-depot-components");
    check(parse({"--blueprint-size", "62x50", "data/valley_iv"}).blueprint_size ==
              std::make_pair(62, 50),
          "Blueprint size parses separate width and height limits");
    for (const auto *size :
         {"0x40", "40", "40x", "x50", "40x50x5", "40x2.5", "-1x50", "9999999999999999999x40"})
        rejects([&] { parse({"--blueprint-size", size, "data/test"}); }, "WIDTHxHEIGHT");
    rejects(
        [&] {
            parse({"--validate", "--blueprint-size", "62x50", "data/valley_iv"});
        },
        "requires blueprint generation");
}

void facility_label_width()
{
    BlueprintLayout layout;
    layout.bounding_width = 3;
    layout.bounding_height = 1;
    PlacedBlueprintEntity entity;
    entity.type = "shredding_unit";
    entity.name = "shredding_unit_10";
    entity.code = "S10";
    entity.width = 3;
    entity.height = 1;
    layout.entities.push_back(entity);
    std::ostringstream rendered;
    auto *previous = std::cout.rdbuf(rendered.rdbuf());
    layout.print();
    std::cout.rdbuf(previous);
    auto plain = rendered.str();
    for (size_t start = plain.find("\033["); start != std::string::npos;
         start = plain.find("\033[", start))
        plain.erase(start, plain.find('m', start) - start + 1);
    check(plain.find("│  S10 │") != std::string::npos,
          "A three-character facility label preserves the terminal row width");
}

void layout_geometry()
{
    PlacedBlueprintEntity entity;
    entity.x = 1;
    entity.y = 1;
    entity.width = 3;
    entity.height = 1;
    entity.ports.push_back({1, 1, true, 0, -1, TransportMedium::Solid, "ore"});
    auto rotated = rotate_entity(entity, 9, 6, 90);
    check(rotated.x == 1 && rotated.y == 5 && rotated.width == 1 && rotated.height == 3,
          "A non-square entity rotates within its containing blueprint");
    check(rotated.ports[0].x == 1 && rotated.ports[0].y == 7 && rotated.ports[0].fx == -1 &&
              rotated.ports[0].fy == 0,
          "Port positions and outward normals rotate together");
    int width = 6, height = 9;
    for (int turn = 1; turn < 4; ++turn)
    {
        rotated = rotate_entity(rotated, width, height, 90);
        std::swap(width, height);
    }
    check(rotated.x == entity.x && rotated.y == entity.y && rotated.width == entity.width &&
              rotated.height == entity.height && rotated.ports[0].x == entity.ports[0].x &&
              rotated.ports[0].y == entity.ports[0].y && rotated.ports[0].fx == 0 &&
              rotated.ports[0].fy == -1 && rotated.ports[0].item == "ore",
          "Four quarter turns preserve geometry and item metadata");
    check(rotate_conveyor_mask(CONV_NORTH | CONV_WEST, 90) == (CONV_EAST | CONV_NORTH),
          "Conveyor corners rotate with the entities");
    rejects([&] { rotate_entity(entity, 9, 6, 45); }, "Rotation");
    BlueprintLayout docked;
    docked.bounding_width = 9;
    docked.bounding_height = 6;
    docked.area_origin = {10, 20};
    docked.entities = {entity};
    docked.conveyor_paths = {{{1, 1}, {1, 0}, {2, 0}}};
    docked.conveyor_cells[{1, 0}] = CONV_NORTH | CONV_EAST;
    docked.conveyor_items[{1, 0}] = "ore";
    docked.conveyor_overpasses = {{1, 0}};
    docked.needed_climates = {{1, 11, 21, 3, 1}};
    docked.rotate(180);
    check(docked.entities[0].x == 5 && docked.entities[0].y == 4 &&
              docked.entities[0].ports[0].fy == 1 &&
              docked.conveyor_paths[0].front() == std::pair{7, 4} &&
              docked.conveyor_cells.at({7, 5}) == (CONV_SOUTH | CONV_WEST) &&
              docked.conveyor_items.at({7, 5}) == "ore" &&
              docked.conveyor_overpasses.front() == std::pair{7, 5} &&
              docked.needed_climates.front().x == 15 && docked.needed_climates.front().y == 24,
          "A half-turn preserves routed blueprint geometry and translates the climate with it");
    docked.rotate(270);
    check(docked.bounding_width == 6 && docked.bounding_height == 9 &&
              docked.conveyor_paths[0].front() == std::pair{1, 7} &&
              docked.conveyor_items.at({0, 7}) == "ore" &&
              docked.needed_climates.front().x == 11 && docked.needed_climates.front().y == 25 &&
              docked.needed_climates.front().width == 1 && docked.needed_climates.front().height == 3,
          "A quarter-turn transforms the bbox, routes, and absolute climate coverage together");
    BlueprintLayout layout;
    entity.x = -3;
    entity.y = 4;
    entity.width = 2;
    entity.height = 3;
    entity.ports[0].x = -3;
    entity.ports[0].y = 4;
    layout.entities.push_back(entity);
    layout.conveyor_cells[{-4, 5}] = CONV_EAST | CONV_WEST;
    layout.conveyor_items[{-4, 5}] = "ore";
    layout.normalize();
    check(layout.bounding_width == 3 && layout.bounding_height == 3 && layout.entities[0].x == 1 &&
              layout.entities[0].y == 0 && layout.entities[0].ports[0].x == 1 &&
              layout.conveyor_items.at({0, 1}) == "ore",
          "Normalization includes belts and shifts ports and item metadata with their entities");
}

void routed_compaction()
{
    BlueprintLayout layout;
    PlacedBlueprintEntity source;
    source.width = source.height = 1;
    source.ports.push_back({0, 0, false, 1, 0, TransportMedium::Solid, {}});
    PlacedBlueprintEntity sink;
    sink.x = 6;
    sink.width = sink.height = 1;
    sink.ports.push_back({6, 0, true, -1, 0, TransportMedium::Solid, {}});
    layout.entities = {source, sink};
    std::vector<StreamLink> streams{{0, 0, 1, 0, "ore", 0.5}};
    check(route_conveyors(layout, streams, 7, 1).feasible, "Straight belt fixture must route");
    compact_routed_blueprint(layout, streams, {{4, 0}},
                             std::chrono::steady_clock::time_point::min());
    check(layout.bounding_width == 5 && layout.entities.back().ports.front().x == 4 &&
              layout.conveyor_cells.size() == 3 &&
              layout.conveyor_paths.front() ==
                  std::vector<std::pair<int, int>>{{0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}},
          "Compaction removes belt tiles while retaining both ports and the reserved approach");

    layout.entities = {source, sink};
    streams.front().fixed_path = {{1, 0}, {2, 0}, {2, 1}, {3, 1}, {4, 1}, {4, 0}, {5, 0}};
    check(route_conveyors(layout, streams, 7, 2).feasible, "Detour fixture must route");
    const auto initial_tiles = layout.belt_tiles();
    streams.front().fixed_path.clear();
    PlannerProfile profile;
    compact_routed_blueprint(layout, streams, {},
                             PlannerProfile::Clock::time_point::max(), &profile);
    check(layout.is_conveyor_feasible && layout.belt_tiles() < initial_tiles,
          "Repair compaction should keep the detour fixture routed with fewer belt tiles");
    const auto repair_time = profile[ProfileStage::BlueprintCompactionRouting];
    const auto compaction_time = profile[ProfileStage::BlueprintCompaction];
    check(repair_time && compaction_time && *repair_time <= *compaction_time,
          "Compaction repair routing should be measured within compaction");
}

void hybrid_routing()
{
    BlueprintLayout layout;
    for (const int row : {1, 3})
        for (const bool input : {false, true})
        {
            PlacedBlueprintEntity entity;
            entity.x = input ? 8 : 0;
            entity.y = row;
            entity.width = entity.height = 1;
            entity.ports.push_back({entity.x, row, input, input ? -1 : 1, 0,
                                    TransportMedium::Solid, {}});
            layout.entities.push_back(entity);
        }
    std::vector<StreamLink> streams{{0, 0, 1, 0, "a"}, {2, 0, 3, 0, "b"}};
    PlannerProfile profile;
    const auto route = [&]
    {
        return route_conveyors(layout, streams, 9, 5, PlannerProfile::Clock::time_point::max(),
                               true, false, {}, {RoutingAlgorithm::Hybrid, &profile});
    };
    layout.blocked_tiles = {{4, 0}, {4, 1}, {4, 3}, {4, 4}};
    const auto rejected = route();
    check(!rejected.feasible && profile.cut_rejections == 1 &&
              rejected.conflicted_stream_indices == std::vector<int>{0, 1},
          "An overloaded channel rejects both streams even when perpendicular bridges are allowed");
    layout.blocked_tiles.clear();
    check(route().feasible && profile.pattern_routes == 2 && layout.belt_tiles() == 14,
          "Hybrid routing verifies two independent straight patterns");
}

void dependencies(const Dataset &fixture)
{
    RecipeGraph graph(fixture.facilities, fixture.region.resources);
    graph.plan_target("sc_valley_battery");
    rejects([&] { graph.plan_target("unknown_ingredient"); }, "declared resource");
    auto facilities = fixture.facilities;
    facilities[0].recipes.push_back(facilities[0].recipes.front());
    RecipeGraph ambiguous(facilities, fixture.region.resources);
    rejects([&] { ambiguous.plan_target("ferrium_part"); }, "Ambiguous recipes");
    facilities[0].recipes.back().ingredients[0].item = "missing_ingredient";
    RecipeGraph automatic(facilities, fixture.region.resources, true);
    const auto automatic_plan = automatic.plan_target("ferrium_part");
    check(std::any_of(automatic_plan.steps.begin(), automatic_plan.steps.end(),
                      [&](const ProductionStep &step)
                      { return step.recipe == &facilities[0].recipes.front(); }),
          "Automatic selection must skip unusable alternatives rather than depending on source "
          "order");
    facilities = fixture.facilities;
    facilities[0].recipes[0].ingredients[0].item = "ferrium_part";
    RecipeGraph cyclic(facilities, fixture.region.resources);
    rejects([&] { cyclic.plan_target("ferrium_part"); }, "Infeasible production balance");
    facilities = fixture.facilities;
    facilities[0].recipes[0].unsupported_reasons = {"environment requirement"};
    RecipeGraph unsupported(facilities, fixture.region.resources);
    rejects([&] { unsupported.plan_target("ferrium_part"); }, "environment requirement");
    facilities = fixture.facilities;
    facilities[0].inputs[0].type = TransportMedium::Pipe;
    RecipeGraph pipes(facilities, fixture.region.resources);
    rejects([&] { pipes.plan_target("ferrium_part"); }, "pipe transport");
    facilities = fixture.facilities;
    auto &refinery = facilities.front();
    auto faster_recipe = refinery.recipes.front();
    faster_recipe.name = "faster_recipe";
    faster_recipe.time /= 2;
    faster_recipe.ingredients.front().item = "missing_ingredient";
    refinery.recipes.push_back(faster_recipe);
    RecipeGraph final_recipes(facilities, fixture.region.resources, true);
    const auto plan = final_recipes.plan_target("ferrium");
    check(plan.steps.size() == 1 && plan.steps.front().recipe == &refinery.recipes.front() &&
              std::abs(plan.target_rate - 0.5) < 1e-8,
          "An unavailable faster final recipe must leave the feasible full-speed recipe");
}
void invalid_datasets(const std::filesystem::path &root)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto temporary =
        std::filesystem::temp_directory_path() / ("aic-tests-" + std::to_string(stamp));
    std::filesystem::create_directories(temporary);
    struct Cleanup
    {
        std::filesystem::path path;
        ~Cleanup()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{temporary};
    for (const auto &entry : std::filesystem::directory_iterator(root / "data/test"))
        std::filesystem::copy_file(entry.path(), temporary / entry.path().filename());
    nlohmann::json original;
    {
        std::ifstream input(temporary / "region.json");
        input >> original;
    }
    auto invalid = original;
    invalid["resources"].push_back(invalid["resources"][0]);
    {
        std::ofstream output(temporary / "region.json");
        output << invalid;
    }
    rejects([&] { Dataset::load(temporary); }, "duplicate resource");
    {
        std::ofstream output(temporary / "region.json");
        output << "{";
    }
    rejects([&] { Dataset::load(temporary); }, "region.json");
    invalid = original;
    invalid["storage"] = -1;
    {
        std::ofstream output(temporary / "region.json");
        output << invalid;
    }
    rejects([&] { Dataset::load(temporary); }, "storage");
    {
        std::ofstream output(temporary / "region.json");
        output << original;
    }
    nlohmann::json facilities;
    {
        std::ifstream input(temporary / "facilities.json");
        input >> facilities;
    }
    facilities[0]["inputs"][0]["fx"] = 1;
    facilities[0]["inputs"][0]["fy"] = 0;
    {
        std::ofstream output(temporary / "facilities.json");
        output << facilities;
    }
    rejects([&] { Dataset::load(temporary); }, "faces into footprint");
    // The catalog market controls products and prices without a products.json file.
    nlohmann::json market_region;
    {
        std::ifstream input(root / "data/valley_iv/region.json");
        input >> market_region;
    }
    market_region["catalog"] = (root / "data/catalog.json").string();
    market_region["settlement_levels"] = {
        {"stm_tundra_1", 1}, {"stm_tundra_2", 0}, {"stm_tundra_3", 0}};
    {
        std::ofstream output(temporary / "region.json");
        output << market_region;
    }
    const auto locked = Dataset::load(temporary);
    check(locked.products.size() < 14 && !locked.products.empty(),
          "Respect configured outpost levels");
    for (const auto &product : locked.products)
        check(product.name != "hc_valley_battery",
              "A locked high-tier product must not enter the objective");
    market_region.erase("settlement_levels");
    market_region["market_region"] = "domain_2";
    {
        std::ofstream output(temporary / "region.json");
        output << market_region;
    }
    const auto permanent_wuling = Dataset::load(temporary);
    check(permanent_wuling.products.size() == 12,
          "Wuling has twelve permanent sale products in this snapshot");
    market_region["active_activities"] = {"activity_limited_formula_1",
                                          "activity_limited_formula_2"};
    {
        std::ofstream output(temporary / "region.json");
        output << market_region;
    }
    const auto event_wuling = Dataset::load(temporary);
    check(event_wuling.products.size() == 16,
          "Preserve and explicitly enable the four event sale products");
}

void production_flows(const Dataset &data)
{
    RecipeGraph graph(data.facilities, data.region.resources, data.automatic_recipes);
    for (const auto &product : data.products)
    {
        const auto plan = graph.plan_target(product.name);
        std::map<std::string, double> net = plan.external_rates;
        for (const auto &step : plan.steps)
        {
            check(step.cycles_per_second <= step.instances / step.recipe->time + 1e-8,
                  "Machine capacity must cover recipe flow");
            if (step.recipe->products.front().item == product.name)
                check(std::abs(step.cycles_per_second * step.recipe->time - step.instances) < 1e-8,
                      "Final facilities must run at full speed for " + product.name);
            for (const auto &ingredient : step.recipe->ingredients)
                net[ingredient.item] -= step.cycles_per_second * ingredient.amount;
            for (const auto &output : step.recipe->products)
                net[output.item] += step.cycles_per_second * output.amount;
        }
        for (const auto &[item, rate] : net)
            check(std::abs(rate - (item == product.name ? plan.target_rate : 0)) < 1e-7,
                  "Steady-state conservation failed for " + product.name + ": " + item);
        if (product.name.find("buck_capsule") != std::string::npos ||
            product.name.find("canned_citrome") != std::string::npos)
            check(!plan.startup_stock.empty(),
                  "Crop recipes must expose the initial-stock requirement");
        const auto network = build_factory_network(
            plan, product.name, graph.facility("protocol_stash"), graph.facility("unloader"));
        for (const auto &entity : network.entities)
            if (entity.loop_role != SeedLoopRole::None)
            {
                check(entity.loop_partner >= 0,
                      "Every seed-loop machine needs a dedicated partner");
                if (entity.loop_role == SeedLoopRole::Picker)
                {
                    double returned = 0, exported = 0;
                    for (const auto &stream : network.streams)
                        if (stream.src_entity == entity.id)
                        {
                            if (stream.dst_entity == entity.loop_partner)
                                returned += stream.rate;
                            else
                                exported += stream.rate;
                        }
                    check(std::abs(returned - exported) < 1e-8 && returned > 0,
                          "Return one seed to the paired planter and expose one spare seed per "
                          "cycle");
                }
                for (const auto &stream : network.streams)
                {
                    if (stream.dst_entity == entity.id)
                        check(stream.src_entity == entity.loop_partner,
                              "Seed module must replenish itself without external inputs");
                    if (entity.loop_role == SeedLoopRole::Planter && stream.src_entity == entity.id)
                        check(stream.dst_entity == entity.loop_partner,
                              "The paired flower must return to its seed picker");
                }
            }
        std::set<std::pair<int, int>> input_ports, output_ports;
        std::map<std::pair<int, std::string>, double> incoming, outgoing;
        for (const auto &stream : network.streams)
        {
            check(stream.rate > 0 && stream.rate <= 0.5 + 1e-8,
                  "Every stream must fit belt capacity");
            check(input_ports.insert({stream.dst_entity, stream.dst_port_idx}).second,
                  "Input port reused by two belts");
            check(output_ports.insert({stream.src_entity, stream.src_port_idx}).second,
                  "Output port reused by two belts");
            incoming[{stream.dst_entity, stream.item}] += stream.rate;
            outgoing[{stream.src_entity, stream.item}] += stream.rate;
        }
        for (const auto &entity : network.entities)
        {
            for (const auto &[item, rate] : entity.input_rates)
                check(std::abs(incoming[{entity.id, item}] - rate) < 1e-7,
                      "Unsatisfied input flow for " + product.name);
            for (const auto &[item, rate] : entity.output_rates)
                check(std::abs(outgoing[{entity.id, item}] - rate) < 1e-7,
                      "Unbalanced output flow for " + product.name);
        }
        if (product.name == "buck_capsule_b")
        {
            check(plan.startup_stock.at("buckflower") == 2 &&
                      !plan.startup_stock.count("buckflower_seed"),
                  "The integrated loop needs startup flowers and no startup seeds");
        }
    }
    // Keep a high-throughput case independent of the crop candidate scale.
    Recipe fast;
    fast.name = "parallel_belt_fixture";
    fast.time = 1;
    fast.products.push_back({"parallel_output", 1, MaterialPhase::Solid, {}});
    ProductionPlan parallel_plan;
    parallel_plan.target_rate = 1;
    parallel_plan.steps.push_back(
        {&graph.facility("refining_unit"), &fast, 1, 1, {}, SeedLoopRole::None});
    const auto parallel_network =
        build_factory_network(parallel_plan, "parallel_output", graph.facility("protocol_stash"),
                              graph.facility("unloader"));
    check(parallel_network.streams.size() == 2, "One-item/second output needs two parallel belts");
    check(parallel_network.streams[0].src_port_idx != parallel_network.streams[1].src_port_idx &&
              parallel_network.streams[0].dst_port_idx !=
                  parallel_network.streams[1].dst_port_idx &&
              std::abs(parallel_network.streams[0].rate - 0.5) < 1e-8 &&
              std::abs(parallel_network.streams[1].rate - 0.5) < 1e-8,
          "Parallel belts must use distinct ports and respect capacity");
}

void check_power_coverage(const Dataset &data, const Product &product,
                          const BlueprintLayout &layout)
{
    std::vector<const PlacedBlueprintEntity *> pylons;
    std::set<std::pair<int, int>> occupied;
    for (const auto &entity : layout.entities)
    {
        if (entity.type == "power_diffuser_1")
            pylons.push_back(&entity);
        for (int y = entity.y; y < entity.y + entity.height; ++y)
            for (int x = entity.x; x < entity.x + entity.width; ++x)
                check(occupied.emplace(x, y).second && !layout.conveyor_cells.count({x, y}) &&
                          x >= 0 && x < layout.bounding_width && y >= 0 &&
                          y < layout.bounding_height,
                      "Blueprint facilities must fit and clear facilities and conveyors");
    }
    check(!pylons.empty() && product.factory_facilities.at("power_diffuser_1") == pylons.size(),
          "Regional factory counts include the placed pylons");
    for (const auto &entity : layout.entities)
    {
        const auto facility =
            std::find_if(data.facilities.begin(), data.facilities.end(),
                         [&](const Facility &f) { return f.name == entity.type; });
        check(facility != data.facilities.end(), "Known blueprint facility type");
        if (facility->needs_power && entity.type != "power_diffuser_1")
            check(std::any_of(pylons.begin(), pylons.end(),
                              [&](const PlacedBlueprintEntity *pylon)
                              {
                                  return entity.x + entity.width > pylon->x - 5 &&
                                         entity.x < pylon->x + 7 &&
                                         entity.y + entity.height > pylon->y - 5 &&
                                         entity.y < pylon->y + 7;
                              }),
                  entity.type + " must intersect an Electric Pylon's 12x12 coverage");
    }
}

void standalone_seed_loop(const Dataset &data)
{
    RecipeGraph graph(data.facilities, data.region.resources, true);
    const auto plan = graph.plan_target("sandleaf_seed");
    check(plan.external_rates.empty(), "Seed loop must not consume depot resources");
    auto supplied = data.region.resources;
    supplied.push_back({"sandleaf", 100});
    RecipeGraph with_external_flowers(data.facilities, supplied, true);
    check(with_external_flowers.plan_target("sandleaf_seed").external_rates.empty(),
          "Seed-loop exception must remain closed even when flowers are listed as available "
          "external supplies");
    auto facilities = data.facilities;
    for (auto &facility : facilities)
        if (facility.name == "planting_unit")
            for (auto &recipe : facility.recipes)
                if (recipe.products.front().item == "sandleaf")
                    recipe.time *= 2;
    RecipeGraph slow_recycling(facilities, data.region.resources, true);
    rejects([&] { slow_recycling.plan_target("sandleaf_seed"); },
            "cannot run at full utilization");
    check(plan.steps.size() == 2 && plan.steps[0].instances == 1 && plan.steps[1].instances == 1,
          "Standalone seed module uses exactly one picker and one planter");
    check(std::abs(plan.target_rate - 0.5) < 1e-9,
          "The pipelined loop exports one spare seed every two seconds");
    check(plan.startup_stock.at("sandleaf") == 2, "Startup stock covers both recipe cycles");
    const auto network = build_factory_network(
        plan, "sandleaf_seed", graph.facility("protocol_stash"), graph.facility("unloader"));
    check(network.total_unloaders == 0 && network.entities.size() == 3,
          "Seed export uses two production machines plus a stash, and no depot unloader");
    int export_belts = 0;
    for (const auto &stream : network.streams)
    {
        check(std::abs(stream.rate - 0.5) < 1e-9, "Each loop belt runs at 30 items/minute");
        if (stream.dst_entity == network.stash_entity_id)
            ++export_belts;
    }
    check(export_belts == 1, "One spare-seed export connection");
    BlueprintOptions options;
    options.automatic_recipes = true;
    options.compact_seconds = 1.0;
    BlueprintSolver solver(data.facilities, data.region.resources, data.areas, options);
    Product target;
    target.name = "sandleaf_seed";
    BlueprintLayout layout;
    check(solver.solve(target, layout), "Standalone seed loop must place and route");
    check(std::abs(layout.output_per_minute - 30) < 1e-8,
          "The standalone seed blueprint reports its 30 seeds/minute export rate");
    check(layout.depot_length == 0 && target.mineral_consumption.empty(),
          "No depot frontage or ongoing external material supply");
    check(layout.startup_stock == plan.startup_stock,
          "Compaction preserves the startup inventory");
    check(layout.is_conveyor_feasible && !layout.conveyor_cells.empty(),
          "The standalone seed blueprint has a physical route");
    check_power_coverage(data, target, layout);
}

void powered_blueprint(const Dataset &data)
{
    BlueprintOptions options;
    options.automatic_recipes = true;
    options.compact_seconds = 1e-9;
    options.allow_overpasses = false;
    BlueprintSolver solver(data.facilities, data.region.resources, data.areas, options);
    Product target;
    target.name = "ferrium_part";
    BlueprintLayout layout;
    check(solver.solve(target, layout) && layout.is_conveyor_feasible && layout.depot_length > 0,
          "An expired compaction budget retains the initial routed factory");
    check_power_coverage(data, target, layout);

    const auto export_data = enkad_blueprint(layout, data.facilities);
    const auto &entities = export_data.at("layers").at(0).at("entities");
    const auto unloader = std::find_if(entities.begin(), entities.end(),
                                       [](const auto &entry) { return entry.at("entityId") == 7; });
    check(unloader != entities.end() &&
              unloader->at("entityData").at("value").at("portItems") ==
                  nlohmann::json::array({{{"portIndex", 0}, {"itemId", 63}}}),
          "EnKAD unloaders are configured for their planned mineral");

    auto facilities = data.facilities;
    const auto pylon =
        std::find_if(facilities.begin(), facilities.end(),
                     [](const Facility &facility) { return facility.name == "power_diffuser_1"; });
    check(pylon != facilities.end() && pylon->power_range_extension == std::make_pair(5, 5),
          "Electric Pylon extends its footprint by five tiles in both horizontal axes");
    pylon->power_range_extension = {0, 0};
    options.max_attempts = 1;
    BlueprintSolver no_coverage(facilities, data.region.resources, data.areas, options);
    target.name = "sandleaf";
    check(!no_coverage.solve(target, layout) && layout.is_conveyor_feasible,
          "A routed blueprint cannot succeed when required power coverage is impossible");
}

void plant_templates(const Dataset &data)
{
    RecipeGraph graph(data.facilities, data.region.resources, true);
    const auto loops = graph.seed_loops();
    check(loops.size() == 4, "Four Valley IV plants have closed production loops");
    BlueprintOptions options;
    options.automatic_recipes = true;
    options.blueprint_size = {{15, 9}};
    BlueprintSolver solver(data.facilities, data.region.resources, data.areas, options);
    for (const auto &loop : loops)
    {
        const auto plan = graph.plan_target(loop.flower);
        check(plan.external_rates.empty() && plan.startup_stock.at(loop.flower) == 2,
              "Plant module needs startup flowers and no recurring external supply");
        Product target;
        target.name = loop.flower;
        BlueprintLayout layout;
        check(solver.solve(target, layout), "Every Valley IV plant must use the fixed template");
        check(layout.bounding_width == 15 && layout.bounding_height == 9 &&
                  layout.depot_length == 0,
              "Plant template footprint is 15x9 with no depot");
        check(layout.entities.size() == 5 && target.factory_facilities.at("planting_unit") == 2 &&
                  target.factory_facilities.at("seed_picking_unit") == 1 &&
                  target.factory_facilities.at("power_diffuser_1") == 1,
              "Two planters, one picker, one stash, and one electric pylon");
        check_power_coverage(data, target, layout);
        check(std::abs(layout.output_per_minute - 30) < 1e-8 &&
                  std::abs(target.production_time - 2) < 1e-8,
              "The plant blueprint exports 30 plants/minute for reporting and regional planning");
        for (const auto &entity : layout.entities)
        {
            if (!entity.recipe_name.empty())
                check(std::abs(entity.utilization - 1) < 1e-8,
                      "Each machine in the pipelined plant module runs at full utilization");
            if (entity.type == "planting_unit")
                check((entity.x == 0 || entity.x == 10) && entity.y == 3 && entity.rotation == 180,
                      "Planters flank the picker");
            if (entity.type == "seed_picking_unit")
                check(entity.x == 5 && entity.y == 3 && entity.rotation == 0, "Central picker");
            if (entity.type == "protocol_stash")
                check(entity.x == 6 && entity.y == 0 && entity.rotation == 270,
                      "Stash below picker");
            if (entity.type == "power_diffuser_1")
                check(entity.x == 9 && entity.y == 0, "Pylon beside stash");
        }
        const std::map<std::pair<int, int>, std::string> expected{
            {{4, 8}, loop.seed},   {{5, 8}, loop.seed},   {{9, 8}, loop.seed},
            {{10, 8}, loop.seed},  {{4, 2}, loop.flower}, {{5, 2}, loop.flower},
            {{9, 2}, loop.flower}, {{10, 2}, loop.flower}};
        check(layout.is_conveyor_feasible && layout.conveyor_items == expected,
              "Exact short internal loops and plant export belt");

        const auto export_data = enkad_blueprint(layout, data.facilities);
        const auto &layer = export_data.at("layers").at(0);
        const auto &entities = layer.at("entities");
        check(export_data.at("version") == 4 && layer.at("layerTag") == 3 && entities.size() == 9,
              "EnKAD ground layer contains all five buildings and four directed belts");
        if (loop.flower == "sandleaf")
        {
            const auto stash = std::find_if(entities.begin(), entities.end(),
                                            [](const auto &e) { return e.at("entityId") == 12; });
            check(stash != entities.end() && stash->at("x") == 6 && stash->at("y") == 6 &&
                      stash->at("entityData").at("value").at("rotation") == 90,
                  "EnKAD uses a reflected coordinate system and clockwise rotation");
            const auto &first_belt = entities.at(5).at("entityData").at("value").at("points");
            check(first_belt.size() == 4 && first_belt.front().at("type") == 1 &&
                      first_belt.back().at("type") == 2,
                  "The exported spline includes its source and destination ports");
            layout.conveyor_paths.push_back(layout.conveyor_paths.front());
            rejects([&] { enkad_blueprint(layout, data.facilities); }, "without overpasses");
        }
    }
    options.blueprint_size = {{14, 9}};
    BlueprintSolver too_narrow(data.facilities, data.region.resources, data.areas, options);
    Product target;
    target.name = "sandleaf";
    BlueprintLayout layout;
    check(!too_narrow.solve(target, layout) && too_narrow.status() == BlueprintStatus::Infeasible,
          "A limit narrower than the fixed module must reject that blueprint");
}

void full_speed_battery(const Dataset &data)
{
    BlueprintOptions options;
    options.automatic_recipes = data.automatic_recipes;
    BlueprintSolver solver(data.facilities, data.region.resources, data.areas, options);
    Product battery;
    battery.name = "hc_valley_battery";
    BlueprintLayout layout;
    check(solver.solve(battery, layout) && layout.is_conveyor_feasible &&
              std::abs(layout.output_per_minute - 6) < 1e-8 &&
              layout.startup_stock.at("sandleaf") == 4,
          "A routed two-module HC Valley Battery factory makes six batteries per minute");
    std::set<std::string> seed_modules;
    int packagers = 0;
    for (const auto &entity : layout.entities)
    {
        if (entity.type == "seed_picking_unit")
        {
            seed_modules.insert(entity.seed_loop);
            check(std::abs(entity.utilization - 5.0 / 6) < 1e-8,
                  "Each Sandleaf module provides 25 flowers per minute");
        }
        if (entity.type == "packaging_unit")
        {
            ++packagers;
            check(std::abs(entity.utilization - 1) < 1e-8,
                  "The HC Valley Battery packaging unit runs at full planned load");
        }
    }
    check(seed_modules.size() == 2 && packagers == 1,
          "Two independent crop modules supply one packaging unit");
    check_power_coverage(data, battery, layout);
}

void placement_fallback(const Dataset &data)
{
    BlueprintOptions options;
    options.automatic_recipes = data.automatic_recipes;
    options.blueprint_size = {{17, 16}};
    BlueprintSolver solver(data.facilities, data.region.resources, data.areas, options);
    Product battery;
    battery.name = "sc_valley_battery";
    BlueprintLayout layout;
    check(solver.solve(battery, layout) && layout.is_conveyor_feasible &&
              layout.bounding_width <= 17 && layout.bounding_height <= 16 &&
              layout.output_per_minute == 6,
          "Placement must fall back when dependency rows cannot fit a valid outline");
}

void shared_layout(const Dataset &data)
{
    BlueprintOptions options;
    options.automatic_recipes = data.automatic_recipes;
    options.allow_overpasses = false;
    BlueprintSolver solver(data.facilities, data.region.resources, data.areas, options);
    Product buck;
    buck.name = "buck_capsule_c";
    Product citrome;
    citrome.name = "canned_citrome_c";
    BlueprintLayout buck_layout, citrome_layout;
    check(solver.solve(buck, buck_layout) && solver.solve(citrome, citrome_layout, true),
          "Both capsule variants must have a routed blueprint");
    check(buck_layout.conveyor_paths == citrome_layout.conveyor_paths &&
              buck_layout.conveyor_cells == citrome_layout.conveyor_cells &&
              buck.factory_facilities == citrome.factory_facilities,
          "Matching production graphs share placement and belt geometry");
    check(citrome_layout.product_name == citrome.name && citrome_layout.output_per_minute == 6 &&
              citrome_layout.startup_stock == std::map<std::string, int>{{"citrome", 1}},
          "The shared layout reports the target product and its own starting stock");
    const auto &filler = citrome_layout.entities.front();
    check(filler.type == "filling_unit" && filler.mineral == citrome.name &&
              filler.recipe_name != buck_layout.entities.front().recipe_name &&
              std::abs(filler.utilization - 1) < 1e-8,
          "The shared filling unit retains the new recipe and planned utilization");
    for (const auto &entity : citrome_layout.entities)
    {
        check(entity.seed_loop.find("buckflower") == std::string::npos,
              "The shared crop module uses the new seed loop");
        for (const auto &port : entity.ports)
            check(port.item.find("buck") == std::string::npos,
                  "Shared layout ports carry items from the new graph");
    }
    std::set<std::string> items;
    for (const auto &[cell, item] : citrome_layout.conveyor_items)
        items.insert(item);
    check(items == std::set<std::string>{citrome.name, "amethyst_bottle", "amethyst_fiber",
                                         "amethyst_ore", "citrome", "citrome_powder",
                                         "citrome_seed"},
          "Shared layout belts carry items from the new graph");
    check_power_coverage(data, citrome, citrome_layout);
    check(enkad_blueprint(buck_layout, data.facilities) !=
              enkad_blueprint(citrome_layout, data.facilities),
          "EnKAD exports preserve variant recipes");
}

void regional_model()
{
    Product product;
    product.name = "part";
    product.value = 0.5;
    product.production_time = 2;
    product.mineral_consumption["ore"] = 1.5;
    std::vector<Product> products{product};
    std::vector<Mineral> resources{{"ore", 4}};
    Area area;
    area.name = "test";
    area.pac_width = 12;
    area.pac_height = 12;
    area.pac_depot_width = 12;
    area.static_depots.push_back({0, 12, 11, 12});
    std::vector<Area> areas{area};
    std::vector<Fuel> fuels;
    std::map<std::string, double> powers;
    Region region;
    region.storage = 80000;
    region.base_power = 200;
    BlueprintLayout rectangle;
    rectangle.bounding_width = 6;
    rectangle.bounding_height = 6;
    rectangle.depot_length = 3;
    Solver solver(products, resources, areas, fuels, powers, region);
    solver.set_render_layouts(false);
    solver.set_blueprint_layouts({{"part", rectangle}});
    check(solver.solve(), "Regional fixture must solve");
    check(solver.status() == "OPTIMAL", "Expected proven optimal master result");
    check(
        std::abs(solver.objective_value() - 1) < 1e-9,
        "Fractional resource consumption must bound output to two units; retain fractional price");
    check(solver.solve() && std::abs(solver.objective_value() - 1) < 1e-9,
          "Repeated solving must start from a fresh model");
    products[0].coproduct_per_unit["residue"] = 20;
    check(solver.solve() && std::abs(solver.objective_value() - 0.5) < 1e-9,
          "Stockpiled coproducts must constrain production over the inventory horizon");
    products[0].coproduct_per_unit.clear();
    // A zero-slot area must force factory and production counts to zero.
    areas[0].static_depots.clear();
    areas[0].pac_depot_width = 0;
    areas[0].area_facilities["unused_infrastructure"] = 0;
    Solver blocked(products, resources, areas, fuels, powers, region);
    blocked.set_render_layouts(false);
    blocked.set_blueprint_layouts({{"part", rectangle}});
    check(blocked.solve() && blocked.objective_value() == 0, "No depot must mean no production");
    areas[0].area_facilities["infrastructure"] = 1;
    powers["infrastructure"] = 300;
    Solver infeasible(products, resources, areas, fuels, powers, region);
    infeasible.set_render_layouts(false);
    infeasible.set_blueprint_layouts({{"part", rectangle}});
    check(!infeasible.solve() && infeasible.status() == "INFEASIBLE",
          "Unpowered static infrastructure must report infeasibility");
    // Storage bounds net fuel output, not fuel production before its own power use.
    products[0].name = "battery";
    products[0].value = 1;
    products[0].mineral_consumption["ore"] = 1;
    products[0].factory_facilities["machine"] = 1;
    resources[0].limit = 100;
    powers = {{"machine", 1}};
    areas[0].area_facilities.clear();
    areas[0].static_depots = {{0, 12, 11, 12}};
    areas[0].pac_depot_width = 12;
    fuels = {{"battery", 10, 60}};
    region.base_power = 0;
    region.storage = 2880; // one net unit per minute over the 48-hour horizon
    Solver self_powered(products, resources, areas, fuels, powers, region);
    self_powered.set_render_layouts(false);
    self_powered.set_blueprint_layouts({{"battery", rectangle}});
    check(self_powered.solve() && self_powered.objective_value() == 1,
          "Fuel production must include both the unit sold and the unit burned");
    region.storage = 80000;
    resources[0].limit = 2;
    Solver battery_minimum(products, resources, areas, fuels, powers, region, {{"battery", 2}});
    battery_minimum.set_render_layouts(false);
    battery_minimum.set_blueprint_layouts({{"battery", rectangle}});
    check(!battery_minimum.solve() && battery_minimum.status() == "INFEASIBLE",
          "Fuel burned for power cannot satisfy a minimum production requirement");
    resources[0].limit = 3;
    check(battery_minimum.solve() && battery_minimum.objective_value() == 2,
          "Net battery output can meet the target when more ore is available");
    region.storage = 2880;
    resources[0].limit = 100;

    Product anchor;
    anchor.candidate_area = area.name;
    anchor.name = "anchored_a";
    anchor.value = 1;
    anchor.production_time = 60;
    Product sibling = anchor;
    sibling.name = "anchored_b";
    std::vector<Product> anchored{anchor, sibling};
    BlueprintLayout corner_a, corner_b;
    corner_a.fixed_area = corner_b.fixed_area = area.name;
    corner_a.bounding_width = corner_b.bounding_width = 8;
    corner_a.bounding_height = corner_b.bounding_height = 8;
    const auto occupy = [](int x, int y)
    {
        PlacedBlueprintEntity entity;
        entity.x = x;
        entity.y = y;
        entity.width = entity.height = 1;
        return entity;
    };
    corner_a.entities = {occupy(0, 0), occupy(7, 7)};
    corner_b.entities = {occupy(0, 7), occupy(7, 0)};
    Solver tile_packing(anchored, resources, areas, fuels, powers, region);
    tile_packing.set_render_layouts(false);
    tile_packing.set_blueprint_layouts(
        {{anchor.layout_key(), corner_a}, {sibling.layout_key(), corner_b}});
    check(tile_packing.solve() && tile_packing.objective_value() == 2,
          "Anchored layouts can share a bounding box when their occupied tiles are disjoint");
    corner_b.area_origin.first = static_cast<int>(area.pac_width) - corner_b.bounding_width + 1;
    tile_packing.set_blueprint_layouts(
        {{anchor.layout_key(), corner_a}, {sibling.layout_key(), corner_b}});
    check(tile_packing.solve() && tile_packing.objective_value() == 1,
          "Direct anchored placement rejects a footprint beyond the area bounds");
    corner_b.area_origin = {0, 0};
    tile_packing.set_blueprint_layouts(
        {{anchor.layout_key(), corner_a}, {sibling.layout_key(), corner_b}});
    tile_packing.set_render_layouts(true);
    std::ostringstream regional_map;
    auto *previous = std::cout.rdbuf(regional_map.rdbuf());
    const bool rendered = tile_packing.solve();
    std::cout.rdbuf(previous);
    check(rendered && regional_map.str().find("anchored_b [8x8 @ (0,0)") != std::string::npos,
          "The regional map includes selected fixed-site factories");
    tile_packing.set_render_layouts(false);
    areas[0].movable_conduit_outlets = true;
    for (auto &candidate : anchored)
        candidate.area_supply_rates = {{"item_liquid_water", 120}, {"item_gas_inert", 6}};
    check(tile_packing.solve() && tile_packing.objective_value() == 0,
          "An area without Inergen cannot host either consumer");
    areas[0].sources.push_back({"item_gas_inert", "udpipe_unloader_1", 0, 0, 0, 10, {}});
    check(tile_packing.solve() && tile_packing.objective_value() == 1,
          "Two factories must share the area's Inergen budget");
    areas[0].sources.front().limit = 12;
    check(tile_packing.solve() && tile_packing.objective_value() == 2,
          "Water can supply both factories when their combined Inergen demand fits");
    for (auto &candidate : anchored)
        candidate.area_supply_rates.clear();
    areas[0].sources.clear();
    areas[0].movable_conduit_outlets = false;
    corner_b.entities.push_back(occupy(0, 0));
    tile_packing.set_blueprint_layouts(
        {{anchor.layout_key(), corner_a}, {sibling.layout_key(), corner_b}});
    check(tile_packing.solve() && tile_packing.objective_value() == 1,
          "Anchored layouts cannot share an occupied extraction or route tile");

    corner_b.entities.pop_back();
    areas[0].depot_bus = {{"log_hongs_bus_source", 1, 0, 0, 1, 1}};
    corner_a.conveyor_cells[{1, 0}] = CONV_WEST | CONV_EAST;
    corner_a.conveyor_paths = {{{0, 0}, {1, 0}, {2, 0}}};
    corner_a.path_phases = {MaterialPhase::Gas};
    const auto solve_over_depot = [&]
    {
        tile_packing.set_blueprint_layouts(
            {{anchor.layout_key(), corner_a}, {sibling.layout_key(), corner_b}});
        check(tile_packing.solve(), "Regional Depot Bus fixture must solve");
        return tile_packing.objective_value();
    };
    check(solve_over_depot() == 2, "Regional packing allows a pipe above a fixed Depot Bus");
    corner_a.path_phases.front() = MaterialPhase::Solid;
    check(solve_over_depot() == 1, "Regional packing rejects a belt on a fixed Depot Bus");
    corner_a.path_phases.front() = MaterialPhase::Liquid;
    corner_a.entities.push_back(occupy(1, 0));
    check(solve_over_depot() == 1, "Regional packing rejects a facility on a fixed Depot Bus");
    corner_a.entities.pop_back();
    areas[0].depot_limits = {{"log_hongs_bus_source", 1}, {"unloader", 2}};
    areas[0].area_facilities["unloader"] = 1;
    powers["unloader"] = 0;
    for (auto &candidate : anchored)
        candidate.factory_facilities["unloader"] = 1;
    check(solve_over_depot() == 1, "Installed and planned unloaders share the area cap");
    areas[0].depot_limits["unloader"] = 3;
    check(solve_over_depot() == 2, "Two factories may share the same fixed Depot Bus Port");
    areas[0].depot_limits["log_hongs_bus_source"] = 0;
    check(!tile_packing.solve() && tile_packing.status() == "INFEASIBLE",
          "Regional solving rejects already installed Depot Bus pieces above the area cap");
}

void regional_minimum_production()
{
    Product part;
    part.name = "part";
    part.value = 1;
    part.production_time = 60;
    part.mineral_consumption["ore"] = 1;
    part.candidate_area = "first";
    auto other_part = part;
    other_part.candidate_area = "second";
    other_part.recipe_variant = 1;
    auto valuable = part;
    valuable.name = "valuable";
    valuable.value = 10;
    valuable.production_time = 10;
    valuable.candidate_area = "third";
    const std::vector<Product> products{part, other_part, valuable};
    const std::vector<Mineral> resources{{"ore", 6}};
    const std::vector<Fuel> fuels;
    const std::map<std::string, double> powers;
    Region region;
    region.storage = 80000;

    std::vector<Area> areas;
    std::map<std::string, BlueprintLayout> layouts;
    for (const auto &product : products)
    {
        Area area;
        area.name = product.candidate_area;
        area.pac_width = area.pac_height = 4;
        areas.push_back(area);
        BlueprintLayout layout;
        layout.bounding_width = layout.bounding_height = 4;
        layout.fixed_area = area.name;
        layouts.emplace(product.layout_key(), layout);
    }
    const auto solve = [&](std::map<std::string, int> minimums)
    {
        Solver solver(products, resources, areas, fuels, powers, region, minimums);
        solver.set_render_layouts(false);
        solver.set_blueprint_layouts(layouts);
        const auto solved = solver.solve();
        return std::make_pair(solver.status(), solved ? solver.objective_value() : 0);
    };
    check(solve({}) == std::make_pair(std::string("OPTIMAL"), 60.0),
          "Unconstrained planning can spend all ore on the highest-value product");
    check(solve({{"part", 2}, {"valuable", 3}}) == std::make_pair(std::string("OPTIMAL"), 42.0),
          "Minimums sum recipe variants across areas and leave the remaining ore for sale value");
    check(solve({{"part", 2}, {"valuable", 5}}).first == "INFEASIBLE",
          "Individually feasible minimums can exceed the shared resource budget together");
    check(solve({{"unrouted", 1}}).first == "INFEASIBLE",
          "A minimum without a routed candidate must make the regional model infeasible");
}

void regional_depot_plant_supply()
{
    Product consumer;
    consumer.name = "product";
    consumer.value = 1;
    consumer.production_time = 60;
    consumer.depot_plant_rates["crop"] = 50;
    consumer.factory_facilities["consumer"] = 1;
    Product crop;
    crop.name = "crop";
    crop.production_time = 2;
    crop.internal_supply_only = true;
    crop.factory_facilities["grower"] = 1;
    std::vector<Product> products{consumer, crop};

    Area attached;
    attached.name = "attached";
    attached.pac_width = attached.pac_height = attached.pac_depot_width = 4;
    attached.static_depots = {{0, 4, 3, 4}};
    Area free;
    free.name = "free";
    free.pac_width = 8;
    free.pac_height = 4;
    std::vector<Area> areas{attached, free};

    BlueprintLayout factory;
    factory.bounding_width = factory.bounding_height = factory.depot_length = 4;
    auto loop = factory;
    loop.depot_length = 0;
    loop.output_per_minute = 30;
    std::map<std::string, BlueprintLayout> layouts{{"product", factory}, {"crop", loop}};
    std::vector<Mineral> minerals{{"ore", 30}};
    const std::vector<Fuel> fuels;
    const std::map<std::string, double> powers{{"consumer", 1}, {"grower", 2}};
    Region region;
    region.storage = 2880;
    region.base_power = 5;

    auto solve = [&]()
    {
        Solver solver(products, minerals, areas, fuels, powers, region);
        solver.set_render_layouts(false);
        solver.set_blueprint_layouts(layouts);
        check(solver.solve(), "Depot plant regional fixture must solve");
        return solver.objective_value();
    };
    check(solve() == 1, "Two loops can supply a factory from an area without depot frontage");
    areas[1].pac_width = 4;
    check(solve() == 0, "One 30/min loop cannot feed a factory that needs 50/min");
    areas[1].pac_width = 8;
    region.base_power = 4;
    check(solve() == 0, "Standalone loops must count toward regional power use");

    products[0].depot_plant_rates["crop"] = 15;
    areas[0].pac_width = areas[0].pac_depot_width = 8;
    areas[0].static_depots = {{0, 4, 7, 4}};
    areas[1].pac_width = 4;
    region.storage = 5760;
    check(solve() == 2, "Two factories that need 15/min each must be able to share one loop");

    products[0].depot_plant_rates.clear();
    products[0].depot_intermediate_rates["crop"] = 30;
    products[1].mineral_consumption["ore"] = 1;
    check(solve() == 1, "A Depot intermediate supplier feeds an installed consumer");
    minerals.front().limit = 29;
    check(solve() == 0, "Depot intermediate production consumes ore even without sales");
    const double fractional_rate = 92.0 / 3;
    products[0].depot_intermediate_rates["crop"] = fractional_rate;
    layouts.at("crop").output_per_minute = fractional_rate;
    products[1].production_time = 60.0 / fractional_rate;
    minerals.front().limit = 31;
    check(solve() == 1, "Fractional Depot output can supply an equal fractional demand");

    products[1].internal_supply_only = false;
    products[1].value = 1;
    products[1].production_time = 2;
    layouts.at("crop").output_per_minute = 30;
    products[0].depot_intermediate_rates["crop"] = 30;
    Solver depot_minimum(products, minerals, areas, fuels, powers, region,
                         {{"crop", 1}, {"product", 1}});
    depot_minimum.set_render_layouts(false);
    depot_minimum.set_blueprint_layouts(layouts);
    check(!depot_minimum.solve() && depot_minimum.status() == "INFEASIBLE",
          "Output reserved for a Depot consumer cannot also meet a sale minimum");
    products[0].depot_intermediate_rates["crop"] = 29;
    check(depot_minimum.solve() && depot_minimum.objective_value() == 2,
          "Depot surplus can meet a sale minimum");
}

void blueprint(const Dataset &fixture)
{
    BlueprintSolver solver(fixture.facilities, fixture.region.resources, fixture.areas);
    Product target;
    target.name = "sc_valley_battery";
    target.value = 30;
    BlueprintLayout layout;
    check(solver.solve(target, layout), "Fixed battery chain must route");
    check(solver.status() == BlueprintStatus::Success && layout.is_conveyor_feasible,
          "Successful blueprint must be marked routed");
    check(target.production_time == 10 && target.mineral_consumption.at("ferrium_ore") == 10 &&
              target.mineral_consumption.at("originium_ore") == 15,
          "Battery recipe resource accounting");
    check(target.factory_facilities.at("refining_unit") == 2 &&
              target.factory_facilities.at("shredding_unit") == 3 &&
              target.factory_facilities.at("fitting_unit") == 2,
          "Battery facility sizing");
    std::set<std::pair<int, int>> occupied;
    for (const auto &entity : layout.entities)
        for (int x = entity.x; x < entity.x + entity.width; ++x)
            for (int y = entity.y; y < entity.y + entity.height; ++y)
            {
                check(x >= 0 && y >= 0 && x < layout.bounding_width && y < layout.bounding_height,
                      "Facility must fit blueprint bounds");
                check(occupied.insert({x, y}).second, "Facilities must not overlap");
            }
    BlueprintSolver timed_out(fixture.facilities, fixture.region.resources, fixture.areas,
                              {0.0, 1});
    Product timeout_target = target;
    BlueprintLayout timeout_layout;
    check(!timed_out.solve(timeout_target, timeout_layout) &&
              timed_out.status() == BlueprintStatus::Timeout,
          "A zero-time placement search must report timeout, not infeasibility");
    check(!layout.conveyor_cells.empty(), "Expected routed conveyors");
    for (const auto &[cell, mask] : layout.conveyor_cells)
    {
        check(!occupied.count(cell), "Conveyors must not cross facilities");
        check(cell.first >= 0 && cell.second >= 0 && cell.first < layout.bounding_width &&
                  cell.second < layout.bounding_height,
              "Conveyor outside blueprint");
    }
}

void destroy_repair(const Dataset &fixture)
{
    for (const auto &[algorithm, stage] :
         {std::pair{BlueprintAlgorithm::RowExpansion, ProfileStage::BlueprintPlacementRowExpansion},
          std::pair{BlueprintAlgorithm::Greedy, ProfileStage::BlueprintPlacementGreedy}})
    {
        BlueprintOptions options;
        options.algorithm = algorithm;
        options.compaction = CompactionAlgorithm::None;
        options.placement_seconds = 5;
        PlannerProfile profile;
        options.profile = &profile;
        Product target;
        target.name = "sc_valley_battery";
        BlueprintLayout initial, refined;
        BlueprintSolver seed_solver(fixture.facilities, fixture.region.resources, fixture.areas,
                                    options);
        check(seed_solver.solve(target, initial) &&
                  !profile[ProfileStage::BlueprintCompaction].has_value() &&
                  !profile[ProfileStage::BlueprintCompactionDestroyRepair].has_value(),
              "The placer should return its initial battery with compaction disabled");

        profile = PlannerProfile{};
        options.compaction = CompactionAlgorithm::DestroyRepair;
        options.compact_seconds = 2;
        BlueprintSolver repair_solver(fixture.facilities, fixture.region.resources, fixture.areas,
                                      options, &seed_solver);
        check(repair_solver.solve(target, refined) && refined.is_conveyor_feasible &&
                  refined.output_per_minute == 6 &&
                  refined.conveyor_paths.size() == initial.conveyor_paths.size() &&
                  refined.depot_length == initial.depot_length,
              "Destroy-and-repair preserves the routed battery's output and connections");
        const int area = refined.bounding_width * refined.bounding_height;
        const int initial_area = initial.bounding_width * initial.bounding_height;
        check(area <= initial_area && (algorithm != BlueprintAlgorithm::Greedy || area < initial_area),
              "Compaction retains good seeds and improves the greedy battery footprint");
        check(profile[stage].has_value() &&
                  profile[ProfileStage::BlueprintCompactionDestroyRepair].has_value() &&
                  profile[ProfileStage::BlueprintCompactionDestroyRepairRouting].has_value() &&
                  !profile[ProfileStage::BlueprintCompaction].has_value(),
              "Placement and destroy-and-repair should report separate timings");
    }
}

void graph_compaction(const Dataset &fixture)
{
    BlueprintOptions options;
    options.algorithm = BlueprintAlgorithm::RowExpansion;
    options.routing = RoutingAlgorithm::Hybrid;
    options.compaction = CompactionAlgorithm::None;
    Product target;
    target.name = "sc_valley_battery";
    BlueprintSolver seed(fixture.facilities, fixture.region.resources, fixture.areas, options);
    BlueprintLayout initial, refined;
    check(seed.solve(target, initial), "Hybrid routing can produce the full-speed battery seed");

    PlannerProfile profile;
    options.profile = &profile;
    options.compaction = CompactionAlgorithm::ConstraintGraph;
    options.compact_seconds = 1;
    BlueprintSolver solver(fixture.facilities, fixture.region.resources, fixture.areas, options);
    check(solver.solve(target, refined) && refined.is_conveyor_feasible &&
              refined.output_per_minute == initial.output_per_minute &&
              refined.depot_length == initial.depot_length &&
              refined.conveyor_paths.size() == initial.conveyor_paths.size() &&
              refined.bounding_width * refined.bounding_height <=
                  initial.bounding_width * initial.bounding_height &&
              profile[ProfileStage::BlueprintCompactionConstraintGraphRouting].has_value(),
          "Constraint-graph compaction reroutes a legal battery seed and preserves production");
}

void wuling(const std::filesystem::path &root)
{
    const auto reference = Dataset::load(root / "data/wuling");
    check(reference.item_name("item_copper_ore") == "cuprium_ore" &&
              reference.item_name("item_copper_cmpt") == "cuprium_part" &&
              reference.item_name("pyrrolite_part") == "pyrrolite_part",
          "Wuling accepts upstream item IDs alongside the new planner names");
    const auto yinglung = std::find_if(reference.areas.begin(), reference.areas.end(),
                                       [](const Area &area) { return area.name == "yinglung_pass"; });
    check(yinglung != reference.areas.end(), "Yinglung Pass is part of the reference dataset");
    double yinglung_xiragen = 0;
    for (const auto &area : reference.areas)
        for (const auto &source : area.sources)
        {
            if (source.item == "item_liquid_acid")
                check(area.name == "yinglung_pass" || area.name == "marker_stone",
                      "Only Yinglung Pass and Marker Stone receive external acid");
            if (source.item == "item_gas_xiranite" && area.name == "yinglung_pass")
                yinglung_xiragen += source.limit;
        }
    check(yinglung_xiragen == 150, "Both external Xiragen lines feed Yinglung Pass");
    const RecipeGraph yinglung_graph(reference.facilities, reference.region.resources, true,
                                     &*yinglung);
    const auto pyrrolite_assembly = yinglung_graph.plan_target(
        "pyrrolite_part", {}, false, false, yinglung_graph.depot_inputs_for("pyrrolite_part"));
    check(pyrrolite_assembly.target_rate * 60 == 6 &&
              pyrrolite_assembly.depot_intermediates.count("hetonite"),
          "Yinglung's imported gas and local acid support full-speed Pyrrolite assembly");

    auto wide_supply = reference.areas.front();
    wide_supply.sources.erase(
        std::remove_if(wide_supply.sources.begin(), wide_supply.sources.end(),
                       [](const AreaSource &source) { return source.item == "item_liquid_water"; }),
        wide_supply.sources.end());
    for (const auto &source : yinglung->sources)
        if (source.item == "item_liquid_acid" || source.conduit_connection == "north_wuling_xiragen")
            wide_supply.sources.push_back(source);
    const RecipeGraph reference_graph(reference.facilities, reference.region.resources, true,
                                      &wide_supply);
    const auto battery_plan = reference_graph.plan_target("sc_wuling_battery", {}, false, true);
    check(battery_plan.target_rate * 60 == 6 && battery_plan.coproduct_loader &&
              battery_plan.coproduct_rates.at("cuprium") > 0,
          "Full-rate SC Wuling Battery planning can send its surplus Cuprium to the Depot");
    const auto pyrrolite = reference_graph.plan_target("pyrrolite_part", {}, false, true);
    const auto &unloader = reference_graph.facility("unloader");
    const auto &loader = reference_graph.facility("loader_1");
    const auto assembly = reference_graph.plan_target("hetonite_part", {}, false, false,
                                                      {"cuprium", "separator_core"});
    check(assembly.target_rate * 60 == 6 && assembly.depot_intermediates.size() == 2 &&
              !assembly.external_rates.count("cuprium_ore"),
          "Hetonite assembly can receive both intermediates instead of refining ore");
    const auto intermediate = reference_graph.plan_target("hetonite", {}, false, false,
                                                          {"cuprium", "separator_core"});
    check(intermediate.target_rate * 60 == 30 &&
              intermediate.final_recipe->id == "liquid_transmuter_2_solid_copper_enr_1",
          "Equal output Depot recipes prefer the direct gas conversion");
    const auto refinery_plan = reference_graph.plan_target("cuprium", {}, false, false, {}, 2);
    const auto refinery_network = build_factory_network(refinery_plan, "cuprium", loader, unloader);
    check(refinery_plan.target_rate * 60 == 60 &&
              std::count_if(refinery_network.entities.begin(), refinery_network.entities.end(),
                            [&](const FactoryEntity &entity) { return entity.type == loader.name; }) ==
                  2,
          "Two full-speed refineries send their output through separate Depot Loaders");
    check(std::isinf(wide_supply.source_limit("item_liquid_water")) &&
              refinery_plan.external_rates.at("item_liquid_water") > 0 &&
              std::any_of(refinery_network.entities.begin(), refinery_network.entities.end(),
                          [](const FactoryEntity &entity)
                          {
                              return entity.type == "udpipe_unloader_1" && !entity.site &&
                                     entity.item_produced == "item_liquid_water";
                          }),
          "Water uses a movable outlet even without a configured supply");
    auto pyrrolite_network = build_factory_network(
        pyrrolite, "pyrrolite_part", reference_graph.facility("protocol_stash"), unloader);
    const int handoff_loader = static_cast<int>(pyrrolite_network.entities.size());
    check(transfer_depot_intermediate(pyrrolite_network, loader, unloader),
          "A mixed production network can use the Depot for an internal handoff");
    const auto &received = pyrrolite_network.streams.back();
    check(pyrrolite_network.entities[handoff_loader].type == "loader_1" &&
              pyrrolite_network.entities[received.src_entity].is_unloader &&
              pyrrolite_network.entities[handoff_loader].input_rates.at(received.item) ==
                  received.rate,
          "A Depot handoff must return exactly the unloaded intermediate flow");

    BlueprintLayout crossing;
    const auto terminal = [](int x, int y, bool input, TransportMedium type, int dx, int dy)
    {
        PlacedBlueprintEntity entity;
        entity.x = x;
        entity.y = y;
        entity.width = entity.height = 1;
        entity.ports.push_back({x, y, input, dx, dy, type, {}});
        return entity;
    };
    BlueprintLayout adjacent;
    adjacent.entities = {terminal(0, 0, false, TransportMedium::Pipe, 1, 0),
                         terminal(1, 0, true, TransportMedium::Pipe, -1, 0)};
    std::vector<StreamLink> adjacent_links{{0, 0, 1, 0, "gas", 0.1, {}, MaterialPhase::Gas}};
    check(!route_conveyors(adjacent, adjacent_links, 2, 1).feasible,
          "Adjacent machines normally need a pipe tile");
    adjacent.entities.front().type = "log_pipe_conditioner";
    check(route_conveyors(adjacent, adjacent_links, 2, 1).feasible &&
              adjacent.conveyor_cells.empty() && adjacent.conveyor_paths.front().size() == 2,
          "A pipe control port docks directly to a facing pipe port");

    crossing.entities = {terminal(0, 3, false, TransportMedium::Solid, 1, 0),
                         terminal(6, 3, true, TransportMedium::Solid, -1, 0),
                         terminal(3, 0, false, TransportMedium::Pipe, 0, 1),
                         terminal(3, 6, true, TransportMedium::Pipe, 0, -1)};
    std::vector<StreamLink> crossing_links{{0, 0, 1, 0, "ore", 0.5},
                                           {2, 0, 3, 0, "water", 0.5, {}, MaterialPhase::Liquid}};
    check(!route_conveyors(crossing, crossing_links, 7, 7).feasible,
          "Mixed crossings require an explicit area setting");
    check(route_conveyors(crossing, crossing_links, 7, 7,
                          std::chrono::steady_clock::time_point::max(), true, true)
                  .feasible &&
              crossing.pipe_belt_crossings.size() == 1,
          "A supported elevated pipe can cross a straight belt");
    check(route_conveyors(crossing, crossing_links, 7, 7,
                          PlannerProfile::Clock::time_point::max(), true, true, {},
                          {RoutingAlgorithm::Hybrid})
                  .feasible &&
              crossing.pipe_belt_crossings.size() == 1,
          "Hybrid routing keeps the same perpendicular belt and pipe crossing rules");

    BlueprintLayout over_depot;
    over_depot.depot_bus = {{"log_hongs_bus", 1, 0, 0, 1, 1}};
    over_depot.entities = {terminal(0, 0, false, TransportMedium::Pipe, 1, 0),
                           terminal(3, 0, true, TransportMedium::Pipe, -1, 0)};
    std::vector<StreamLink> depot_link{{0, 0, 1, 0, "feed", 0.1, {}, MaterialPhase::Gas}};
    for (const auto phase : {MaterialPhase::Gas, MaterialPhase::Liquid})
    {
        depot_link.front().phase = phase;
        check(route_conveyors(over_depot, depot_link, 4, 1).feasible &&
                  over_depot.conveyor_cells.count({1, 0}),
              "Gas and liquid can route above a Depot Bus tile at a port approach");
    }
    over_depot.blocked_tiles = {{2, 0}};
    check(!route_conveyors(over_depot, depot_link, 4, 1).feasible,
          "Other fixed infrastructure still blocks overhead pipes");
    over_depot.blocked_tiles.clear();
    depot_link.front().phase = MaterialPhase::Solid;
    for (auto &entity : over_depot.entities)
        entity.ports.front().type = TransportMedium::Solid;
    check(!route_conveyors(over_depot, depot_link, 4, 1).feasible,
          "A Depot Bus tile blocks a solid belt");

    auto data = Dataset::load(root / "tests/fixtures/wuling");
    auto &area = data.areas.front();
    check(data.products.size() == 12 && area.depot_bus.size() == 3,
          "Load Wuling offers and connected Depot Bus pieces");
    check(area.depot_limits.at("log_hongs_bus") == 2 &&
              area.installed_facility_count("log_hongs_bus") == 2,
          "Read area Depot limits and count installed bus sections");
    auto over_limit = area;
    over_limit.depot_limits["log_hongs_bus"] = 1;
    rejects([&] { validate_area_installations(over_limit, data.facilities); }, "Depot limit exceeded");
    auto disconnected = area;
    disconnected.depot_bus[1].x = 25;
    rejects([&] { validate_area_installations(disconnected, data.facilities); }, "disconnected");

    PlannerProfile profile;
    BlueprintOptions options;
    options.profile = &profile;
    options.local_area = &area;
    options.automatic_recipes = true;
    BlueprintSolver solver(data.facilities, data.region.resources, data.areas, options);
    Product copper;
    copper.name = "cuprium_part";
    copper.candidate_area = area.name;
    copper.value = 1;
    BlueprintLayout layout;
    check(solver.solve(copper, layout) && layout.output_per_minute == 30,
          "Route full-speed Cuprium Part with water and sewage");
    check(profile[ProfileStage::BlueprintPlacementCpSatCompactProbe].has_value(),
          "Small anchored networks run the compact placement probe");
    check(layout.fixed_area == area.name &&
              std::count(layout.path_phases.begin(), layout.path_phases.end(),
                         MaterialPhase::Liquid) == 2,
          "Wuling layout must include both physical liquid routes");
    const auto matches_depot = [](const BlueprintLayout &blueprint, const Area &host)
    {
        return blueprint.depot_bus.size() == host.depot_bus.size() &&
               std::equal(blueprint.depot_bus.begin(), blueprint.depot_bus.end(), host.depot_bus.begin(),
                          [&](const DepotBusPiece &local, const DepotBusPiece &fixed)
        {
            return local.facility == fixed.facility && local.width == fixed.width &&
                   local.height == fixed.height && local.rotation == fixed.rotation &&
                   local.x + blueprint.area_origin.first == fixed.x &&
                   local.y + blueprint.area_origin.second == fixed.y;
        });
    };
    check(matches_depot(layout, area), "Wuling blueprints retain the fixed Depot Bus facility geometry");
    check(std::any_of(layout.entities.begin(), layout.entities.end(), [](const auto &entity)
                      { return entity.type == "power_diffuser_2" && entity.code == "XP"; }) &&
              std::all_of(layout.entities.begin(), layout.entities.end(), [](const auto &entity)
                          {
                              return entity.type != "power_diffuser_1" &&
                                     entity.code == uppercase_facility_code(entity.code);
                          }),
          "Wuling uses Xiranite Pylons and uppercase facility codes");
    const RecipeGraph component_graph(data.facilities, data.region.resources, true, &area);
    const auto part_inputs = component_graph.depot_inputs_for("cuprium_part", &data.areas);
    check(part_inputs.count("cuprium") &&
              !component_graph.depot_inputs_for("cuprium", &data.areas).count("cuprium_ore") &&
              component_graph.depot_inputs_for("sandleaf", &data.areas).empty(),
          "Component discovery cuts solid intermediates and keeps ore and seed loops local");
    Facility stages;
    stages.recipes.resize(3);
    stages.recipes[0].ingredients = {{"component", 1, MaterialPhase::Solid, {}}};
    stages.recipes[0].products = {{"assembly", 1, MaterialPhase::Solid, {}}, {"waste", 1, MaterialPhase::Liquid, {}}};
    stages.recipes[1].ingredients = {{"waste", 1, MaterialPhase::Liquid, {}}};
    stages.recipes[1].products = {{"component", 1, MaterialPhase::Solid, {}}};
    stages.recipes[2].ingredients = {{"cuprium_ore", 1, MaterialPhase::Solid, {}}};
    stages.recipes[2].products = {{"component", 1, MaterialPhase::Solid, {}}};
    const std::vector<Facility> feedback_facilities{stages};
    const RecipeGraph feedback(feedback_facilities, data.region.resources, true, &area);
    check(feedback.depot_inputs_for("assembly", &data.areas).empty(),
          "A co-product pipe loop stays local even if its solid return can be made from ore");
    PlannerProfile greedy_profile;
    auto greedy_options = options;
    greedy_options.algorithm = BlueprintAlgorithm::Greedy;
    greedy_options.profile = &greedy_profile;
    BlueprintSolver greedy(data.facilities, data.region.resources, data.areas, greedy_options);
    auto greedy_copper = copper;
    BlueprintLayout greedy_layout;
    check(greedy.solve(greedy_copper, greedy_layout) && greedy_layout.output_per_minute == 30 &&
              greedy_layout.is_conveyor_feasible && matches_depot(greedy_layout, area) &&
              std::count(greedy_layout.path_phases.begin(), greedy_layout.path_phases.end(),
                         MaterialPhase::Liquid) == 2,
          "Greedy placement routes full-speed Cuprium Part with fixed area connections");
    check(greedy_profile[ProfileStage::BlueprintPlacementGreedy].has_value() &&
              !greedy_profile[ProfileStage::BlueprintPlacementModel].has_value(),
          "Greedy placement bypasses the CP-SAT facility model");
    auto portable = area;
    portable.name = "portable";
    portable.movable_conduit_outlets = true;
    portable.rebuilding_port.reset();
    auto portable_options = greedy_options;
    portable_options.local_area = &portable;
    BlueprintSolver portable_solver(data.facilities, data.region.resources, data.areas,
                                    portable_options);
    auto portable_copper = copper;
    portable_copper.candidate_area = portable.name;
    BlueprintLayout portable_layout;
    check(portable_solver.solve(portable_copper, portable_layout) &&
              !portable_layout.alternate_sites.empty(),
          "Anchored blueprints offer verified sites with standard Depot logistics");

    auto vertical = portable;
    vertical.name = "vertical";
    std::swap(vertical.pac_width, vertical.pac_height);
    for (auto &piece : vertical.depot_bus)
    {
        const int x = piece.x;
        piece.x = piece.y;
        piece.y = static_cast<int>(portable.pac_width) - x - piece.width;
        std::swap(piece.width, piece.height);
        piece.rotation = (piece.rotation + 90) % 360;
    }
    portable_options.local_area = &vertical;
    BlueprintSolver vertical_solver(data.facilities, data.region.resources, data.areas,
                                    portable_options, &portable_solver);
    portable_copper.candidate_area = vertical.name;
    BlueprintLayout vertical_layout;
    check(vertical_solver.solve(portable_copper, vertical_layout, true) &&
              vertical_layout.output_per_minute == 30 && matches_depot(vertical_layout, vertical) &&
              vertical_layout.bounding_width == portable_layout.bounding_height &&
              vertical_layout.bounding_height == portable_layout.bounding_width &&
              !vertical_layout.overlaps_depot_bus(vertical.depot_bus, vertical_layout.area_origin),
          "A cached blueprint can dock to a rotated Depot Bus without running placement again");
    auto repair_options = greedy_options;
    repair_options.algorithm = BlueprintAlgorithm::CpSat;
    repair_options.compaction = CompactionAlgorithm::DestroyRepair;
    BlueprintSolver repair(data.facilities, data.region.resources, data.areas, repair_options);
    auto repair_copper = copper;
    BlueprintLayout repair_layout;
    check(repair.solve(repair_copper, repair_layout) && repair_layout.output_per_minute == 30 &&
              repair_layout.is_conveyor_feasible && matches_depot(repair_layout, area) &&
              std::count(repair_layout.path_phases.begin(), repair_layout.path_phases.end(),
                         MaterialPhase::Liquid) == 2,
          "Destroy-and-repair preserves the anchored Depot and pipe connections");
    greedy_options.depot_components = true;
    BlueprintSolver modular(data.facilities, data.region.resources, data.areas, greedy_options);
    auto modular_part = copper;
    BlueprintLayout part_layout;
    check(modular.solve(modular_part, part_layout) && part_layout.output_per_minute == 30 &&
              modular_part.depot_intermediate_rates.at("cuprium") == 30 &&
              !modular_part.mineral_consumption.count("cuprium_ore") &&
              std::any_of(part_layout.entities.begin(), part_layout.entities.end(),
                          [](const auto &entity) { return entity.type == "loader_1"; }) &&
              !part_layout.alternate_sites.empty(),
          "Modular Cuprium Part uses a Depot component and has reusable bus positions");
    auto moved = part_layout;
    moved.bind_to_area(area, part_layout.alternate_sites.front().origin);
    check(moved.area_origin != part_layout.area_origin && matches_depot(moved, area) &&
              !moved.overlaps_depot_bus(area.depot_bus, moved.area_origin) &&
              moved.conveyor_paths == part_layout.conveyor_paths,
          "Moving a Depot stage preserves its routed geometry");
    BlueprintLayout reused;
    check(solver.solve(copper, reused, true) && reused.fixed_area == area.name &&
              reused.area_origin == layout.area_origin && reused.path_phases == layout.path_phases,
          "A cached Wuling route must keep its source geometry and transport media");
    auto shifted = area;
    shifted.name = "shifted";
    shifted.pac_width += 3;
    for (auto &piece : shifted.depot_bus)
        piece.x += 3;
    for (auto &source : shifted.sources)
        source.x += 3;
    shifted.rebuilding_port->x += 3;
    auto shifted_options = options;
    shifted_options.local_area = &shifted;
    BlueprintSolver shifted_solver(data.facilities, data.region.resources, data.areas,
                                   shifted_options, &solver);
    auto shifted_copper = copper;
    shifted_copper.candidate_area = shifted.name;
    check(shifted_solver.solve(shifted_copper, reused, true) &&
              reused.fixed_area == shifted.name &&
              reused.area_origin.first == layout.area_origin.first + 3 &&
              reused.area_origin.second == layout.area_origin.second &&
              reused.conveyor_paths == layout.conveyor_paths && matches_depot(reused, shifted),
          "Reuse one Wuling route at a translated set of physical connections");
    auto shifted_bus = shifted;
    shifted_bus.name = "misaligned";
    shifted_bus.pac_height += 8;
    for (auto &piece : shifted_bus.depot_bus)
        piece.y += 8;
    shifted_options.local_area = &shifted_bus;
    BlueprintSolver misaligned_solver(data.facilities, data.region.resources, data.areas,
                                      shifted_options, &solver);
    check(!misaligned_solver.solve(shifted_copper, reused, true),
          "Matching supply rates do not make a misaligned Depot Bus compatible");
    auto alternative_facilities = data.facilities;
    for (auto &facility : alternative_facilities)
    {
        const auto refinery = std::find_if(facility.recipes.begin(), facility.recipes.end(),
                                           [](const Recipe &recipe)
                                           { return recipe.id == "furnance_copper_nugget_1"; });
        if (refinery == facility.recipes.end())
            continue;
        auto alternative = *refinery;
        alternative.id = alternative.name = "alternate_cuprium_feed";
        for (auto &ingredient : alternative.ingredients)
            if (ingredient.item == "cuprium_ore")
                ingredient.item = "item_carbon_mtl";
        facility.recipes.push_back(std::move(alternative));
    }
    BlueprintSolver alternatives(alternative_facilities, data.region.resources, data.areas,
                                 options, &solver);
    auto first = copper;
    check(alternatives.solve(first, reused), "Route the primary Cuprium recipe network");
    const auto variants = alternatives.solve_alternatives(first);
    check(!variants.empty() && variants.front().second.output_per_minute == 30 &&
              first.mineral_consumption != variants.front().first.mineral_consumption &&
              variants.front().first.layout_key() != first.layout_key(),
          "Retain a full-speed blueprint with a different upstream recipe and mineral bill");
    const auto pump = std::find_if(layout.entities.begin(), layout.entities.end(),
                                   [](const auto &entity) { return entity.type == "pump_1"; });
    check(pump != layout.entities.end() && pump->x + layout.area_origin.first == 1 &&
              pump->y + layout.area_origin.second == 15,
          "The routed fluid pump must use the configured extraction tile");
    check(copper.factory_facilities.at("liquid_cleaner_1") == 1,
          "The refinery must route its co-product to a treatment facility");
    rejects([&] { enkad_blueprint(layout, data.facilities); }, "does not support pipes");
    auto depot_output = area;
    depot_output.output_to_depot_bus = true;
    auto depot_options = options;
    depot_options.local_area = &depot_output;
    BlueprintSolver depot_solver(data.facilities, data.region.resources, data.areas, depot_options);
    auto depot_product = copper;
    BlueprintLayout depot_layout;
    check(depot_solver.solve(depot_product, depot_layout) &&
              depot_product.factory_facilities.count("loader_1") &&
              depot_layout.depot_length > layout.depot_length,
          "A depot-loader output occupies an additional physical attachment");
    Product sandleaf;
    sandleaf.name = "sandleaf";
    sandleaf.internal_supply_only = true;
    check(solver.solve(sandleaf, depot_layout) && depot_layout.output_per_minute == 30 &&
              sandleaf.factory_facilities.count("loader_1"),
          "A dry Wuling crop module routes its harvest to a bus-mounted Depot Loader");

    std::map<std::string, double> powers;
    for (const auto &facility : data.facilities)
        powers[facility.name] = facility.power;
    const std::vector<Product> candidates{copper};
    Solver regional(candidates, data.region.resources, data.areas, data.fuels, powers, data.region);
    regional.set_render_layouts(false);
    regional.set_blueprint_layouts({{copper.layout_key(), layout}});
    check(regional.solve() && regional.objective_value() > 0 &&
              regional.objective_value() <= layout.output_per_minute,
          "A fixed extraction site cannot be packed twice");

    Product delivery = copper;
    delivery.rebuilding = true;
    delivery.value = 0;
    BlueprintLayout rebuilding;
    check(solver.solve(delivery, rebuilding) &&
              delivery.factory_facilities.at("wonder_supply_port_1") == 1,
          "Route a dedicated rebuilding delivery to its configured port");

    auto select_final = [&](const std::string &item, const std::string &id)
    {
        auto selected = data.facilities;
        for (auto &facility : selected)
            facility.recipes.erase(std::remove_if(facility.recipes.begin(), facility.recipes.end(),
                                                  [&](const Recipe &recipe)
                                                  {
                                                      return recipe.id != id &&
                                                             std::any_of(
                                                                 recipe.products.begin(),
                                                                 recipe.products.end(),
                                                                 [&](const RecipeProduct &output)
                                                                 { return output.item == item; });
                                                  }),
                                   facility.recipes.end());
        return selected;
    };
    const std::string xiranite = "xiranite";
    auto stable = select_final(xiranite, "xiranite_oven_xiranite_powder_2");
    RecipeGraph stable_graph(stable, data.region.resources, true, &area);
    const auto plan = stable_graph.plan_target(xiranite);
    check(std::abs(plan.external_rates.at("item_gas_inert") - 0.1) < 1e-8,
          "The Stable environment needs a continuous gas feed");
    const auto network = build_factory_network(
        plan, xiranite, stable_graph.facility("protocol_stash"), stable_graph.facility("unloader"));
    const auto &forge = network.entities.at(network.root_entity_id);
    check(forge.climate_provider >= 0 &&
              network.entities[forge.climate_provider].type == "vaporizer_1",
          "Climate-dependent recipes must reach a physically placed disperser");
    BlueprintSolver climate_solver(stable, data.region.resources, data.areas, options);
    Product stable_product;
    stable_product.name = xiranite;
    BlueprintLayout climate_layout;
    check(climate_solver.solve(stable_product, climate_layout) &&
              climate_layout.output_per_minute == 30,
          "Physically route full-speed Stable Xiranite");
    const auto disperser =
        std::find_if(climate_layout.entities.begin(), climate_layout.entities.end(),
                     [](const auto &entity) { return entity.type == "vaporizer_1"; });
    const auto placed_forge =
        std::find_if(climate_layout.entities.begin(), climate_layout.entities.end(),
                     [](const auto &entity) { return entity.type == "xiranite_oven_1"; });
    check(disperser != climate_layout.entities.end() &&
              placed_forge != climate_layout.entities.end() &&
              placed_forge->x >= disperser->x - 7 && placed_forge->y >= disperser->y - 7 &&
              placed_forge->x + placed_forge->width <= disperser->x + disperser->width + 7 &&
              placed_forge->y + placed_forge->height <= disperser->y + disperser->height + 7,
          "The entire forge footprint is inside the configured gaseous environment");
    auto no_climate = area;
    no_climate.climates.clear();
    RecipeGraph unavailable(stable, data.region.resources, true, &no_climate);
    rejects([&] { unavailable.plan_target(xiranite); }, "missing climate configuration");

    auto activated = select_final(xiranite, "liquid_transmuter_2_solid_xiranite_powder_1");
    RecipeGraph gas_graph(activated, data.region.resources, true, &area);
    const auto activation_plan = gas_graph.plan_target(xiranite);
    check(std::abs(activation_plan.external_rates.at("item_gas_xiranite") - 0.6) < 1e-8,
          "Activation must add six gas per minute to ordinary recipe consumption");
    const auto gas_network =
        build_factory_network(activation_plan, xiranite, gas_graph.facility("protocol_stash"),
                              gas_graph.facility("unloader"));
    const auto &transmuter = gas_network.entities.at(gas_network.root_entity_id);
    check(std::any_of(gas_network.streams.begin(), gas_network.streams.end(),
                      [&](const StreamLink &link)
                      {
                          return link.dst_entity == transmuter.id &&
                                 link.dst_port_idx == transmuter.activation_port &&
                                 link.phase == MaterialPhase::Gas &&
                                 std::abs(link.rate - 0.1) < 1e-8;
                      }),
          "Activation uses its dedicated gas port and exact feed");
    auto limited = area;
    limited.sources.erase(limited.sources.begin() + 2);
    RecipeGraph insufficient(activated, data.region.resources, true, &limited);
    rejects([&] { insufficient.plan_target(xiranite); }, "Infeasible production balance");

    RecipeGraph crops(data.facilities, data.region.resources, true, &area);
    const auto crop_plan = crops.plan_target("jincao");
    check(std::abs(crop_plan.target_rate - 0.5) < 1e-8 &&
              std::abs(crop_plan.external_rates.at("item_liquid_water") - 0.5) < 1e-8 &&
              !crop_plan.startup_stock.empty(),
          "Hydroponic Jincao provides net output after recycling one flower per seed");
    RecipeGraph drink_graph(data.facilities, reference.region.resources, true, &area);
    const auto drink_plan = drink_graph.plan_target("jincao_drink", {}, true);
    check(drink_plan.depot_plants.count("jincao") &&
              std::none_of(drink_plan.steps.begin(), drink_plan.steps.end(), [](const auto &step)
                           { return step.facility->name == "planting_unit"; }),
          "Wuling crop consumers can import Jincao through the Depot");

    const auto array_plan = crops.plan_target("item_copper_enr_heng");
    const auto array_network =
        build_factory_network(array_plan, "item_copper_enr_heng", crops.facility("protocol_stash"),
                              crops.facility("unloader"));
    check(array_network.entities[array_network.root_entity_id].type == "array_belt" &&
              std::count_if(array_network.entities.begin(), array_network.entities.end(),
                            [](const auto &entity) { return entity.projection != nullptr; }) == 2,
          "An Equilibrium Array uses overlapping L and T projections on a belt tile");
}



void depot_plant_blueprints(const Dataset &data)
{
    BlueprintOptions options;
    options.automatic_recipes = true;
    options.algorithm = BlueprintAlgorithm::RowExpansion;
    options.depot_plants = true;
    BlueprintSolver solver(data.facilities, data.region.resources, data.areas, options);
    Product battery;
    battery.name = "hc_valley_battery";
    BlueprintLayout layout;
    check(solver.solve(battery, layout) && layout.output_per_minute == 6 &&
              battery.depot_plant_rates == std::map<std::string, double>{{"sandleaf", 50}} &&
              layout.startup_stock.empty() && !battery.factory_facilities.count("planting_unit"),
          "A depot-fed HC Battery blueprint must keep its full-speed plant demand and omit growers");
    options.allow_overpasses = false;
    BlueprintSolver ground_solver(data.facilities, data.region.resources, data.areas, options);
    Product canned;
    canned.name = "canned_citrome_c";
    check(ground_solver.solve(canned, layout) &&
              canned.depot_plant_rates == std::map<std::string, double>{{"citrome", 15}},
          "A depot-fed Citrome factory must route on the ground layer");
    const auto exported = enkad_blueprint(layout, data.facilities);
    int plant_unloaders = 0;
    for (const auto &entity : exported.at("layers").at(0).at("entities"))
        if (entity.at("entityId") == 7 &&
            entity.at("entityData").at("value").at("portItems").at(0).at("itemId") == 45)
            ++plant_unloaders;
    check(plant_unloaders == 1, "The EnKAD factory must have a Citrome unloader");
}

void narrow_row_expansion(const Dataset &fixture)
{
    BlueprintOptions options;
    options.algorithm = BlueprintAlgorithm::RowExpansion;
    options.blueprint_size = {15, 30};
    BlueprintSolver solver(fixture.facilities, fixture.region.resources, fixture.areas, options);
    Product target;
    target.name = "sc_valley_battery";
    BlueprintLayout layout;
    check(solver.solve(target, layout) && layout.is_conveyor_feasible &&
              layout.bounding_width == 15 && layout.depot_length == 15 &&
              layout.bounding_height <= 30 && layout.output_per_minute == 6,
          "Row expansion must route a full-speed battery factory at the depot width");
    for (const auto &entity : layout.entities)
        if (entity.is_unloader)
            check(entity.y + entity.height == layout.bounding_height,
                  "Unloaders must stay on the depot edge during row expansion");
}

void row_expansion_ports_and_plants(const Dataset &data)
{
    auto solve = [&](const std::string &name, int width, int height)
    {
        BlueprintOptions options;
        options.algorithm = BlueprintAlgorithm::RowExpansion;
        options.automatic_recipes = true;
        options.allow_overpasses = false;
        options.blueprint_size = {width, height};
        BlueprintSolver solver(data.facilities, data.region.resources, data.areas, options);
        Product target;
        target.name = name;
        BlueprintLayout layout;
        check(solver.solve(target, layout) && layout.is_conveyor_feasible &&
                  layout.bounding_width <= width && layout.bounding_height <= height &&
                  layout.output_per_minute == 30,
              name + " must route at full speed inside the test bounds");
        check_power_coverage(data, target, layout);
        check(!enkad_blueprint(layout, data.facilities).at("layers").at(0).at("entities").empty(),
              name + " must export with its selected ports and orientations");
        return layout;
    };

    const auto crust = solve("origocrust", 3, 25);
    check(crust.bounding_width == crust.depot_length && crust.bounding_width == 3,
          "Alternate belt ports must leave pylon space within Origocrust's depot width");
    const auto vertical = solve("sandleaf", 9, 15);
    check(vertical.startup_stock.at("sandleaf") == 2,
          "Rotating a plant module must retain the straight loop's startup stock");
    const auto folded = solve("sandleaf", 11, 13);
    check(folded.startup_stock.at("sandleaf") > vertical.startup_stock.at("sandleaf"),
          "The folded return conveyor needs additional startup stock");
    const auto seeds = solve("sandleaf_seed", 9, 25);
    check(seeds.depot_length == 0, "A rotated seed loop runs independently of the depot");
}

int main(int argc, char **argv)
{
    try
    {
        check(argc == 2, "Expected repository path");
        log_level = LogLevel::Warning;
        const auto root = std::filesystem::path(argv[1]);
        const auto fixture = Dataset::load(root / "data/test");
        command_line();
        facility_label_width();
        layout_geometry();
        routed_compaction();
        hybrid_routing();
        dependencies(fixture);
        invalid_datasets(root);
        const auto imported = Dataset::load(root / "data/valley_iv");
        check(imported.products.size() == 14,
              "All Valley IV sale products must be loaded automatically");
        std::map<std::string, double> prices;
        for (const auto &product : imported.products)
            prices[product.name] = product.value;
        check(prices.at("hc_valley_battery") == 70 && prices.at("amethyst_bottle") == 2 &&
                  prices.at("steel_part") == 3,
              "Imported regional prices must match source offers");
        const auto refinery =
            std::find_if(imported.facilities.begin(), imported.facilities.end(),
                         [](const Facility &facility) { return facility.name == "refining_unit"; });
        check(refinery != imported.facilities.end() && !refinery->inputs.empty(),
              "Imported refinery ports");
        production_flows(imported);
        standalone_seed_loop(imported);
        plant_templates(imported);
        full_speed_battery(imported);
        placement_fallback(imported);
        shared_layout(imported);
        powered_blueprint(imported);
        regional_model();
        regional_minimum_production();
        regional_depot_plant_supply();
        blueprint(fixture);
        destroy_repair(fixture);
        graph_compaction(fixture);
        wuling(root);

        narrow_row_expansion(fixture);
        row_expansion_ports_and_plants(imported);
        depot_plant_blueprints(imported);
        std::cout << "Planner regression checks passed\n";
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
