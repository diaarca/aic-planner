# Planner model overview

The JSON-only planner uses two stages:

1. [Blueprint generation](NEW_BLUEPRINT_MODEL.md) balances upstream material flows, instantiates facilities, and allocates conveyor ports. Row expansion is the default layout algorithm. CP-SAT placement is also available. Routing conflicts can trigger placement retries.
2. [Regional optimization](NEW_MASTER_MODEL.md): choose production rates, battery use, and placements of the generated blueprints under regional supply, storage, power, depot, and non-overlap constraints.

A generated blueprint is a candidate under the implemented modeling assumptions. Placement and routing have bounded search budgets. A timeout or exhausted search leaves feasibility unresolved for other possible layouts.

Regional targets and prices are derived from every eligible imported sale offer. Material planning minimizes a continuous occupied-capacity/power objective and rounds facility counts. The regional solver receives one routed candidate per supported target, with the final production facility at full utilization. Unsupported targets remain in the imported market and are reported explicitly. The solver reports the actual CP-SAT status. An `OPTIMAL` solution is optimal over these candidates and the modeled region. Production rates are integer items per minute. Fractional recipe consumption and per-unit cycle times use conservative fixed-point rounding, and prices retain up to three decimal places.

Regional resource supplies are declared in `region.json`. Missing recipes do not imply unlimited external supply. The importer preserves upstream mechanics that the solver cannot yet model; see [supported behavior](README.md#datasets-and-supported-behavior) and [data conventions](docs/DATA.md).

Plant modules use a picker/planter pair that replenishes itself and supplies spare seeds to a harvesting planter. The recorded modules output 30 plants/minute after warmup. The default regional plan uses standalone crop loops and matches loop capacity to factories' aggregate depot demand. With `--embedded-plants`, each consuming factory includes enough modules to supply its final recipe. Seed-only blueprints use the two-machine pair and export 30 seeds/minute.

The regional solve uses interchangeable-slot ordering, aggregate area and depot-edge bounds, and the minimum factory count needed to support each modeled production rate. Crop suppliers are sized against the depot crop balance. The default solve budget is 30 seconds. A `FEASIBLE` result includes the solver's upper bound on net value per minute, which shows how much room for improvement remains. Use `--solve-seconds` to adjust the budget.
