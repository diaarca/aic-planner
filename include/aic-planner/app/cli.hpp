#pragma once

#include "aic-planner/blueprint/blueprint_options.hpp"
#include "aic-planner/logging.hpp"
#include <optional>
#include <string>
#include <utility>

namespace aic
{
enum class Command
{
    Plan,
    Validate,
    ListProducts,
    ListSeedLoops,
    Help
};
enum class TargetKind
{
    SaleProduct,
    Seed,
    Plant
};
struct CliOptions
{
    Command command = Command::Plan;
    TargetKind target_kind = TargetKind::SaleProduct;
    std::string folder;
    std::string target;
    std::string enkad_directory;
    bool no_layouts = false;
    bool show_recipe_graph = false;
    bool show_production_network = false;
    bool show_blueprints = false;
    bool blueprints_only = false;
    bool profile = false;
    bool depot_components = false;
    std::optional<bool> depot_plants;
    double solve_seconds = 30.0;
    double placement_seconds = 2.0;
    double compact_seconds = 0.0;
    std::optional<std::pair<int, int>> blueprint_size;
    std::optional<BlueprintAlgorithm> blueprint_algorithm;
    LogLevel verbosity = LogLevel::Info;
};
CliOptions parse_cli(int argc, const char *const argv[]);
std::string cli_usage();
} // namespace aic
