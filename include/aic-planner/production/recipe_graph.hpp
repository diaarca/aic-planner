#pragma once
#include "aic-planner/data/area.hpp"
#include "aic-planner/data/facility.hpp"
#include "aic-planner/data/mineral.hpp"
#include <iosfwd>
#include <map>
#include <set>

namespace aic
{
struct PlannerProfile;

enum class SeedLoopRole
{
    None,
    Picker,
    Planter,
    Harvest,
    Pylon
};
struct SeedLoopSpec
{
    std::string seed, flower;
    const Recipe *picker = nullptr;
    const Recipe *planter = nullptr;
    bool hydroponic = false;
};
struct ProductionStep
{
    const Facility *facility = nullptr;
    const Recipe *recipe = nullptr;
    double cycles_per_second = 0;
    int instances = 0;
    std::string seed_loop;
    SeedLoopRole loop_role = SeedLoopRole::None;
};
struct ProductionPlan
{
    double target_rate = 0;
    std::vector<ProductionStep> steps;
    std::map<std::string, double> external_rates;
    std::map<std::string, MaterialPhase> phases;
    const Area *area = nullptr;
    std::map<std::string, const Facility *> source_facilities;
    const Facility *movable_conduit_outlet = nullptr;
    const Facility *disperser = nullptr;
    const Facility *projector = nullptr;
    const Facility *pipe_splitter = nullptr;
    const Facility *pipe_converger = nullptr;
    const Facility *pipe_valve = nullptr;
    std::map<std::string, std::pair<const Facility *, double>> disposal;
    std::map<std::string, double> coproduct_rates;
    const Facility *coproduct_loader = nullptr;
    const Recipe *final_recipe = nullptr;
    bool compact_pipe_distribution = false;

    std::set<std::string> depot_plants;
    std::set<std::string> depot_intermediates;
    std::vector<std::string> startup_items;
    std::map<std::string, int> startup_stock;

    void print(std::ostream &out, const std::string &target) const;
};

std::string array_mode(const Recipe &recipe);

// Resolve steady-state material balances, including productive recycling loops.
class RecipeGraph
{
  public:
    RecipeGraph(const std::vector<Facility> &facilities, const std::vector<Mineral> &resources,
                bool automatic = false, const Area *area = nullptr,
                PlannerProfile *profile = nullptr);
    const Recipe *find_recipe(const std::string &item, const Facility *&facility) const;
    const Facility &facility(const std::string &name) const;
    bool is_resource(const std::string &item) const;
    std::set<std::string> depot_inputs_for(const std::string &target,
                                           const std::vector<Area> *component_areas = nullptr) const;
    std::vector<SeedLoopSpec> seed_loops() const;
    ProductionPlan plan_target(const std::string &target,
                               const std::set<const Recipe *> &excluded_final = {},
                               bool depot_plants = false,
                               bool prefer_simple_network = false,
                               const std::set<std::string> &depot_intermediates = {},
                               int final_instances = 1,
                               const Recipe *excluded_recipe = nullptr) const;
    bool has_alternative(const Recipe &recipe) const;
    void validate_target(const std::string &item) const;

  private:
    std::map<std::string, std::vector<std::pair<const Facility *, const Recipe *>>> recipes_;
    std::set<std::string> resources_;
    std::map<std::string, double> local_limits_;
    const Area *area_;
    std::map<std::string, const Facility *> facilities_;
    bool automatic_ = false;
    PlannerProfile *profile_;
    mutable std::map<std::string, std::pair<const Facility *, const Recipe *>> selected_;
};
} // namespace aic
