#include "aic-planner/app/cli.hpp"
#include <charconv>
#include <cmath>
#include <stdexcept>

namespace aic
{
std::string cli_usage()
{
    return "Usage: aic_planner [--log-level error|warning|info|debug] [--profile] [--validate] "
           "[--list-products] [--product name] [--blueprints-only] [--solve-seconds seconds] "
           "[--min-production NAME=RATE]... "
           "[--show-recipe-graph] [--show-production-network] [--show-blueprints] "
           "[--blueprint-algorithm cp-sat|cp-sat-grouped|row-expansion|greedy] "
           "[--routing-algorithm pathfinder|hybrid] "
           "[--compaction-algorithm line-deletion|destroy-repair|constraint-graph|none] "
           "[--blueprint-size WIDTHxHEIGHT] [--depot-plants|--embedded-plants] "
           "[--depot-components|--no-depot-components] "
           "[--placement-seconds seconds] "
           "[--compact-seconds seconds] "
           "[--export-enkad directory] [--seed-loop seed] "
           "[--plant-loop plant] [--list-seed-loops] <data_folder>\n"
           "Valley IV defaults to row-expansion placement, pathfinder routing, and line-deletion "
           "compaction.\n"
           "Wuling defaults to greedy placement, hybrid routing, constraint-graph compaction, "
           "and --depot-components.\n"
           "Both regions default to --depot-plants.\n"
           "--min-production requires a minimum net rate in whole units per minute for a "
           "sellable product during regional planning. Repeat for different products.\n";
}

CliOptions parse_cli(int argc, const char *const argv[])
{
    CliOptions options;
    auto set_command = [&](Command command)
    {
        if (options.command != Command::Plan && options.command != command)
            throw std::invalid_argument(
                "Choose one of --validate, --list-products, or --list-seed-loops");
        options.command = command;
    };
    auto set_target = [&](TargetKind kind, const std::string &target)
    {
        if (!options.target.empty())
            throw std::invalid_argument(
                "Choose one target: --product, --seed-loop, or --plant-loop");
        options.target_kind = kind;
        options.target = target;
    };
    for (int index = 1; index < argc; ++index)
    {
        const std::string argument = argv[index];
        auto value = [&]() -> std::string
        {
            if (index + 1 == argc || std::string(argv[index + 1]).rfind("--", 0) == 0)
                throw std::invalid_argument("Missing value for " + argument);
            const std::string result = argv[++index];
            if (result.empty())
                throw std::invalid_argument("Empty value for " + argument);
            return result;
        };
        if (argument == "--help")
        {
            options.command = Command::Help;
            return options;
        }
        if (argument == "--log-level")
            options.verbosity = parse_log_level(value());
        else if (argument == "--solve-seconds" || argument == "--placement-seconds" ||
                 argument == "--compact-seconds")
        {
            const auto text = value();
            size_t parsed = 0;
            double seconds;
            const auto error = argument + " must be a positive finite number";
            try
            {
                seconds = std::stod(text, &parsed);
            }
            catch (const std::logic_error &)
            {
                throw std::invalid_argument(error);
            }
            if (parsed != text.size() || !std::isfinite(seconds) || seconds <= 0)
                throw std::invalid_argument(error);
            if (argument == "--solve-seconds")
                options.solve_seconds = seconds;
            else if (argument == "--placement-seconds")
                options.placement_seconds = seconds;
            else
                options.compact_seconds = seconds;
        }
        else if (argument == "--depot-components" || argument == "--no-depot-components")
        {
            const bool depot = argument == "--depot-components";
            if (options.depot_components.has_value() && *options.depot_components != depot)
                throw std::invalid_argument(
                    "Choose one of --depot-components or --no-depot-components");
            options.depot_components = depot;
        }
        else if (argument == "--product")
            set_target(TargetKind::SaleProduct, value());
        else if (argument == "--min-production")
        {
            const auto target = value();
            const auto separator = target.find('=');
            const auto error = "--min-production requires NAME=RATE with a positive whole rate";
            if (separator == std::string::npos || separator == 0)
                throw std::invalid_argument(error);
            int rate = 0;
            const auto end = target.data() + target.size();
            const auto result = std::from_chars(target.data() + separator + 1, end, rate);
            if (result.ec != std::errc{} || result.ptr != end || rate <= 0)
                throw std::invalid_argument(error);
            const auto name = target.substr(0, separator);
            if (!options.minimum_production.emplace(name, rate).second)
                throw std::invalid_argument("Duplicate --min-production target: " + name);
        }
        else if (argument == "--blueprint-algorithm")
        {
            const auto algorithm = value();
            if (algorithm == "cp-sat" || algorithm == "cp-sat-unstaged" || algorithm == "unstaged")
                options.blueprint_algorithm = BlueprintAlgorithm::CpSat;
            else if (algorithm == "cp-sat-grouped" || algorithm == "staged")
                options.blueprint_algorithm = BlueprintAlgorithm::CpSatGrouped;
            else if (algorithm == "greedy")
                options.blueprint_algorithm = BlueprintAlgorithm::Greedy;
            else if (algorithm == "row-expansion")
                options.blueprint_algorithm = BlueprintAlgorithm::RowExpansion;
            else
                throw std::invalid_argument("Unknown blueprint algorithm '" + algorithm +
                                            "'; choose cp-sat, cp-sat-grouped, row-expansion, or greedy");
        }
        else if (argument == "--compaction-algorithm")
        {
            const auto algorithm = value();
            if (algorithm == "line-deletion")
                options.compaction_algorithm = CompactionAlgorithm::LineDeletion;
            else if (algorithm == "destroy-repair")
                options.compaction_algorithm = CompactionAlgorithm::DestroyRepair;
            else if (algorithm == "constraint-graph")
                options.compaction_algorithm = CompactionAlgorithm::ConstraintGraph;
            else if (algorithm == "none")
                options.compaction_algorithm = CompactionAlgorithm::None;
            else
                throw std::invalid_argument("Unknown compaction algorithm '" + algorithm +
                                            "'; choose line-deletion, destroy-repair, constraint-graph, or none");
        }
        else if (argument == "--routing-algorithm")
        {
            const auto algorithm = value();
            if (algorithm == "pathfinder")
                options.routing_algorithm = RoutingAlgorithm::Pathfinder;
            else if (algorithm == "hybrid")
                options.routing_algorithm = RoutingAlgorithm::Hybrid;
            else
                throw std::invalid_argument("Unknown routing algorithm '" + algorithm +
                                            "'; choose pathfinder or hybrid");
        }
        else if (argument == "--blueprint-size")
        {
            const auto text = value();
            const auto separator = text.find_first_of("xX");
            const auto error = "--blueprint-size requires positive integers in WIDTHxHEIGHT format";
            if (separator == std::string::npos)
                throw std::invalid_argument(error);
            auto dimension = [&](const char *begin, const char *end)
            {
                int number = 0;
                const auto result = std::from_chars(begin, end, number);
                if (result.ec != std::errc{} || result.ptr != end || number <= 0)
                    throw std::invalid_argument(error);
                return number;
            };
            options.blueprint_size = {
                dimension(text.data(), text.data() + separator),
                dimension(text.data() + separator + 1, text.data() + text.size())};
        }
        else if (argument == "--export-enkad")
            options.enkad_directory = value();
        else if (argument == "--seed-loop")
            set_target(TargetKind::Seed, value());
        else if (argument == "--plant-loop")
            set_target(TargetKind::Plant, value());
        else if (argument == "--list-products")
            set_command(Command::ListProducts);
        else if (argument == "--list-seed-loops")
            set_command(Command::ListSeedLoops);
        else if (argument == "--validate")
            set_command(Command::Validate);
        else if (argument == "--profile")
            options.profile = true;
        else if (argument == "--show-recipe-graph")
            options.show_recipe_graph = true;
        else if (argument == "--show-production-network")
            options.show_production_network = true;
        else if (argument == "--show-blueprints")
            options.show_blueprints = true;
        else if (argument == "--depot-plants" || argument == "--embedded-plants")
        {
            const bool depot = argument == "--depot-plants";
            if (options.depot_plants.has_value() && *options.depot_plants != depot)
                throw std::invalid_argument("Choose one of --depot-plants or --embedded-plants");
            options.depot_plants = depot;
        }
        else if (argument == "--blueprints-only")
            options.blueprints_only = true;
        else if (!argument.empty() && argument.front() != '-' && options.folder.empty())
            options.folder = argument;
        else
            throw std::invalid_argument("Unknown argument: " + argument);
    }
    if (options.folder.empty())
        throw std::invalid_argument("Missing data folder; use --help for usage");
    if (!options.enkad_directory.empty() && options.command != Command::Plan)
        throw std::invalid_argument("--export-enkad requires blueprint generation");
    if (options.blueprint_size && options.command != Command::Plan)
        throw std::invalid_argument("--blueprint-size requires blueprint generation");
    if (options.blueprint_algorithm && options.command != Command::Plan)
        throw std::invalid_argument("--blueprint-algorithm requires blueprint generation");
    if (options.compaction_algorithm && options.command != Command::Plan)
        throw std::invalid_argument("--compaction-algorithm requires blueprint generation");
    if (options.routing_algorithm && options.command != Command::Plan)
        throw std::invalid_argument("--routing-algorithm requires blueprint generation");
    if (options.depot_plants.has_value() && options.command != Command::Plan)
        throw std::invalid_argument(
            "--depot-plants and --embedded-plants require blueprint generation");
    if (options.command != Command::Plan &&
        (options.show_recipe_graph || options.show_production_network || options.show_blueprints))
        throw std::invalid_argument(
            "--show-recipe-graph, --show-production-network and --show-blueprints require planning");
    if (options.target_kind != TargetKind::SaleProduct)
    {
        if (options.command != Command::Plan)
            throw std::invalid_argument(
                "A plant/seed loop cannot be combined with listing or validation");
        options.blueprints_only = true;
    }
    if (!options.minimum_production.empty() &&
        (options.command != Command::Plan || options.blueprints_only || !options.target.empty()))
        throw std::invalid_argument("--min-production requires regional planning without "
                                    "--product or a blueprint-only mode");
    return options;
}
} // namespace aic
