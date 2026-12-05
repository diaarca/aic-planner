#include "aic-planner/production/recipe_graph.hpp"
#include "aic-planner/logging.hpp"
#include "aic-planner/profiling.hpp"
#include "ortools/linear_solver/linear_solver.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <stdexcept>

namespace aic
{
std::string array_mode(const Recipe &recipe)
{
    if (recipe.id.rfind("formation_magic_ming_", 0) == 0)
        return "L";
    if (recipe.id.rfind("formation_magic_hui_", 0) == 0)
        return "T";
    if (recipe.id.rfind("formation_magic_heng_", 0) == 0)
        return "E";
    return {};
}

static double seed_loop_period(const SeedLoopSpec &loop)
{
    return std::max(
        {loop.picker->time, loop.planter->time, static_cast<double>(solid_belt_seconds_per_item)});
}

RecipeGraph::RecipeGraph(const std::vector<Facility> &facilities,
                         const std::vector<Mineral> &resources, bool automatic, const Area *area,
                         PlannerProfile *profile)
    : area_(area), automatic_(automatic), profile_(profile)
{
    const StageTimer timer(profile_, ProfileStage::RecipeGraph);
    for (const auto &resource : resources)
        resources_.insert(resource.name);
    if (area_)
    {
        for (const auto &source : area_->sources)
            local_limits_[source.item] += source.limit / 60;
        if (area_->movable_conduit_outlets)
            local_limits_["item_liquid_water"] = area_->source_limit("item_liquid_water");
    }
    for (const auto &facility : facilities)
    {
        facilities_[facility.name] = &facility;
        for (const auto &recipe : facility.recipes)
            for (const auto &product : recipe.products)
                recipes_[product.item].push_back({&facility, &recipe});
    }
}
const Facility &RecipeGraph::facility(const std::string &name) const
{
    auto found = facilities_.find(name);
    if (found == facilities_.end())
        throw std::invalid_argument("Missing infrastructure facility: " + name);
    return *found->second;
}
bool RecipeGraph::is_resource(const std::string &item) const
{
    return resources_.count(item) != 0 || local_limits_.count(item) != 0;
}
const Recipe *RecipeGraph::find_recipe(const std::string &item, const Facility *&facility) const
{
    facility = nullptr;
    if (selected_.count(item))
    {
        facility = selected_.at(item).first;
        return selected_.at(item).second;
    }
    auto found = recipes_.find(item);
    if (found == recipes_.end())
        return nullptr;
    if (found->second.size() != 1)
        throw std::invalid_argument("Ambiguous recipes for '" + item + "'");
    facility = found->second.front().first;
    return found->second.front().second;
}

std::vector<SeedLoopSpec> RecipeGraph::seed_loops() const
{
    std::vector<SeedLoopSpec> result;
    for (const auto &[seed, choices] : recipes_)
        for (const auto &[machine, picker] : choices)
        {
            if (machine->name != "seed_picking_unit" || !picker->unsupported_reasons.empty() ||
                picker->ingredients.size() != 1 || picker->products.size() != 1 ||
                picker->ingredients.front().amount != 1)
                continue;
            const auto flower = picker->ingredients.front().item;
            auto found = recipes_.find(flower);
            if (found == recipes_.end())
                continue;
            for (const auto &[planter_machine, planter] : found->second)
            {
                if (planter_machine->name != "planting_unit" || planter->products.size() != 1)
                    continue;
                const auto &seed_name = seed;
                const auto seed_input =
                    std::find_if(planter->ingredients.begin(), planter->ingredients.end(),
                                 [&](const RecipeIngredient &ingredient) {
                                     return ingredient.item == seed_name && ingredient.amount == 1;
                                 });
                if (seed_input == planter->ingredients.end())
                    continue;
                const bool dry =
                    planter->unsupported_reasons.empty() && planter->ingredients.size() == 1 &&
                    picker->products.front().amount == 2 && planter->products.front().amount == 1;
                const bool wet =
                    area_ && planter->ingredients.size() == 2 &&
                    std::any_of(planter->ingredients.begin(), planter->ingredients.end(),
                                [](const RecipeIngredient &input)
                                { return input.phase == MaterialPhase::Liquid; }) &&
                    picker->products.front().amount * planter->products.front().amount > 1;
                if (dry || wet)
                {
                    result.push_back({seed, flower, picker, planter, wet});
                    break;
                }
            }
        }
    return result;
}

std::set<std::string> RecipeGraph::depot_inputs_for(const std::string &target,
                                                   const std::vector<Area> *component_areas) const
{
    if (!area_ || area_->depot_bus.empty())
        return {};
    if (component_areas)
    {
        std::set<std::string> crop_items;
        for (const auto &loop : seed_loops())
        {
            crop_items.insert(loop.seed);
            crop_items.insert(loop.flower);
        }
        if (crop_items.count(target))
            return {};

        const auto available = [&](const Recipe &recipe)
        {
            const auto mode = array_mode(recipe);
            return (recipe.environment == 0 && mode.empty()) ||
                   std::any_of(component_areas->begin(), component_areas->end(), [&](const Area &area)
                   {
                       return (recipe.environment == 0 || area.climates.count(recipe.environment)) &&
                              (mode.empty() || area.array_fields.count(mode));
                   });
        };
        // A common rank lets independently producible intermediates leave a
        // recipe cycle without introducing a cycle between Depot suppliers.
        std::map<std::string, int> depth;
        for (const auto &item : resources_)
            depth[item] = 0;
        for (const auto &item : crop_items)
            depth[item] = 0;
        for (const auto &area : *component_areas)
        {
            for (const auto &source : area.sources)
                depth[source.item] = 0;
            if (area.movable_conduit_outlets)
                depth["item_liquid_water"] = 0;
        }
        bool improved = true;
        while (improved)
        {
            improved = false;
            for (const auto &[output, choices] : recipes_)
                for (const auto &[machine, recipe] : choices)
                {
                    if (!available(*recipe))
                        continue;
                    int next = 1;
                    bool reachable = true;
                    for (const auto &input : recipe->ingredients)
                    {
                        const auto found = depth.find(input.item);
                        if (found == depth.end())
                        {
                            reachable = false;
                            break;
                        }
                        next = std::max(next, found->second + 1);
                    }
                    const auto previous = depth.find(output);
                    if (reachable && (previous == depth.end() || next < previous->second))
                    {
                        depth[output] = next;
                        improved = true;
                    }
                }
        }

        // Recipes that cannot be ranked from raw supplies can still be split
        // between strongly connected components of their dependency graph.
        std::map<std::string, std::vector<std::string>> consumers, pipe_consumers;
        for (const auto &[output, choices] : recipes_)
            for (const auto &[machine, recipe] : choices)
            {
                for (const auto &input : recipe->ingredients)
                {
                    consumers[input.item].push_back(output);
                    if (input.phase != MaterialPhase::Solid && available(*recipe))
                        pipe_consumers[input.item].push_back(output);
                }
                if (machine->activation)
                    consumers[machine->activation->item].push_back(output);
                for (const auto &area : *component_areas)
                    if (const auto climate = area.climates.find(recipe->environment);
                        climate != area.climates.end())
                        consumers[climate->second.gas].push_back(output);
                if (!array_mode(*recipe).empty())
                    consumers["item_gas_xiranite"].push_back(output);
            }
        std::set<std::string> depends_on_target;
        const auto mark_consumers = [&](const auto &visit, const std::string &item) -> void
        {
            if (depends_on_target.insert(item).second)
                for (const auto &consumer : consumers[item])
                    visit(visit, consumer);
        };
        mark_consumers(mark_consumers, target);

        const auto target_depth = depth.find(target);
        const auto can_split = [&](const std::string &dependency)
        {
            const auto upstream = depth.find(dependency);
            if (upstream != depth.end())
                return target_depth == depth.end() || upstream->second < target_depth->second;
            return target_depth == depth.end() && !depends_on_target.count(dependency);
        };
        std::map<std::string, std::set<std::string>> pipe_feedback;
        const auto pipe_returns = [&](const std::string &fluid, const std::string &dependency)
        {
            auto [entry, inserted] = pipe_feedback.try_emplace(fluid);
            auto &returned = entry->second;
            if (inserted)
            {
                const auto follow = [&](const auto &visit, const std::string &item) -> void
                {
                    if (!returned.insert(item).second)
                        return;
                    const auto next = pipe_consumers.find(item);
                    if (next != pipe_consumers.end())
                        for (const auto &output : next->second)
                            visit(visit, output);
                };
                follow(follow, fluid);
            }
            return returned.count(dependency) != 0;
        };
        const auto needs_feedback = [&](const std::string &item, const std::string &dependency)
        {
            const auto &choices = recipes_.at(item);
            return std::all_of(choices.begin(), choices.end(), [&](const auto &choice)
            {
                const auto &recipe = *choice.second;
                if (!available(recipe))
                    return true;
                return std::any_of(recipe.ingredients.begin(), recipe.ingredients.end(),
                                   [&](const auto &input) { return input.item == dependency; }) &&
                       std::any_of(recipe.products.begin(), recipe.products.end(),
                                   [&](const auto &output)
                                   {
                                       return output.item != item &&
                                              output.phase != MaterialPhase::Solid &&
                                              pipe_returns(output.item, dependency);
                                   });
            });
        };

        std::set<std::string> inputs, visited, keep_local;
        const auto collect = [&](const auto &visit, const std::string &item) -> void
        {
            if (!visited.insert(item).second || resources_.count(item) || !recipes_.count(item) ||
                crop_items.count(item))
                return;
            for (const auto &[machine, recipe] : recipes_.at(item))
            {
                if (!available(*recipe))
                    continue;
                const auto input = [&](const std::string &dependency, MaterialPhase phase)
                {
                    // Preserve a solid return that closes a pipe co-product loop.
                    // A reversible recipe alone does not force local production.
                    if (phase == MaterialPhase::Solid && needs_feedback(item, dependency))
                        keep_local.insert(dependency);
                    const auto suppliers = recipes_.find(dependency);
                    if (phase == MaterialPhase::Solid && suppliers != recipes_.end() &&
                        !is_resource(dependency) && !crop_items.count(dependency) &&
                        can_split(dependency) && !keep_local.count(dependency) &&
                        std::any_of(suppliers->second.begin(), suppliers->second.end(),
                                    [&](const auto &choice) { return available(*choice.second); }))
                        inputs.insert(dependency);
                    else
                        visit(visit, dependency);
                };
                for (const auto &ingredient : recipe->ingredients)
                    input(ingredient.item, ingredient.phase);
                if (machine->activation)
                    input(machine->activation->item, machine->activation->phase);
                if (const auto climate = area_->climates.find(recipe->environment);
                    climate != area_->climates.end())
                    input(climate->second.gas, MaterialPhase::Gas);
                if (!array_mode(*recipe).empty())
                    input("item_gas_xiranite", MaterialPhase::Gas);
            }
        };
        collect(collect, target);
        for (const auto &item : keep_local)
            inputs.erase(item);
        return inputs;
    }
    std::set<std::string> inputs;
    if (target == "pyrrolite_part")
        inputs.insert("hetonite");
    else if (target == "hetonite_part" || target == "hetonite")
        inputs = {"cuprium", "separator_core"};
    if (!local_limits_.count("item_gas_xiranite") && (!inputs.empty() || target == "separator_core"))
        inputs.insert("xiranite");
    return inputs;
}

ProductionPlan RecipeGraph::plan_target(const std::string &target,
                                         const std::set<const Recipe *> &excluded_final,
                                         bool depot_plants, bool prefer_simple_network,
                                         const std::set<std::string> &depot_intermediates,
                                         int final_instances, const Recipe *excluded_recipe) const
{
    const StageTimer timer(profile_, ProfileStage::RecipeGraph);
    using namespace operations_research;
    using Choice = std::pair<const Facility *, const Recipe *>;
    const auto loops = seed_loops();
    const SeedLoopSpec *standalone = nullptr;
    for (const auto &loop : loops)
        if (loop.seed == target || loop.flower == target)
        {
            standalone = &loop;
            break;
        }
    std::set<std::string> depot_flowers;
    if (depot_plants && !standalone)
        for (const auto &loop : loops)
            depot_flowers.insert(loop.flower);
    auto external = [&](const std::string &item)
    {
        return item != target &&
               (is_resource(item) || depot_flowers.count(item) || depot_intermediates.count(item)) &&
               !(standalone && (standalone->flower == item || standalone->seed == item));
    };
    std::vector<Choice> choices;
    std::set<std::string> visited, items;
    std::map<std::string, MaterialPhase> phases;
    std::set<const Recipe *> included;
    std::string first_problem;
    const auto climate_for = [&](const Recipe &recipe) -> const AreaClimate *
    {
        if (!area_ || recipe.environment == 0)
            return nullptr;
        const auto found = area_->climates.find(recipe.environment);
        return found == area_->climates.end() ? nullptr : &found->second;
    };
    const auto field_for = [&](const Recipe &recipe) -> const ArrayField *
    {
        if (!area_)
            return nullptr;
        const auto found = area_->array_fields.find(array_mode(recipe));
        return found == area_->array_fields.end() ? nullptr : &found->second;
    };
    const auto cycle_time = [&](const Recipe &recipe)
    {
        const auto *field = field_for(recipe);
        return field ? std::max(recipe.time, field->cycle_seconds) : recipe.time;
    };
    std::function<void(const std::string &)> collect = [&](const std::string &item)
    {
        items.insert(item);
        const bool force_loop_flower =
            standalone && (standalone->flower == item || standalone->seed == item);
        if ((item != target && (resources_.count(item) || depot_flowers.count(item) ||
                                depot_intermediates.count(item)) &&
             !force_loop_flower) || !visited.insert(item).second)
            return;
        const auto found = recipes_.find(item);
        if (found == recipes_.end())
        {
            if (first_problem.empty() && !local_limits_.count(item))
                first_problem = "No recipe or declared resource supply for '" + item + "'";
            return;
        }
        if (!automatic_ && found->second.size() > 1)
            throw std::invalid_argument("Ambiguous recipes for '" + item +
                                        "': select one recipe in region.json");
        for (const auto &[machine, recipe] : found->second)
        {
            if (recipe == excluded_recipe)
                continue;
            if (standalone && ((item == standalone->seed && recipe != standalone->picker) ||
                               (item == standalone->flower && recipe != standalone->planter)))
                continue;
            // A Depot-supplied stage must start without activating a machine with its own output.
            if (!depot_intermediates.empty() && machine->activation &&
                machine->activation->item == item && !local_limits_.count(item))
                continue;
            std::string problem;
            for (const auto &reason : recipe->unsupported_reasons)
                if (!area_ || (reason != "pipe transport" && reason != "multiple outputs" &&
                               reason != "multiple buffer groups" &&
                               !(reason == "environment requirement" && climate_for(*recipe)) &&
                               !(reason == "array projection" && field_for(*recipe))))
                {
                    problem = reason;
                    break;
                }
            if (!area_ && recipe->products.size() != 1)
                problem = "multiple outputs";
            if (recipe->environment != 0 && !climate_for(*recipe))
                problem = "missing climate configuration for environment " +
                          std::to_string(recipe->environment);
            if (!array_mode(*recipe).empty() && !field_for(*recipe))
                problem = "missing " + array_mode(*recipe) + "-Array geometry in areas.json";
            if (!recipe->has_port_bindings)
                for (const auto *ports : {&machine->inputs, &machine->outputs})
                    for (const auto &port : *ports)
                        if (port.type == TransportMedium::Pipe)
                            problem = "pipe transport";
            if (machine->inputs.empty() || machine->outputs.empty())
                problem = "missing production ports";
            if (!problem.empty())
            {
                if (first_problem.empty())
                    first_problem = recipe->name + ": " + problem;
                continue;
            }
            if (!included.insert(recipe).second)
                continue;
            choices.push_back({machine, recipe});
            for (const auto &product : recipe->products)
            {
                items.insert(product.item);
                phases[product.item] = product.phase;
            }
            for (const auto &ingredient : recipe->ingredients)
            {
                phases[ingredient.item] = ingredient.phase;
                collect(ingredient.item);
            }
            if (area_ && machine->activation)
            {
                phases[machine->activation->item] = machine->activation->phase;
                collect(machine->activation->item);
            }
            if (const auto *climate = climate_for(*recipe))
            {
                phases[climate->gas] = MaterialPhase::Gas;
                collect(climate->gas);
            }
            if (field_for(*recipe))
            {
                phases["item_gas_xiranite"] = MaterialPhase::Gas;
                collect("item_gas_xiranite");
            }
        }
    };
    collect(target);
    std::vector<size_t> final_recipes;
    const auto output_amount = [&](const Recipe &recipe)
    {
        double amount = 0;
        for (const auto &product : recipe.products)
            if (product.item == target)
                amount += product.amount;
        return amount;
    };
    for (size_t index = 0; index < choices.size(); ++index)
        if (output_amount(*choices[index].second) > 0 &&
            !excluded_final.count(choices[index].second))
            final_recipes.push_back(index);
    if (final_recipes.empty())
        throw std::invalid_argument(first_problem.empty() ? "No recipe for '" + target + "'"
                                                          : first_problem);
    const auto nominal_output = [&](size_t index)
    {
        const auto &recipe = *choices[index].second;
        return output_amount(recipe) / cycle_time(recipe);
    };
    std::stable_sort(final_recipes.begin(), final_recipes.end(),
                     [&](size_t a, size_t b)
                     {
                         if (std::abs(nominal_output(a) - nominal_output(b)) > 1e-9)
                             return nominal_output(a) > nominal_output(b);
                         if (!depot_intermediates.empty())
                         {
                             const auto material_count = [&](size_t index)
                             {
                                 const auto &recipe = *choices[index].second;
                                 return recipe.ingredients.size() + recipe.products.size();
                             };
                             if (material_count(a) != material_count(b))
                                 return material_count(a) < material_count(b);
                         }
                         if (area_)
                             return (choices[a].first->activation.has_value() +
                                     !!climate_for(*choices[a].second)) <
                                    (choices[b].first->activation.has_value() +
                                     !!climate_for(*choices[b].second));
                         return false;
                     });

    const bool fixed_feeds = area_ && std::any_of(choices.begin(), choices.end(),
                                                  [&](const Choice &choice) {
                                                      return choice.first->activation ||
                                                             climate_for(*choice.second) ||
                                                             field_for(*choice.second);
                                                  });
    const bool integer_plan = fixed_feeds || prefer_simple_network;
    MPSolver solver("production_balance", integer_plan ? MPSolver::CBC_MIXED_INTEGER_PROGRAMMING
                                                       : MPSolver::GLOP_LINEAR_PROGRAMMING);
    if (integer_plan)
        solver.SetTimeLimit(absl::Seconds(4));
    std::map<std::string, MPConstraint *> balances;
    for (const auto &item : items)
        balances[item] = solver.MakeRowConstraint(0, 0, item);
    std::vector<MPVariable *> rates;
    std::map<const Recipe *, MPVariable *> counted;
    for (const auto &[machine, recipe] : choices)
    {
        auto *rate = solver.MakeNumVar(0, solver.infinity(), recipe->name);
        rates.push_back(rate);
        std::map<std::string, double> coefficients;
        for (const auto &product : recipe->products)
            coefficients[product.item] += product.amount;
        for (const auto &ingredient : recipe->ingredients)
            coefficients[ingredient.item] -= ingredient.amount;
        for (const auto &[item, coefficient] : coefficients)
            balances.at(item)->SetCoefficient(rate, coefficient);
        // Minimize occupied machine capacity, with power as a small tie-breaker.
        const double machine_cost = machine->width * machine->height + machine->power * 0.01;
        solver.MutableObjective()->SetCoefficient(
            rate, cycle_time(*recipe) * (prefer_simple_network ? 0.01 : machine_cost));
        const auto *climate = climate_for(*recipe);
        const auto *field = field_for(*recipe);
        if (prefer_simple_network || (area_ && (machine->activation || climate || field)))
        {
            auto *instances = solver.MakeIntVar(0, 200, recipe->id + "_instances");
            auto *capacity = solver.MakeRowConstraint(-solver.infinity(), 0);
            capacity->SetCoefficient(rate, cycle_time(*recipe));
            capacity->SetCoefficient(instances, -1);
            auto *used = solver.MakeRowConstraint(-solver.infinity(), 1 - 1e-6);
            used->SetCoefficient(instances, 1);
            used->SetCoefficient(rate, -cycle_time(*recipe));
            std::map<std::string, double> feeds;
            if (machine->activation)
                feeds[machine->activation->item] += machine->activation->rate;
            if (climate)
                feeds[climate->gas] += climate->limit / 60;
            if (field)
                for (const auto &projector : field->projectors)
                    feeds["item_gas_xiranite"] += projector.feed / 60;
            for (const auto &[item, amount] : feeds)
                balances.at(item)->SetCoefficient(instances, -amount);
            const auto pipe_materials = [](const auto &materials)
            {
                return std::count_if(materials.begin(), materials.end(), [](const auto &material)
                                     { return material.phase != MaterialPhase::Solid; });
            };
            solver.MutableObjective()->SetCoefficient(
                instances, prefer_simple_network
                               ? machine_cost + 4 * (pipe_materials(recipe->ingredients) +
                                                     pipe_materials(recipe->products) +
                                                     !!machine->activation + !!climate)
                               : 0.01);
            counted[recipe] = instances;
        }
    }
    std::map<std::string, std::pair<const Facility *, MPVariable *>> disposal;
    if (area_)
        for (const auto &[name, machine] : facilities_)
            for (const auto &[item, capacity] : machine->disposal_rates)
                if (item != target && balances.count(item) && !disposal.count(item))
                {
                    auto *sink = solver.MakeNumVar(0, solver.infinity(), item + "_disposal");
                    balances.at(item)->SetCoefficient(sink, -1);
                    solver.MutableObjective()->SetCoefficient(
                        sink,
                        (machine->width * machine->height + machine->power * 0.01) / capacity);
                    disposal.emplace(item, std::make_pair(machine, sink));
                }
    std::map<std::string, MPVariable *> coproducts;
    if (prefer_simple_network && area_ && !area_->depot_bus.empty() && facilities_.count("loader_1"))
        for (const auto &[machine, recipe] : choices)
            if (recipe->products.size() > 1)
                for (const auto &product : recipe->products)
                    if (product.item != target && product.phase == MaterialPhase::Solid &&
                        !coproducts.count(product.item))
                    {
                        auto *sink = solver.MakeNumVar(0, solver.infinity(), product.item + "_depot");
                        balances.at(product.item)->SetCoefficient(sink, -1);
                        solver.MutableObjective()->SetCoefficient(sink, 4.0);
                        coproducts.emplace(product.item, sink);
                    }
    std::map<std::string, MPVariable *> supplies;
    for (const auto &item : items)
        if (external(item))
        {
            const auto local = local_limits_.find(item);
            const double limit = local == local_limits_.end() ? solver.infinity() : local->second;
            auto *supply = solver.MakeNumVar(0, limit, item + "_external");
            supplies[item] = supply;
            balances.at(item)->SetCoefficient(supply, 1);
            solver.MutableObjective()->SetCoefficient(supply, 0.001);
        }
    solver.MutableObjective()->SetMinimization();
    double target_rate = 0;
    const Recipe *selected_final = nullptr;
    if (standalone)
    {
        double rate = 1.0 / seed_loop_period(*standalone);
        if (standalone->hydroponic)
        {
            const bool harvesting = standalone->flower == target;
            const auto *final = harvesting ? standalone->planter : standalone->picker;
            const auto *return_recipe = harvesting ? standalone->picker : standalone->planter;
            const auto index =
                std::find_if(choices.begin(), choices.end(),
                             [&](const Choice &choice) { return choice.second == final; }) -
                choices.begin();
            const double cycles = 1.0 / final->time;
            const double returned = cycles / return_recipe->products.front().amount;
            rate = output_amount(*final) * cycles - returned;
            rates.at(index)->SetBounds(cycles, cycles);
        }
        balances.at(target)->SetBounds(rate, rate);
        if (solver.Solve() == MPSolver::OPTIMAL)
            target_rate = rate;
    }
    else
    {
        // Select one final recipe at full speed, trying the highest output first.
        for (size_t index = 0; index < choices.size(); ++index)
            if (output_amount(*choices[index].second) > 0)
                rates[index]->SetBounds(0, 0);
        for (const auto index : final_recipes)
        {
            const double cycles = final_instances / cycle_time(*choices[index].second);
            const double output = nominal_output(index) * final_instances;
            rates[index]->SetBounds(cycles, cycles);
            balances.at(target)->SetBounds(output, output);
            const auto result = solver.Solve();
            if (result == MPSolver::OPTIMAL || (prefer_simple_network && result == MPSolver::FEASIBLE))
            {
                target_rate = output;
                selected_final = choices[index].second;
                break;
            }
            rates[index]->SetBounds(0, 0);
        }
    }
    if (target_rate == 0)
        throw std::invalid_argument("Infeasible production balance for '" + target + "'" +
                                    (first_problem.empty()
                                         ? ": recipe cycle cannot provide net output"
                                         : ": " + first_problem));
    ProductionPlan plan;
    plan.target_rate = target_rate;
    plan.area = area_;
    plan.final_recipe = selected_final;
    plan.compact_pipe_distribution = prefer_simple_network;
    for (const auto &[item, sink] : coproducts)
        if (sink->solution_value() > 1e-9)
            plan.coproduct_rates[item] = sink->solution_value();
    if (!plan.coproduct_rates.empty())
        plan.coproduct_loader = &facility("loader_1");
    plan.phases = std::move(phases);
    if (area_)
    {
        if (area_->movable_conduit_outlets)
            plan.movable_conduit_outlet = &facility("udpipe_unloader_1");
        else
            for (const auto &source : area_->sources)
                plan.source_facilities.emplace(source.facility, &facility(source.facility));
        if (facilities_.count("log_pipe_splitter"))
            plan.pipe_splitter = &facility("log_pipe_splitter");
        if (facilities_.count("log_pipe_converger"))
            plan.pipe_converger = &facility("log_pipe_converger");
        if (facilities_.count("log_pipe_conditioner"))
            plan.pipe_valve = &facility("log_pipe_conditioner");
    }
    selected_.clear();
    for (size_t index = 0; index < choices.size(); ++index)
    {
        const double rate = rates[index]->solution_value();
        if (rate <= 1e-9)
            continue;
        const auto &[machine, recipe] = choices[index];
        const int count = counted.count(recipe)
                              ? static_cast<int>(std::llround(counted.at(recipe)->solution_value()))
                              : static_cast<int>(std::ceil(rate * recipe->time - 1e-8));
        if (count > 200)
            throw std::invalid_argument("Production plan exceeds the supported machine budget");
        plan.steps.push_back({machine, recipe, rate, count, {}, SeedLoopRole::None});
        for (const auto &product : recipe->products)
            selected_[product.item] = {machine, recipe};
        if (climate_for(*recipe))
            plan.disperser = &facility("vaporizer_1");
        if (field_for(*recipe))
            plan.projector = &facility("magic_spawner_1");
    }
    for (const auto &[item, supply] : supplies)
        if (supply->solution_value() > 1e-9)
        {
            plan.external_rates[item] = supply->solution_value();
            if (depot_flowers.count(item))
                plan.depot_plants.insert(item);
            if (depot_intermediates.count(item) && !resources_.count(item))
                plan.depot_intermediates.insert(item);
        }
    for (const auto &[item, sink] : disposal)
        if (sink.second->solution_value() > 1e-9)
            plan.disposal.emplace(item, std::make_pair(sink.first, sink.second->solution_value()));

    // Turn recognized seed feedback into independent picker/planter modules.
    // A dedicated planter returns one flower; the picker reserves one seed for it
    // and exports the spare seed.
    std::map<std::string, int> initial_flowers;
    for (const auto &loop : loops)
    {
        if (loop.hydroponic)
            continue;
        auto picker =
            std::find_if(plan.steps.begin(), plan.steps.end(),
                         [&](const ProductionStep &step) { return step.recipe == loop.picker; });
        auto planter =
            std::find_if(plan.steps.begin(), plan.steps.end(),
                         [&](const ProductionStep &step) { return step.recipe == loop.planter; });
        if (picker == plan.steps.end() || planter == plan.steps.end())
            continue;
        const double recycle_rate = picker->cycles_per_second;
        if (planter->cycles_per_second + 1e-8 < recycle_rate)
            throw std::invalid_argument("Seed loop lacks its recycling planter");
        const int modules =
            std::max(1, static_cast<int>(std::ceil(recycle_rate * seed_loop_period(loop) - 1e-8)));
        picker->instances = modules;
        picker->seed_loop = loop.seed;
        picker->loop_role = SeedLoopRole::Picker;
        const ProductionStep paired{planter->facility, planter->recipe, recycle_rate,
                                    modules,           loop.seed,       SeedLoopRole::Planter};
        planter->cycles_per_second = std::max(0.0, planter->cycles_per_second - recycle_rate);
        planter->instances =
            static_cast<int>(std::ceil(planter->cycles_per_second * planter->recipe->time - 1e-8));
        // A second planter uses the spare seed and exports plants. Keep it in the
        // same fixed module rather than pooling seeds across distant machines.
        if (std::abs(planter->cycles_per_second - recycle_rate) < 1e-8 &&
            picker->facility->width == 5 && picker->facility->height == 5 &&
            planter->facility->width == 5 && planter->facility->height == 5)
        {
            planter->instances = modules;
            planter->seed_loop = loop.seed;
            planter->loop_role = SeedLoopRole::Harvest;
        }
        // Stock the concurrent recipe cycles. A routed loop may also carry stock in transit.
        const int flowers_per_picker = std::max(
            1, static_cast<int>(std::ceil(
                   recycle_rate / modules * (loop.picker->time + loop.planter->time) - 1e-8)));
        initial_flowers[loop.flower] += modules * flowers_per_picker;
        // Append only after both iterators have been used; vector growth invalidates them.
        plan.steps.push_back(paired);
    }
    plan.steps.erase(std::remove_if(plan.steps.begin(), plan.steps.end(),
                                    [](const ProductionStep &step) { return step.instances <= 0; }),
                     plan.steps.end());

    // A producer needs enough output ports to reach its downstream machines.
    // The flow allocator still checks the exact connections and input capacity.
    std::map<std::string, int> incoming_belts, producing_steps;
    for (const auto &step : plan.steps)
    {
        ++producing_steps[step.recipe->products.front().item];
        std::map<std::string, double> demand;
        for (const auto &ingredient : step.recipe->ingredients)
            demand[ingredient.item] += ingredient.amount * step.cycles_per_second / step.instances;
        for (const auto &[item, rate] : demand)
            incoming_belts[item] +=
                step.instances *
                static_cast<int>(std::ceil(rate / transport_capacity(plan.phases.at(item)) - 1e-8));
    }
    for (auto &step : plan.steps)
    {
        const auto &item = step.recipe->products.front().item;
        if (counted.count(step.recipe) || step.recipe->products.size() != 1 ||
            step.loop_role != SeedLoopRole::None || producing_steps.at(item) != 1 ||
            plan.external_rates.count(item))
            continue;
        const auto medium = step.recipe->products.front().phase == MaterialPhase::Solid
                                ? TransportMedium::Solid
                                : TransportMedium::Pipe;
        const int ports =
            std::count_if(step.facility->outputs.begin(), step.facility->outputs.end(),
                          [medium](const Port &port) { return port.type == medium; });
        if (ports > 0)
            step.instances = std::max(step.instances, (incoming_belts[item] + ports - 1) / ports);
    }

    for (const auto &step : plan.steps)
        if (output_amount(*step.recipe) > 0 && step.loop_role != SeedLoopRole::Planter &&
            std::abs(step.cycles_per_second * cycle_time(*step.recipe) - step.instances) > 1e-8)
            throw std::invalid_argument("Final facility for '" + target +
                                        "' cannot run at full utilization");

    // Productive cycles need initial stock even though their steady-state net input is zero.
    std::map<std::string, std::vector<std::string>> dependencies;
    for (const auto &step : plan.steps)
        for (const auto &product : step.recipe->products)
            for (const auto &ingredient : step.recipe->ingredients)
                if (!is_resource(ingredient.item))
                    dependencies[product.item].push_back(ingredient.item);
    std::set<std::string> active, done, startup;
    std::vector<std::string> path;
    std::function<void(const std::string &)> visit = [&](const std::string &item)
    {
        if (active.count(item))
        {
            startup.insert(path.empty() ? item : path.back());
            return;
        }
        if (!done.insert(item).second)
            return;
        active.insert(item);
        path.push_back(item);
        for (const auto &dependency : dependencies[item])
            visit(dependency);
        path.pop_back();
        active.erase(item);
    };
    visit(target);
    plan.startup_items.assign(startup.begin(), startup.end());
    for (const auto &item : startup)
        for (const auto &step : plan.steps)
            for (const auto &ingredient : step.recipe->ingredients)
                if (ingredient.item == item)
                    plan.startup_stock[item] +=
                        step.instances * static_cast<int>(std::ceil(ingredient.amount));
    for (const auto &loop : loops)
        if (initial_flowers.count(loop.flower))
            plan.startup_stock.erase(loop.seed);
    for (const auto &[flower, count] : initial_flowers)
        plan.startup_stock[flower] = count;
    plan.startup_items.clear();
    for (const auto &[item, count] : plan.startup_stock)
        plan.startup_items.push_back(item);
    for (const auto &step : plan.steps)
        log(LogLevel::Debug, target, ": ", step.recipe->name, " x", step.instances, " at ",
            step.cycles_per_second, " cycles/s",
            step.seed_loop.empty() ? "" : " [closed seed loop: " + step.seed_loop + "]");
    return plan;
}

bool RecipeGraph::has_alternative(const Recipe &recipe) const
{
    return std::any_of(recipe.products.begin(), recipe.products.end(), [&](const auto &output)
                       { return recipes_.at(output.item).size() > 1; });
}

void RecipeGraph::validate_target(const std::string &target) const
{
    (void)plan_target(target);
}
} // namespace aic
