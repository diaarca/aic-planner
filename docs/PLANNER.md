# Planner architecture

The planner balances recipes, builds and routes individual factories, then optimizes production across the selected region. The [data guide](DATA.md) describes the inputs and the [mathematical models](MODELS.md) describe what each solver can prove.

```mermaid
flowchart LR
    Dataset --> ProductionPlan
    ProductionPlan --> FactoryNetwork
    FactoryNetwork --> BlueprintLayout
    BlueprintLayout --> Portfolio["Blueprint portfolio"]
    Portfolio --> Regional["Regional CP-SAT"]
    Portfolio --> Views["Factory maps and EnKAD files"]
    Regional --> Report["Production report and area maps"]
```

| Stage | Code | Data passed to the next stage |
| --- | --- | --- |
| Load | [`src/data/`](../src/data) | `Dataset` contains facilities, recipes, eligible sale products, fuels, and regional and area constraints. Catalog import runs separately. |
| Balance | [`recipe_graph.cpp`](../src/production/recipe_graph.cpp) | `RecipeGraph::plan_target` selects eligible recipes and produces a `ProductionPlan` with rates, machine counts, external inputs, outputs, and startup stock. |
| Allocate streams | [`production_network.cpp`](../src/production/production_network.cpp) and [`pipe_distribution.cpp`](../src/production/pipe_distribution.cpp) | `FactoryNetwork` contains individual machines and infrastructure, with material flows allocated to compatible endpoints. Tile paths are added during routing. |
| Place and route | [`src/blueprint/`](../src/blueprint) | `BlueprintLayout` records facility positions and orientations, belt and pipe paths, crossings, power coverage, and finished bounds. An anchored layout also carries its origin in the area. |
| Optimize | [`src/regional/solver.cpp`](../src/regional/solver.cpp) | A CP-SAT result selects installed copies, their locations, modeled production rates, and active batteries. |
| Render and export | [`src/output/`](../src/output) | Terminal views and regional results are rendered separately from the EnKAD export of supported solid, movable layouts. |

[`src/app/cli.cpp`](../src/app/cli.cpp) handles options. [`src/app/main.cpp`](../src/app/main.cpp) loads the dataset, creates solver contexts, and assembles the portfolio. It passes a `Product` for each candidate alongside its `BlueprintLayout`, paired by `Product::layout_key()`. The product carries the price, output timing, material costs, and Depot demands. Multiple candidates for the same sale item can have different recipes, areas, or attachment sites. Regional storage and sale accounting aggregate by item.

Valley IV builds a shared portfolio and docks eligible layouts to area edges during regional solving. Wuling checks recipe eligibility in each area because available feeds, climates, and Array configurations vary. The planner can reuse routed geometry when facility shapes and stream topology match and it can bind the layout to compatible logistics in the destination area. It keeps each candidate's own recipes, item labels, and flow rates. A bounded recipe search can route up to two alternative material plans per sale target and area.

## Blueprint generation files

| Responsibility | Implementation |
| --- | --- |
| Build and reuse candidates | [`blueprint_solver.cpp`](../src/blueprint/blueprint_solver.cpp) coordinates balance, stream allocation, placement, caching, and recipe alternatives. |
| Choose facility poses | [`placement/`](../src/blueprint/placement) holds row expansion, greedy placement, and both CP-SAT modes. |
| Route material streams | [`conveyor_router.cpp`](../src/blueprint/conveyor_router.cpp) connects belt and pipe endpoints and returns conflict information to placement. |
| Cover machines with pylons | [`power_coverage.cpp`](../src/blueprint/power_coverage.cpp) chooses legal pylon cells after routing. |
| Shrink feasible layouts | [`blueprint_compactor.cpp`](../src/blueprint/blueprint_compactor.cpp) contracts safe grid lines while preserving route geometry. |
| Build crop templates and transform layouts | [`plant_module.cpp`](../src/blueprint/plant_module.cpp) manages crop templates and startup stock. [`blueprint_layout.cpp`](../src/blueprint/blueprint_layout.cpp) normalizes and rotates layouts. |

Placement experiments belong in `placement/`. Compare algorithms with the same production network and constraints so changes in recipe selection or stream allocation do not confound the comparison. Routing experiments work at `route_conveyors`, where ordered paths, phase and crossing information, and conflict feedback are consumed by placement, compaction, and output.

## Trace a planning run

```sh
./build/bin/aic_planner --validate data/wuling
./build/bin/aic_planner --product ferrium_part --blueprints-only \
  --show-recipe-graph --show-production-network --show-blueprints data/test
./build/bin/aic_planner --product ferrium_part --show-blueprints --profile data/test
```

| Symptom | Stage to inspect |
| --- | --- |
| An expected price or product is missing | Use `--list-products` and check market and outpost configuration. |
| A recipe chain fails to balance | `--validate` checks material feasibility and required Depot suppliers. Check missing recipes, supplies, or local mechanics. |
| A plan balances but has no factory network | Check lane capacity and compatible ports against the recipe rates. |
| A network has no routed layout | Isolate the target with `--product`, `--blueprints-only`, and `--log-level debug`. Inspect port approaches, route conflicts, footprint limits, and power coverage. `--placement-seconds` tunes the placement search. A run can invoke several passes across variants or areas. |
| A valid layout is omitted from the regional plan | Check area eligibility, overlap, shared supply, installed power, storage, and the reported objective bound. |
| A rendered layout fails to export | Check the exporter diagnostics for unsupported IDs, pipe routes, fixed positions, or the ground-only belt search. |

`--blueprints-only` skips the regional solve and requires a routed candidate for each requested target and required supplier. `--profile` reports elapsed seconds by stage, with a separate breakdown for placement algorithms, routing, coverage, compaction, and other blueprint work.
