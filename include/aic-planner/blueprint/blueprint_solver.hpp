#pragma once

#include "aic-planner/data/area.hpp"
#include "aic-planner/blueprint/blueprint_layout.hpp"
#include "aic-planner/blueprint/blueprint_options.hpp"
#include "aic-planner/data/mineral.hpp"
#include "aic-planner/data/product.hpp"
#include "aic-planner/production/recipe_graph.hpp"
#include <map>
#include <string>
#include <vector>

namespace aic
{
struct FactoryNetwork;
struct FactoryEntity;

enum class BlueprintStatus
{
    Success,
    Infeasible,
    Timeout,
    RoutingExhausted
};

class BlueprintSolver
{
  public:
    BlueprintSolver(const std::vector<Facility> &facilities, const std::vector<Mineral> &minerals,
                    const std::vector<Area> &areas, BlueprintOptions options = {});

    bool solve(Product &product, BlueprintLayout &layout);
    BlueprintStatus status() const
    {
        return status_;
    }

  private:
    RecipeGraph graph_;
    BlueprintOptions options_;
    BlueprintStatus status_ = BlueprintStatus::Infeasible;
    const std::vector<Area> &areas_;
    const Facility *electric_pylon_ = nullptr;
    struct RoutedLayout
    {
        BlueprintLayout layout;
        std::vector<int> entity_order, stream_order;
    };
    std::map<std::string, RoutedLayout> routed_layouts_;

    struct PlacementProblem
    {
        const std::string &name;
        const ProductionPlan &plan;
        const std::map<int, int> &module_pylons;
        int grid_w, grid_h;
        bool complex_network, standalone_plant;
    };
    bool generate_layout(const PlacementProblem &problem, const FactoryNetwork &network,
                         BlueprintLayout &layout);
    bool solve_row_expansion(const PlacementProblem &problem, FactoryNetwork network,
                             BlueprintLayout &layout);
    bool solve_placement(const PlacementProblem &problem, FactoryNetwork network,
                         const std::map<int, std::vector<int>> &stages, BlueprintLayout &layout);
    static PlacedBlueprintEntity place_entity(const FactoryEntity &entity, int x, int y,
                                               int rotation, int instance_index);
    bool is_mineral(const std::string &item) const;
};

} // namespace aic
