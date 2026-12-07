# Planner model and architecture

The planner generates a portfolio of factory blueprints, then optimizes where to install them and what to produce. Placement and routing have finite search budgets. A regional `OPTIMAL` result applies to the candidates generated in that run and the configured constraints.

```mermaid
flowchart LR
    Dataset --> ProductionPlan
    ProductionPlan --> FactoryNetwork
    FactoryNetwork --> BlueprintLayout
    BlueprintLayout --> Regional[Regional CP-SAT]
    BlueprintLayout --> Output[Terminal map or EnKAD JSON]
    Regional --> Report[Production report and area maps]
```

| Stage | Code | Input and output |
| --- | --- | --- |
| Load | [`src/data/`](src/data) | Read and validate local JSON. The `Dataset` contains catalog recipes and facilities, sale targets and fuels, regional resources, and area logistics. [`tools/import_catalog.py`](tools/import_catalog.py) refreshes the catalog separately. |
| Balance | [`recipe_graph.cpp`](src/production/recipe_graph.cpp) | `RecipeGraph::plan_target` turns a target and its eligible recipes and resources into a `ProductionPlan` with recipe rates, machine counts, inputs, outputs, and startup stock. |
| Allocate | [`production_network.cpp`](src/production/production_network.cpp) and [`pipe_distribution.cpp`](src/production/pipe_distribution.cpp) | Expand recipe counts into a `FactoryNetwork` of individual machines and infrastructure. Allocate streams to compatible ports and respect lane capacity. |
| Place and route | [`src/blueprint/`](src/blueprint) | Convert a `FactoryNetwork` into a `BlueprintLayout` with positions, rotations, belt and pipe paths, power coverage, and a footprint. |
| Optimize | [`src/regional/solver.cpp`](src/regional/solver.cpp) | Pick candidate copies, positions, production rates, and battery use under regional capacity and geometry constraints. |
| Display and export | [`src/output/`](src/output) | Render recipe plans, networks, blueprints, and regional reports. Export supported solid, movable layouts to EnKAD. |

[`src/app/main.cpp`](src/app/main.cpp) runs the selected command. Validation stops after balancing and checking required Depot supplier plans. Ordinary planning generates a portfolio, including any required crop or intermediate suppliers, then solves the region. `--blueprints-only` stops after routing and returns a failure status when a requested target or required supplier could not be generated.

The selectable approaches live together in [blueprint placement](src/blueprint/placement). Row expansion and the two CP-SAT modes share the [belt and pipe router](src/blueprint/conveyor_router.cpp), [pylon coverage solver](src/blueprint/power_coverage.cpp), and [layout compactor](src/blueprint/blueprint_compactor.cpp). These shared implementations sit alongside the [blueprint coordinator](src/blueprint/blueprint_solver.cpp).

- [Blueprint generation model](NEW_BLUEPRINT_MODEL.md) covers material balance, stream allocation, placement, routing, and power coverage.
- [Regional optimization model](NEW_MASTER_MODEL.md) covers the objective, shared budgets, Depot balances, and spatial packing.
- [Data maintenance](docs/DATA.md) covers imports, market filtering, and reproducible fixtures. [Wuling configuration](docs/DATA.md#wuling-reference-dataset) documents the area geometry and local feeds needed for that region.
