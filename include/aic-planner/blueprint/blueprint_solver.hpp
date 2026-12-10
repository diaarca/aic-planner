#pragma once

#include "aic-planner/data/area.hpp"
#include "aic-planner/blueprint/blueprint_layout.hpp"
#include "aic-planner/blueprint/blueprint_options.hpp"
#include "aic-planner/data/mineral.hpp"
#include "aic-planner/data/product.hpp"
#include "aic-planner/production/recipe_graph.hpp"
#include "aic-planner/production/production_network.hpp"
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace aic
{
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
                    const std::vector<Area> &areas, BlueprintOptions options = {},
                    const BlueprintSolver *share_cache_with = nullptr);

    bool solve(Product &product, BlueprintLayout &layout, bool reuse_only = false);
    std::vector<std::pair<Product, BlueprintLayout>> solve_alternatives(const Product &product);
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
    using LayoutCache = std::map<std::string, std::vector<RoutedLayout>>;
    std::shared_ptr<LayoutCache> routed_layouts_;
    std::shared_ptr<std::map<std::string, FactoryNetwork>> allocated_networks_;
    std::optional<ProductionPlan> last_plan_;

    bool solve_plan(Product &product, BlueprintLayout &layout, const ProductionPlan &plan,
                    bool reuse_only = false);

    struct PlacementProblem
    {
        const std::string &name;
        const ProductionPlan &plan;
        const std::map<int, int> &module_pylons;
        int grid_w, grid_h;
        bool complex_network, standalone_plant;
        bool anchored;
    };
    struct RoutedPlacement
    {
        BlueprintLayout layout;
        std::vector<StreamLink> streams;
        std::vector<std::pair<int, int>> reserved_approaches;
        std::pair<int, int> origin;
    };
    bool generate_layout(const PlacementProblem &problem, const FactoryNetwork &network,
                         BlueprintLayout &layout);
    bool place_factory(const PlacementProblem &problem, const FactoryNetwork &network,
                       RoutedPlacement &result);
    bool solve_row_expansion(const PlacementProblem &problem, FactoryNetwork network,
                             RoutedPlacement &result);
    bool solve_greedy(const PlacementProblem &problem, const FactoryNetwork &network,
                      RoutedPlacement &result);
    void compact_destroy_repair(const PlacementProblem &problem, const FactoryNetwork &network,
                                RoutedPlacement &result,
                                std::chrono::steady_clock::time_point deadline);
    void compact_constraint_graph(const PlacementProblem &problem, const FactoryNetwork &network,
                                  RoutedPlacement &result,
                                  std::chrono::steady_clock::time_point deadline);
    bool search_greedy(const PlacementProblem &problem, const FactoryNetwork &network,
                       RoutedPlacement &result, std::chrono::steady_clock::time_point deadline,
                       bool repairing);
    struct RepairNeighborhood
    {
        std::vector<int> facilities;
        int trimmed_side = -1;
        int trim_depth = 0;
    };
    static RepairNeighborhood destroy_neighborhood(const RoutedPlacement &placement,
                                                    std::vector<int> movable,
                                                    size_t facility_count, int iteration);
    bool solve_cp_sat(const PlacementProblem &problem, const FactoryNetwork &network,
                      RoutedPlacement &result);
    enum class PlacementPass
    {
        Standard,
        Feasibility,
        CompactProbe
    };
    bool solve_cp_sat_placement(const PlacementProblem &problem, FactoryNetwork network,
                                const std::map<int, std::vector<int>> &stages,
                                RoutedPlacement &result,
                                PlacementPass pass = PlacementPass::Standard, bool columns = false);
    static PlacedBlueprintEntity place_entity(const FactoryEntity &entity, int x, int y,
                                               int rotation, int instance_index);
};

} // namespace aic
