#include "aic-planner/regional/solver.hpp"
#include "aic-planner/logging.hpp"
#include "aic-planner/profiling.hpp"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <set>
#include <stdexcept>
#include <utility>

namespace aic
{

using namespace operations_research;
using namespace operations_research::sat;

Solver::Solver(const std::vector<Product> &products, const std::vector<Mineral> &mineral_limits,
               const std::vector<Area> &areas, const std::vector<Fuel> &fuels,
               const std::map<std::string, double> &facility_power, const Region &region,
               std::map<std::string, int> minimum_production)
    : products_(products), mineral_limits_(mineral_limits), areas_(areas), fuels_(fuels),
      facility_power_(facility_power), region_(region),
      minimum_production_(std::move(minimum_production)), obj_scale_factor_(60)
{
    for (const auto &[item, rate] : minimum_production_)
        if (rate <= 0)
            throw std::invalid_argument("Minimum production rate must be positive for " + item);
}

void Solver::set_blueprint_layouts(const std::map<std::string, BlueprintLayout> &layouts)
{
    product_layouts_ = layouts;
}

bool Solver::solve(PlannerProfile *profile)
{
    StageTimer timer(profile, ProfileStage::Regional);
    if (product_layouts_.size() != products_.size())
        throw std::invalid_argument("Every product requires a routed blueprint");
    // Compute scaling factor for fuel duration to keep all coefficients integer
    int64_t scale = 1;
    for (const auto &fuel : fuels_)
    {
        if (fuel.duration > 0)
        {
            const int64_t duration = static_cast<int64_t>(fuel.duration);
            const int64_t factor = duration / std::gcd(scale, duration);
            if (factor > 1000000 / scale)
                throw std::invalid_argument("Fuel duration scaling exceeds supported precision");
            scale *= factor;
        }
    }
    obj_scale_factor_ = scale * 1000;

    cp_model_ = CpModelBuilder{};
    instantiate_variables();
    declare_constraints();

    const bool solved = solve_model();
    timer.stop();
    if (solved)
    {
        display_solution();
        return true;
    }
    else
    {
        if (response_.status() == CpSolverStatus::UNKNOWN)
            log(LogLevel::Error, "Regional solver status: UNKNOWN. No feasible plan found before ",
                "search stopped (", response_.wall_time(), " s, --solve-seconds ",
                time_limit_seconds_, "). Feasibility is unresolved.");
        else if (response_.status() == CpSolverStatus::INFEASIBLE && !minimum_production_.empty())
            log(LogLevel::Error, "Regional solver status: INFEASIBLE. No plan meets all minimum ",
                "production requirements with the generated blueprints and regional constraints.");
        else
            log(LogLevel::Error, "Regional solver status: ", status(),
                response_.solution_info().empty() ? "" : ". ", response_.solution_info());
        return false;
    }
}

void Solver::instantiate_variables()
{
    // Gross fuel production may exceed the inventory bound because some is burned.
    // Bound factories by physical capacity, then derive production/burn domains.
    const int64_t max_inventory_rate = std::ceil(region_.storage / 60 / inventory_horizon_hours);
    std::vector<int64_t> production_bounds;
    std::vector<std::vector<int64_t>> factory_bounds(products_.size());
    for (size_t p = 0; p < products_.size(); ++p)
    {
        const auto &layout = product_layouts_.at(products_[p].layout_key());
        if (layout.bounding_width <= 0 || layout.bounding_height <= 0 || layout.depot_length < 0)
            throw std::invalid_argument("Invalid blueprint bounds for " + products_[p].name);
        int64_t total_factories = 0;
        for (const auto &area : areas_)
        {
            const int64_t by_area = static_cast<int64_t>(area.pac_width * area.pac_height) /
                                    (layout.bounding_width * layout.bounding_height);
            int64_t capacity = by_area;
            if (!products_[p].candidate_area.empty() && products_[p].candidate_area != area.name)
                capacity = 0;
            else if (!layout.fixed_area.empty())
                capacity = layout.fixed_area == area.name ? std::min<int64_t>(capacity, 1) : 0;
            else if (layout.depot_length > 0)
                capacity = std::min(
                    capacity, static_cast<int64_t>(area.pac_depot_width + area.pac_depot_height) /
                                  layout.depot_length);
            factory_bounds[p].push_back(capacity);
            total_factories += capacity;
        }
        int64_t capacity_rate =
            static_cast<int64_t>(std::ceil(total_factories * 60.0 / products_[p].production_time));
        const bool fuel =
            !products_[p].rebuilding &&
            std::any_of(fuels_.begin(), fuels_.end(),
                        [&](const Fuel &value) { return value.name == products_[p].name; });
        if (products_[p].internal_supply_only)
            capacity_rate = 0;
        production_bounds.push_back(fuel || products_[p].rebuilding
                                        ? capacity_rate
                                        : std::min(capacity_rate, max_inventory_rate));
    }
    qty_produced_.clear();
    factories_in_area_.clear();
    factories_in_area_.resize(products_.size());
    for (size_t p = 0; p < products_.size(); ++p)
    {
        qty_produced_.push_back(cp_model_.NewIntVar(Domain(0, production_bounds[p]))
                                    .WithName(products_[p].name + "_prod"));
        for (size_t a = 0; a < areas_.size(); ++a)
            factories_in_area_[p].push_back(
                cp_model_.NewIntVar(Domain(0, factory_bounds[p][a]))
                    .WithName(products_[p].name + "_" + areas_[a].name));
    }
    num_batteries_active_.clear();
    for (const auto &fuel : fuels_)
    {
        int64_t bound = 0;
        for (size_t p = 0; p < products_.size(); ++p)
            if (!products_[p].rebuilding && products_[p].name == fuel.name)
                bound +=
                    static_cast<int64_t>(std::ceil(production_bounds[p] * fuel.duration / 60.0));
        num_batteries_active_.push_back(
            cp_model_.NewIntVar(Domain(0, bound)).WithName(fuel.name + "_active"));
    }

    instantiate_area_slots();
}

bool Solver::eligible_in_area(const Product &product, size_t area) const
{
    const auto &name = areas_[area].name;
    const auto &layout = product_layouts_.at(product.layout_key());
    return (product.candidate_area.empty() || product.candidate_area == name) &&
           (layout.fixed_area.empty() || layout.fixed_area == name);
}

void Solver::instantiate_area_slots()
{
    area_slots_.clear();
    area_slots_.resize(areas_.size());
    if (!product_layouts_.empty())
    {
        // Dynamic upper bound on slots based on the smallest candidate
        // blueprint
        const int no_blueprint = std::numeric_limits<int>::max();
        int min_attached_area = no_blueprint, min_free_area = no_blueprint;
        int min_blueprint_depot = no_blueprint;
        int min_blueprint_min_dim = no_blueprint;

        for (const auto &[name, layout] : product_layouts_)
        {
            if (!layout.fixed_area.empty())
                continue;
            int area = layout.bounding_width * layout.bounding_height;
            if (layout.depot_length > 0)
            {
                min_attached_area = std::min(min_attached_area, area);
                min_blueprint_depot = std::min(min_blueprint_depot, layout.depot_length);
            }
            else
                min_free_area = std::min(min_free_area, area);
            int min_d = std::min(layout.bounding_width, layout.bounding_height);
            if (min_d > 0 && min_d < min_blueprint_min_dim)
            {
                min_blueprint_min_dim = min_d;
            }
        }
        for (size_t a = 0; a < areas_.size(); ++a)
        {
            int W_a = areas_[a].pac_width;
            int H_a = areas_[a].pac_height;
            if (W_a <= 0 || H_a <= 0 ||
                std::none_of(products_.begin(), products_.end(), [&](const Product &product)
                             {
                                 return eligible_in_area(product, a) &&
                                        product_layouts_.at(product.layout_key()).fixed_area.empty();
                             }))
                continue;

            const int area = W_a * H_a;
            int total_depot =
                static_cast<int>(areas_[a].pac_depot_width + areas_[a].pac_depot_height);

            int attached = 0;
            if (min_attached_area != no_blueprint)
                attached = std::min(area / min_attached_area, total_depot / min_blueprint_depot);
            int K = attached;
            if (min_free_area != no_blueprint)
            {
                // The relaxed area bound is maximized at zero or the maximum attached count.
                const int remaining = attached ? area - attached * min_attached_area : area;
                K = std::max(area / min_free_area, attached + remaining / min_free_area);
            }
            if (min_blueprint_min_dim != std::numeric_limits<int>::max() &&
                std::max(W_a, H_a) < min_blueprint_min_dim)
            {
                K = 0;
            }
            for (const auto &[name, layout] : product_layouts_)
                if (layout.fixed_area == areas_[a].name)
                    ++K;

            for (int k = 0; k < K; ++k)
            {
                AreaSlotVar slot;
                std::string prefix = "a" + std::to_string(a) + "s_" + std::to_string(k);
                slot.active = cp_model_.NewBoolVar().WithName(prefix + "act_");
                for (size_t p = 0; p < products_.size(); ++p)
                {
                    slot.is_prod.push_back(
                        cp_model_.NewBoolVar().WithName(prefix + "p_" + std::to_string(p)));
                }
                slot.is_rot[0] = cp_model_.NewBoolVar().WithName(prefix + "r0_");
                slot.is_rot[90] = cp_model_.NewBoolVar().WithName(prefix + "r90_");
                slot.is_rot[180] = cp_model_.NewBoolVar().WithName(prefix + "r180_");
                slot.is_rot[270] = cp_model_.NewBoolVar().WithName(prefix + "r270_");

                slot.bx = cp_model_.NewIntVar(Domain(0, W_a)).WithName(prefix + "bx_");
                slot.by = cp_model_.NewIntVar(Domain(0, H_a)).WithName(prefix + "by_");
                slot.bw = cp_model_.NewIntVar(Domain(0, W_a)).WithName(prefix + "bw_");
                slot.bh = cp_model_.NewIntVar(Domain(0, H_a)).WithName(prefix + "bh_");

                area_slots_[a].push_back(slot);
            }
        }
    }
}

void Solver::declare_constraints()
{
    declare_production_constraints();
    declare_area_constraints();
    declare_power_constraints();
}

void Solver::declare_production_constraints()
{
    const auto area_usage = [&](const std::string &facility, size_t a)
    {
        LinearExpr usage(areas_[a].installed_facility_count(facility));
        for (size_t p = 0; p < products_.size(); ++p)
        {
            const auto found = products_[p].factory_facilities.find(facility);
            if (found != products_[p].factory_facilities.end())
                usage += LinearExpr::Term(factories_in_area_[p][a],
                                          static_cast<int64_t>(found->second));
        }
        return usage;
    };
    for (const auto &[facility, limit] : region_.facility_limits)
    {
        LinearExpr usage;
        for (size_t a = 0; a < areas_.size(); ++a)
            usage += area_usage(facility, a);
        cp_model_.AddLessOrEqual(usage, limit);
    }
    for (size_t a = 0; a < areas_.size(); ++a)
        for (const auto &[facility, limit] : areas_[a].depot_limits)
            cp_model_.AddLessOrEqual(area_usage(facility, a), limit);
    // Build the fuel map for easier lookup
    std::map<std::string, size_t> fuel_map;
    for (size_t fu = 0; fu < fuels_.size(); ++fu)
    {
        fuel_map[fuels_[fu].name] = fu;
    }

    std::map<std::string, LinearExpr> production_by_item;
    std::map<std::string, LinearExpr> rebuilding_by_item;
    std::map<std::string, double> unit_value;
    for (size_t p = 0; p < products_.size(); ++p)
    {
        const auto &product = products_[p];
        if (product.rebuilding)
            rebuilding_by_item[product.name] += qty_produced_[p];
        else
        {
            production_by_item[product.name] += qty_produced_[p];
            unit_value[product.name] = product.value;
        }
    }
    for (const auto &[item, rate] : region_.rebuilding_orders)
        cp_model_.AddEquality(rebuilding_by_item[item], static_cast<int64_t>(rate));

    constexpr int64_t rate_scale = production_rate_scale;
    std::map<std::string, LinearExpr> depot_demand, depot_output;
    for (size_t p = 0; p < products_.size(); ++p)
        for (const auto &[item, rate] : products_[p].depot_intermediate_rates)
            depot_demand[item] += LinearExpr::Sum(factories_in_area_[p]) *
                                  std::llround(rate * rate_scale);

    const auto supplies_depot = [&](size_t p)
    { return !products_[p].rebuilding && depot_demand.count(products_[p].name) != 0; };
    const auto rate_for = [&](size_t p, double per_unit)
    {
        if (!supplies_depot(p))
            return LinearExpr(qty_produced_[p]) *
                   static_cast<int64_t>(std::ceil(per_unit * rate_scale - 1e-7));
        const double capacity = product_layouts_.at(products_[p].layout_key()).output_per_minute;
        return LinearExpr::Sum(factories_in_area_[p]) *
               static_cast<int64_t>(std::ceil(capacity * per_unit * rate_scale - 1e-7));
    };
    scaled_gross_output_.clear();
    for (size_t p = 0; p < products_.size(); ++p)
    {
        const auto &product = products_[p];
        if (!supplies_depot(p))
        {
            scaled_gross_output_.push_back(LinearExpr(qty_produced_[p]) * rate_scale);
            continue;
        }
        const double output_rate = product_layouts_.at(product.layout_key()).output_per_minute;
        const auto capacity = std::llround(output_rate * rate_scale);
        if (capacity <= 0)
            throw std::invalid_argument("Invalid Depot intermediate capacity: " + product.name);
        scaled_gross_output_.push_back(LinearExpr::Sum(factories_in_area_[p]) * capacity);
        depot_output[product.name] += scaled_gross_output_.back();
    }

    // Objective: Maximize total net value (sold products)
    LinearExpr objective;

    for (size_t p = 0; p < products_.size(); ++p)
    {
        objective += LinearExpr::Term(
            qty_produced_[p],
            static_cast<int64_t>(std::llround(obj_scale_factor_ * products_[p].value)));
    }

    // Fuel Balance Constraint for ALL fuels
    for (size_t fu = 0; fu < fuels_.size(); ++fu)
    {
        const std::string &fuel_name = fuels_[fu].name;
        if (production_by_item.count(fuel_name))
        {
            int64_t d_fu = static_cast<int64_t>(fuels_[fu].duration);
            int64_t cost_coeff_fu = static_cast<int64_t>(
                std::llround((obj_scale_factor_ * 60 / d_fu) * unit_value.at(fuel_name)));
            objective += LinearExpr::Term(num_batteries_active_[fu], -cost_coeff_fu);

            LinearExpr c_fuel_bal;
            c_fuel_bal += production_by_item.at(fuel_name) * d_fu;
            c_fuel_bal += LinearExpr::Term(num_batteries_active_[fu], -60);
            cp_model_.AddGreaterOrEqual(c_fuel_bal, 0);
        }
        else
        {
            // Fuel is not produced at all: cannot have active batteries!
            cp_model_.AddEquality(num_batteries_active_[fu], 0);
        }
    }
    cp_model_.Maximize(objective);

    for (const auto &[item, rate] : minimum_production_)
        if (production_by_item.find(item) == production_by_item.end())
        {
            log(LogLevel::Warning, "No routed blueprint for minimum production of ", item);
            cp_model_.AddGreaterOrEqual(LinearExpr{}, rate);
        }

    // Both storage and minimum production use the output left after fuel burn.
    for (const auto &[item, produced] : production_by_item)
    {
        int64_t denominator = 1;
        LinearExpr net_output = produced;
        if (const auto fuel = fuel_map.find(item); fuel != fuel_map.end())
        {
            denominator = static_cast<int64_t>(fuels_[fuel->second].duration);
            net_output = produced * denominator - num_batteries_active_[fuel->second] * 60;
        }
        const auto max_storage = static_cast<int64_t>(
            region_.storage / (inventory_horizon_hours * 60.0) * denominator);
        cp_model_.AddLessOrEqual(net_output, max_storage);
        if (const auto minimum = minimum_production_.find(item); minimum != minimum_production_.end())
            cp_model_.AddGreaterOrEqual(net_output, minimum->second * denominator);
    }

    std::map<std::string, LinearExpr> coproducts;
    for (size_t p = 0; p < products_.size(); ++p)
        for (const auto &[item, rate] : products_[p].coproduct_per_unit)
            coproducts[item] += rate_for(p, rate);
    for (const auto &[item, demand] : depot_demand)
    {
        const auto remaining = depot_output[item] + coproducts[item] - demand;
        cp_model_.AddGreaterOrEqual(remaining, production_by_item[item] * rate_scale);
        const auto storage_rate = static_cast<int64_t>(
            region_.storage / (inventory_horizon_hours * 60.0) * rate_scale);
        cp_model_.AddLessOrEqual(remaining, storage_rate);
    }
    for (auto &[item, stored] : coproducts)
    {
        if (depot_demand.count(item))
            continue;
        if (const auto produced = production_by_item.find(item); produced != production_by_item.end())
            stored += produced->second * rate_scale;
        int64_t divisor = 1;
        if (const auto fuel = fuel_map.find(item); fuel != fuel_map.end())
        {
            divisor = static_cast<int64_t>(fuels_[fuel->second].duration);
            stored = stored * divisor - LinearExpr::Term(num_batteries_active_[fuel->second],
                                                         60 * rate_scale);
        }
        const auto capacity = static_cast<int64_t>(
            region_.storage / (inventory_horizon_hours * 60.0) * rate_scale * divisor);
        cp_model_.AddLessOrEqual(stored, capacity);
    }

    for (size_t a = 0; a < areas_.size(); ++a)
    {
        std::map<std::string, LinearExpr> demand;
        for (size_t p = 0; p < products_.size(); ++p)
            for (const auto &[item, rate] : products_[p].area_supply_rates)
                demand[item] += LinearExpr::Term(
                    factories_in_area_[p][a],
                    static_cast<int64_t>(std::ceil(rate * rate_scale - 1e-7)));
        for (const auto &[item, usage] : demand)
        {
            const double limit = areas_[a].source_limit(item);
            if (std::isfinite(limit))
                cp_model_.AddLessOrEqual(
                    usage, static_cast<int64_t>(std::floor(limit * rate_scale + 1e-7)));
        }
    }

    // Mineral limits
    for (size_t m = 0; m < mineral_limits_.size(); ++m)
    {
        const std::string &mineral_name = mineral_limits_[m].name;
        int64_t mineral_limit =
            static_cast<int64_t>(std::floor(mineral_limits_[m].limit * 1000000));

        LinearExpr c_mineral;
        for (size_t p = 0; p < products_.size(); ++p)
        {
            if (products_[p].mineral_consumption.count(mineral_name))
            {
                c_mineral += rate_for(p, products_[p].mineral_consumption.at(mineral_name));
            }
        }
        cp_model_.AddLessOrEqual(c_mineral, mineral_limit);
    }

    // Reserve enough plant output to run every installed consumer at its blueprint rate.
    std::map<std::string, LinearExpr> crop_demand;
    for (size_t p = 0; p < products_.size(); ++p)
        for (const auto &[crop, rate] : products_[p].depot_plant_rates)
            for (const auto &copies : factories_in_area_[p])
                crop_demand[crop] += LinearExpr::Term(
                    copies, static_cast<int64_t>(std::ceil(rate * rate_scale - 1e-7)));

    // Each factory copy must contribute to production or the regional crop balance.
    constexpr int64_t factory_capacity = 60 * rate_scale;
    for (size_t p = 0; p < products_.size(); ++p)
    {
        const auto production_time = static_cast<int64_t>(
            std::ceil(products_[p].production_time * rate_scale - 1e-7));
        const auto spare_capacity = factory_capacity * LinearExpr::Sum(factories_in_area_[p]) -
                                    LinearExpr::Term(qty_produced_[p], production_time);
        if (crop_demand.count(products_[p].name) || depot_demand.count(products_[p].name))
            cp_model_.AddGreaterOrEqual(spare_capacity, 0);
        else
            cp_model_.AddLinearConstraint(spare_capacity, Domain(0, factory_capacity - 1));
    }

    for (const auto &[crop, demand] : crop_demand)
    {
        LinearExpr surplus = -demand;
        int64_t max_capacity = 0;
        for (size_t p = 0; p < products_.size(); ++p)
        {
            const auto &supplier = products_[p];
            if (supplier.rebuilding || supplier.name != crop)
                continue;
            const auto capacity = static_cast<int64_t>(std::floor(
                product_layouts_.at(supplier.layout_key()).output_per_minute * rate_scale + 1e-7));
            if (capacity <= 0)
                throw std::invalid_argument("Invalid depot plant output rate for " + crop);
            max_capacity = std::max(max_capacity, capacity);
            surplus += LinearExpr::Sum(factories_in_area_[p]) * capacity -
                       LinearExpr::Term(qty_produced_[p], rate_scale);
        }
        cp_model_.AddLinearConstraint(surplus, Domain(0, std::max<int64_t>(0, max_capacity - 1)));
    }
}

void Solver::constrain_anchored_area(size_t a)
{
    const auto &area = areas_[a];
    std::map<std::pair<int, int>, std::vector<size_t>> tile_users;
    for (size_t p = 0; p < products_.size(); ++p)
    {
        if (!eligible_in_area(products_[p], a))
            continue;
        const auto &layout = product_layouts_.at(products_[p].layout_key());
        const auto [ox, oy] = layout.area_origin;
        const auto count = factories_in_area_[p][a];
        if (ox < 0 || oy < 0 || ox + layout.bounding_width > area.pac_width ||
            oy + layout.bounding_height > area.pac_height)
        {
            cp_model_.AddEquality(count, 0);
            continue;
        }
        // Each anchored candidate already has a binary copy count and fixed geometry.
        std::set<std::pair<int, int>> occupied;
        for (const auto &entity : layout.entities)
            for (int x = entity.x; x < entity.x + entity.width; ++x)
                for (int y = entity.y; y < entity.y + entity.height; ++y)
                    occupied.emplace(x, y);
        for (const auto &[tile, directions] : layout.conveyor_cells)
            occupied.insert(tile);
        for (const auto &[x, y] : occupied)
            tile_users[{x + ox, y + oy}].push_back(p);
    }
    // A group of factories sharing several tiles only needs one conflict constraint.
    std::set<std::vector<size_t>> conflicts;
    for (const auto &[tile, users] : tile_users)
        if (users.size() > 1 && conflicts.insert(users).second)
        {
            LinearExpr occupancy;
            for (const size_t user : users)
                occupancy += factories_in_area_[user][a];
            cp_model_.AddLessOrEqual(occupancy, 1);
        }
}

void Solver::declare_area_constraints()
{
    for (size_t a = 0; a < areas_.size(); ++a)
    {
        if (areas_[a].pac_width <= 0 || areas_[a].pac_height <= 0)
        {
            for (size_t p = 0; p < products_.size(); ++p)
                cp_model_.AddEquality(factories_in_area_[p][a], 0);
            continue;
        }
        int W_a = areas_[a].pac_width;
        int H_a = areas_[a].pac_height;
        const auto eligible = [&](const Product &product) { return eligible_in_area(product, a); };
        const bool only_anchored =
            std::none_of(products_.begin(), products_.end(), [&](const Product &product)
                         {
                             return eligible(product) &&
                                    product_layouts_.at(product.layout_key()).fixed_area.empty();
                         });
        const auto &bus = areas_[a].depot_bus;
        std::optional<NoOverlap2DConstraint> movable_bus_clearance;
        if (!only_anchored && !bus.empty())
        {
            movable_bus_clearance = cp_model_.AddNoOverlap2D();
            for (const auto &piece : bus)
                movable_bus_clearance->AddRectangle(
                    cp_model_.NewFixedSizeIntervalVar(LinearExpr(piece.x), piece.width),
                    cp_model_.NewFixedSizeIntervalVar(LinearExpr(piece.y), piece.height));
        }
        for (size_t p = 0; p < products_.size(); ++p)
        {
            const auto &product = products_[p];
            const auto &layout = product_layouts_.at(product.layout_key());
            if (eligible(product) && !layout.fixed_area.empty() &&
                layout.overlaps_depot_bus(bus, layout.area_origin))
                cp_model_.AddEquality(factories_in_area_[p][a], 0);
        }
        const auto interferes = [](const BlueprintLayout &a, const BlueprintLayout &b)
        {
            for (const auto &target : a.needed_climates)
                for (const auto &zone : b.emitted_climates)
                    if (target.environment != zone.environment && target.x < zone.x + zone.width &&
                        zone.x < target.x + target.width && target.y < zone.y + zone.height &&
                        zone.y < target.y + target.height)
                        return true;
            return false;
        };
        for (size_t p = 0; p < products_.size(); ++p)
            if (eligible(products_[p]))
            {
                const auto &left = product_layouts_.at(products_[p].layout_key());
                for (size_t q = p + 1; q < products_.size(); ++q)
                    if (eligible(products_[q]))
                    {
                        const auto &right = product_layouts_.at(products_[q].layout_key());
                        if (interferes(left, right) || interferes(right, left))
                            cp_model_.AddLessOrEqual(
                                factories_in_area_[p][a] + factories_in_area_[q][a], 1);
                    }
            }

        if (only_anchored)
        {
            constrain_anchored_area(a);
            continue;
        }

        bool has_top_depot = false;
        int top_x1 = 0, top_x2 = W_a - 1;
        bool has_right_depot = false;
        int right_y1 = 0, right_y2 = H_a - 1;
        bool has_bottom_depot = false;
        int bot_x1 = 0, bot_x2 = W_a - 1;
        bool has_left_depot = false;
        int left_y1 = 0, left_y2 = H_a - 1;

        for (const auto &d : areas_[a].static_depots)
        {
            if (d.y1 == H_a && d.y2 == H_a)
            {
                has_top_depot = true;
                top_x1 = std::min(d.x1, d.x2);
                top_x2 = std::max(d.x1, d.x2);
            }
            if (d.x1 == W_a && d.x2 == W_a)
            {
                has_right_depot = true;
                right_y1 = std::min(d.y1, d.y2);
                right_y2 = std::max(d.y1, d.y2);
            }
            if (d.y1 == 0 && d.y2 == 0)
            {
                has_bottom_depot = true;
                bot_x1 = std::min(d.x1, d.x2);
                bot_x2 = std::max(d.x1, d.x2);
            }
            if (d.x1 == 0 && d.x2 == 0)
            {
                has_left_depot = true;
                left_y1 = std::min(d.y1, d.y2);
                left_y2 = std::max(d.y1, d.y2);
            }
        }

        std::vector<IntervalVar> x_intervals;
        std::vector<IntervalVar> y_intervals;
        std::vector<IntVar> slot_types;
        const std::map<int, int> depot_capacity{{0, has_top_depot ? top_x2 - top_x1 + 1 : 0},
                                                {90, has_right_depot ? right_y2 - right_y1 + 1 : 0},
                                                {180, has_bottom_depot ? bot_x2 - bot_x1 + 1 : 0},
                                                {270, has_left_depot ? left_y2 - left_y1 + 1 : 0}};
        std::map<int, LinearExpr> depot_usage;
        LinearExpr used_area;
        for (size_t p = 0; p < products_.size(); ++p)
        {
            const auto &layout = product_layouts_.at(products_[p].layout_key());
            if (layout.fixed_area.empty())
                used_area += LinearExpr::Term(factories_in_area_[p][a],
                                              layout.bounding_width * layout.bounding_height);
        }
        cp_model_.AddLessOrEqual(used_area, W_a * H_a);

        for (size_t k = 0; k < area_slots_[a].size(); ++k)
        {
            auto &slot = area_slots_[a][k];
            cp_model_.AddEquality(LinearExpr::Sum(slot.is_prod), slot.active);

            LinearExpr rot_sum;
            rot_sum += slot.is_rot[0];
            rot_sum += slot.is_rot[90];
            rot_sum += slot.is_rot[180];
            rot_sum += slot.is_rot[270];
            cp_model_.AddEquality(rot_sum, slot.active);
            // Slots are interchangeable. Sort product/orientation groups,
            // then their edge coordinate, to remove equivalent permutations.
            LinearExpr type_expression;
            for (size_t p = 0; p < products_.size(); ++p)
                type_expression += LinearExpr::Term(slot.is_prod[p], 4 * p);
            for (int rotation : {0, 90, 180, 270})
                type_expression += LinearExpr::Term(slot.is_rot[rotation], rotation / 90);
            type_expression += LinearExpr::Term(slot.active.Not(), 4 * products_.size());
            auto type = cp_model_.NewIntVar(Domain(0, 4 * products_.size()));
            cp_model_.AddEquality(type, type_expression);
            if (!slot_types.empty())
            {
                cp_model_.AddLessOrEqual(slot_types.back(), type);
                auto same = cp_model_.NewBoolVar();
                cp_model_.AddEquality(slot_types.back(), type).OnlyEnforceIf(same);
                cp_model_.AddNotEqual(slot_types.back(), type).OnlyEnforceIf(same.Not());
                const auto &previous = area_slots_[a][k - 1];
                for (int rotation : {0, 90, 180, 270})
                {
                    const auto current_position =
                        rotation == 0 || rotation == 180 ? slot.bx : slot.by;
                    const auto previous_position =
                        rotation == 0 || rotation == 180 ? previous.bx : previous.by;
                    cp_model_.AddLessOrEqual(previous_position, current_position)
                        .OnlyEnforceIf({same, slot.active, slot.is_rot[rotation]});
                }
            }
            slot_types.push_back(type);
            cp_model_.AddEquality(slot.bx, 0).OnlyEnforceIf(slot.active.Not());
            cp_model_.AddEquality(slot.by, 0).OnlyEnforceIf(slot.active.Not());

            LinearExpr bw_expr;
            LinearExpr bh_expr;
            LinearExpr attached;
            LinearExpr movable;
            for (size_t p = 0; p < products_.size(); ++p)
            {
                const auto &product = products_[p];
                const auto &layout = product_layouts_.at(product.layout_key());
                const bool requires_static_depot =
                    layout.fixed_area.empty() && layout.depot_length > 0;
                if (requires_static_depot)
                    attached += slot.is_prod[p];
                if (!eligible(product))
                    cp_model_.AddEquality(slot.is_prod[p], 0);
                if (movable_bus_clearance && layout.fixed_area.empty())
                    movable += slot.is_prod[p];
                if (!layout.fixed_area.empty())
                {
                    cp_model_.AddEquality(slot.bx, layout.area_origin.first)
                        .OnlyEnforceIf(slot.is_prod[p]);
                    cp_model_.AddEquality(slot.by, layout.area_origin.second)
                        .OnlyEnforceIf(slot.is_prod[p]);
                    cp_model_.AddEquality(slot.is_rot[0], 1).OnlyEnforceIf(slot.is_prod[p]);
                }
                int bw0 = layout.bounding_width;
                int bh0 = layout.bounding_height;

                for (int r : {0, 90, 180, 270})
                {
                    int cur_w = (r == 0 || r == 180) ? bw0 : bh0;
                    int cur_h = (r == 0 || r == 180) ? bh0 : bw0;
                    const bool fits_depot = requires_static_depot ? bw0 <= depot_capacity.at(r)
                                                                  : r < 180;
                    if (!fits_depot || cur_w > W_a || cur_h > H_a)
                    {
                        cp_model_.AddImplication(slot.is_prod[p], slot.is_rot[r].Not());
                        continue;
                    }

                    BoolVar is_pr = cp_model_.NewBoolVar();
                    cp_model_.AddBoolAnd({slot.is_prod[p], slot.is_rot[r]}).OnlyEnforceIf(is_pr);
                    cp_model_.AddBoolOr({slot.is_prod[p].Not(), slot.is_rot[r].Not()})
                        .OnlyEnforceIf(is_pr.Not());

                    bw_expr += LinearExpr::Term(is_pr, cur_w);
                    bh_expr += LinearExpr::Term(is_pr, cur_h);
                    if (requires_static_depot)
                        depot_usage[r] += LinearExpr::Term(is_pr, bw0);
                }
            }
            cp_model_.AddEquality(slot.bw, bw_expr);
            cp_model_.AddEquality(slot.bh, bh_expr);
            const auto needs_depot = cp_model_.NewBoolVar();
            cp_model_.AddEquality(needs_depot, attached);

            cp_model_.AddLessOrEqual(slot.bx + slot.bw, W_a);
            cp_model_.AddLessOrEqual(slot.by + slot.bh, H_a);

            if (has_top_depot)
            {
                const std::vector<BoolVar> top{needs_depot, slot.is_rot[0]};
                cp_model_.AddEquality(slot.by + slot.bh, H_a).OnlyEnforceIf(top);
                cp_model_.AddGreaterOrEqual(slot.bx, top_x1).OnlyEnforceIf(top);
                cp_model_.AddLessOrEqual(slot.bx + slot.bw - 1, top_x2)
                    .OnlyEnforceIf(top);
            }
            else
                cp_model_.AddImplication(needs_depot, slot.is_rot[0].Not());
            if (has_right_depot)
            {
                const std::vector<BoolVar> right{needs_depot, slot.is_rot[90]};
                cp_model_.AddEquality(slot.bx + slot.bw, W_a).OnlyEnforceIf(right);
                cp_model_.AddGreaterOrEqual(slot.by, right_y1).OnlyEnforceIf(right);
                cp_model_.AddLessOrEqual(slot.by + slot.bh - 1, right_y2)
                    .OnlyEnforceIf(right);
            }
            else
                cp_model_.AddImplication(needs_depot, slot.is_rot[90].Not());
            if (has_bottom_depot)
            {
                const std::vector<BoolVar> bottom{needs_depot, slot.is_rot[180]};
                cp_model_.AddEquality(slot.by, 0).OnlyEnforceIf(bottom);
                cp_model_.AddGreaterOrEqual(slot.bx, bot_x1).OnlyEnforceIf(bottom);
                cp_model_.AddLessOrEqual(slot.bx + slot.bw - 1, bot_x2)
                    .OnlyEnforceIf(bottom);
            }
            else
                cp_model_.AddImplication(needs_depot, slot.is_rot[180].Not());
            if (has_left_depot)
            {
                const std::vector<BoolVar> left{needs_depot, slot.is_rot[270]};
                cp_model_.AddEquality(slot.bx, 0).OnlyEnforceIf(left);
                cp_model_.AddGreaterOrEqual(slot.by, left_y1).OnlyEnforceIf(left);
                cp_model_.AddLessOrEqual(slot.by + slot.bh - 1, left_y2)
                    .OnlyEnforceIf(left);
            }
            else
                cp_model_.AddImplication(needs_depot, slot.is_rot[270].Not());
            // A free rectangle can always use the equivalent half-turn orientation.
            cp_model_.AddImplication(slot.is_rot[180], needs_depot);
            cp_model_.AddImplication(slot.is_rot[270], needs_depot);

            IntVar end_x = cp_model_.NewIntVar(Domain(0, W_a));
            IntVar end_y = cp_model_.NewIntVar(Domain(0, H_a));
            cp_model_.AddEquality(end_x, slot.bx + slot.bw);
            cp_model_.AddEquality(end_y, slot.by + slot.bh);
            IntervalVar ix = cp_model_.NewOptionalIntervalVar(slot.bx, slot.bw, end_x, slot.active);
            IntervalVar iy = cp_model_.NewOptionalIntervalVar(slot.by, slot.bh, end_y, slot.active);
            x_intervals.push_back(ix);
            y_intervals.push_back(iy);
            if (movable_bus_clearance)
            {
                const auto present = cp_model_.NewBoolVar();
                cp_model_.AddEquality(present, movable);
                movable_bus_clearance->AddRectangle(
                    cp_model_.NewOptionalIntervalVar(slot.bx, slot.bw, end_x, present),
                    cp_model_.NewOptionalIntervalVar(slot.by, slot.bh, end_y, present));
            }

            if (k + 1 < area_slots_[a].size())
            {
                cp_model_.AddGreaterOrEqual(slot.active, area_slots_[a][k + 1].active);
            }
        }

        for (const auto &[rotation, usage] : depot_usage)
            cp_model_.AddLessOrEqual(usage, depot_capacity.at(rotation));
        NoOverlap2DConstraint no_overlap = cp_model_.AddNoOverlap2D();
        for (size_t i = 0; i < x_intervals.size(); ++i)
            no_overlap.AddRectangle(x_intervals[i], y_intervals[i]);

        for (size_t p = 0; p < products_.size(); ++p)
        {
            LinearExpr total_p;
            for (size_t k = 0; k < area_slots_[a].size(); ++k)
            {
                total_p += area_slots_[a][k].is_prod[p];
            }
            cp_model_.AddEquality(factories_in_area_[p][a], total_p);
        }
    }
}

void Solver::declare_power_constraints()
{
    int64_t static_demand = 0;
    for (const auto &area : areas_)
        static_demand +=
            static_cast<int64_t>(facility_power_consumption(area.area_facilities, facility_power_));
    const int64_t max_power_allowed = static_cast<int64_t>(region_.base_power) - static_demand;
    const bool has_fuel_blueprint =
        std::any_of(products_.begin(), products_.end(), [&](const Product &product)
                    {
                        return !product.rebuilding &&
                               std::any_of(fuels_.begin(), fuels_.end(), [&](const Fuel &fuel)
                                           { return fuel.name == product.name && fuel.power > 0; });
                    });
    bool reported_power_limit = false;

    LinearExpr c_power_cons;
    for (size_t p = 0; p < products_.size(); ++p)
    {
        const auto factory_power = static_cast<int64_t>(
            facility_power_consumption(products_[p].factory_facilities, facility_power_));
        if (!has_fuel_blueprint && factory_power > max_power_allowed)
        {
            if (!reported_power_limit)
            {
                log(LogLevel::Info, "No fuel blueprint is available. Fixed infrastructure uses ",
                    static_demand, " W of ", region_.base_power, " W, leaving ",
                    max_power_allowed, " W for factories");
                reported_power_limit = true;
            }
            log(LogLevel::Info, products_[p].layout_key(), " needs ", factory_power,
                " W per factory and exceeds available base power");
        }
        if (factory_power > 0)
        {
            for (size_t a = 0; a < areas_.size(); ++a)
                c_power_cons += LinearExpr::Term(factories_in_area_[p][a], factory_power);
        }
    }
    for (size_t fu = 0; fu < fuels_.size(); ++fu)
    {
        c_power_cons +=
            LinearExpr::Term(num_batteries_active_[fu], -static_cast<int64_t>(fuels_[fu].power));
    }

    cp_model_.AddLessOrEqual(c_power_cons, max_power_allowed);
}

bool Solver::solve_model()
{
    SatParameters parameters;
    parameters.set_log_search_progress(false);
    parameters.set_num_workers(8);
    parameters.set_max_time_in_seconds(time_limit_seconds_);

    Model model;
    model.Add(NewSatParameters(parameters));

    const auto &problem = cp_model_.Build();
    log(LogLevel::Debug, "Regional CP-SAT model: ", problem.variables_size(), " variables, ",
        problem.constraints_size(), " constraints");
    response_ = SolveCpModel(problem, &model);
    return response_.status() == CpSolverStatus::OPTIMAL ||
           response_.status() == CpSolverStatus::FEASIBLE;
}

double Solver::objective_value() const
{
    return response_.objective_value() / static_cast<double>(obj_scale_factor_);
}

std::string Solver::status() const
{
    return CpSolverStatus_Name(response_.status());
}

} // namespace aic
