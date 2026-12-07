# Mathematical models

The planner generates feasible factory candidates before optimizing the region. Recipe balancing, factory layout search, and regional selection have separate objectives. See the [planner architecture](PLANNER.md) for the corresponding inputs and implementations.

## Recipe balance

Let $x_r$ be the cycles per second of recipe $r$, $\tau_r$ its cycle time, and $a_{ir}$ its net output of item $i$ per cycle. The steady-state balance of each item is

$$
\sum_r a_{ir}x_r + u_i = T_i + C_i + D_i + F_i.
$$

Here $u_i$ is eligible external supply, $T_i$ is target output, $C_i$ is a Depot coproduct, $D_i$ is waste treatment, and $F_i$ is any fixed feed. The solver tries final recipes in descending nominal output and fixes the designated final recipe at full speed for the requested machine count, usually one. Standalone crop and seed loops use their net steady-state throughput. Upstream utilization follows from the material balance.

GLOP minimizes occupied machine capacity $\tau_r x_r$, weighted by footprint with a small power term. The planner rounds continuous capacities up to machine counts and adjusts for crop modules and port capacity. With fixed activation, climate, or Array feeds, CBC can optimize integer machine counts $n_r$ subject to $\tau_r x_r \le n_r$ and charge the feed per installed machine. The mixed-integer model can also favor simpler pipe networks. [Recipe balance implementation](../src/production/recipe_graph.cpp)

A seed picker converts one plant into two seeds. One planter returns plants to the picker and the other seed can be exported or planted for harvest. For the one-item feedback loop with picker and planter times $\tau_{pick}$ and $\tau_{plant}$ and belt capacity $C$ in items per second, the steady-state period is $\max(\tau_{pick},\tau_{plant},1/C)$. The two-second Valley IV recipes yield 30 spare seeds or harvested plants per minute. Startup stock primes the loop and can be larger for a longer return path. [Plant modules](../src/blueprint/plant_module.cpp)

## Network and blueprint feasibility

### Stream allocation

An integer-scaled CP-SAT model allocates per-machine flows to compatible endpoints. For a possible lane $e$ with scaled flow $f_e$, activation $b_e \in \{0,1\}$, and capacity $C_e$, the model enforces $b_e \le f_e \le C_e b_e$. It balances each machine's inputs and outputs subject to the available ports and minimizes active lanes with a smaller distance penalty based on entity indices. Solid belts carry up to 30 items/minute per lane. Pipes carry up to 120 units/minute, subject to source capacity and compatible bindings. Pipe distribution can insert splitters, convergers, and flow controls. [Stream allocation](../src/production/production_network.cpp) · [Pipe distribution](../src/production/pipe_distribution.cpp)

### Placement

| Mode | Search and layout preference |
| --- | --- |
| `row-expansion` | Pack dependency levels as shelves, starting at the maximum of total unloader frontage and widest block. Increase depth before widening, and try unused compatible ports when needed. Rank feasible layouts by frontage, area, then belt length. This is the Valley IV default. |
| `cp-sat` | Search over integer positions and legal quarter-turns with non-overlap, port clearance, attachment, and applicable site and climate constraints. |
| `cp-sat-grouped` | Try CP-SAT with dependency rows and applicable mixed-material groupings before general placement. This is the Wuling default. |
| `greedy` | Try a bounded series of legal grid poses using port distance, shape, and clearance. Embedded crop modules and Array projectors use CP-SAT placement. |

For a fixed shelf order, row expansion places the next shelf at $d_{i+1}=d_i+h_i+g_i$, with shelf height $h_i$ and gap $g_i$. It can reject a placement when the belt demand across a horizontal cut exceeds its open capacity. After a conflict it estimates which gaps to increase by sweeping horizontal intervals of competing streams. [Placement implementations](../src/blueprint/placement) · [Layered layout](https://emden.github.io/_pages/Documentation/TSE93.pdf) · [Congestion-aware spreading](https://web.eecs.umich.edu/~imarkov/pubs/conf/iccad09-crisp.pdf)

### Routing, coverage, and compaction

The shared router runs A* over tile coordinates, elevation, and incoming direction. Manhattan distance provides a lower bound. Path costs also account for turns, bridges, occupancy, and historical congestion. The negotiated-congestion pass raises the cost of contested tiles and reroutes conflicting streams. It can try alternative paths for residual conflicts and return unresolved conflicts to placement. Legal crossings depend on transport phase, elevation, and direction. In Wuling, shared Depot Bus tiles reserve the ground while allowing overhead pipes. [Router implementation](../src/blueprint/conveyor_router.cpp) · [PathFinder](https://janders.eecg.utoronto.ca/1387_2015/readings/pathfinder.pdf)

Pylon coverage uses a CP-SAT set-cover model with non-overlap constraints. For each machine $m$ that needs local coverage, let $P_m$ be the legal pylon poses whose supply rectangle intersects its footprint. The selection variables $z_p$ satisfy $\sum_{p\in P_m} z_p \ge 1$. Pylon poses clear occupied geometry and each tile can belong to at most one pylon footprint. The objective prioritizes fewer pylons, then favors placements inside existing bounds. The regional power budget separately accounts for electrical generation and draw. [Power coverage](../src/blueprint/power_coverage.cpp)

Compaction can remove grid lines crossed by straight belts while preserving ports, crossings, and clearance. `--compact-seconds` gives eligible searches more time to improve feasible layouts. Greedy and CP-SAT prioritize routed footprint and then transport length. Anchored candidates keep their verified positions. A time limit or exhausted placement or routing search can leave feasible geometry undiscovered. [Layout compaction](../src/blueprint/blueprint_compactor.cpp)

## Regional selection and packing

Let $n_{ba}$ be the number of copies of blueprint candidate $b$ in area $a$, $q_b$ its modeled production rate, and $R_b$ its full-speed output per copy. Production is bounded by $q_b \le R_b\sum_a n_{ba}$. Ordinary sale candidates also have an upper bound on idle capacity to avoid installing an unnecessary copy. An installed factory can be assigned a rate below its blueprint's full-speed capacity.

If $v_b$ is unit sale value and fuel type $f$ has unit value $v_f$, burn duration $d_f$ seconds, and $k_f$ active batteries, the regional objective is net sale value per minute.

$$
\max \left(\sum_b v_b q_b - \sum_f v_f \frac{60}{d_f}k_f\right).
$$

Rates and counts are integer decisions. The implementation uses fixed-point integer coefficients for fractional flows and prices. Fuel production aggregated by item must cover $60k_f/d_f$ per minute. Internal suppliers and rebuilding deliveries carry zero sale value. The objective uses prices before outpost cash limits and liaison bonuses. [Regional model implementation](../src/regional/solver.cpp)

| Constraint | What is enforced |
| --- | --- |
| Regional inputs | Total recurring solid inputs fit regional supply. An intermediate supplier is charged for its gross production, including units sent to consumers. |
| Local inputs | Each area's total full-speed factory demand fits its finite local budgets. The Wuling reference dataset treats water as unlimited upstream and budgets Inergen, Xiragen, and Precipitation Acid. |
| Power | Installed factories and fixed infrastructure fit base generation plus active battery output. |
| Storage | Retained output, including relevant coproducts, fits per-item inventory over 48 hours. Fuel burned for grid power is deducted where applicable. |
| Infrastructure | Configured facility and Depot caps include fixed and generated facilities. Shared Depot Bus pieces count once. Rebuilding deliveries meet their configured rate at eligible ports. |

### Depot supply

Consumers reserve crops and Depot intermediates at their full blueprint input rates. A consumer with demand $d_{bi}$ per copy contributes $d_{bi}\sum_a n_{ba}$ to the shared demand for item $i$. Eligible suppliers reserve the full output of their installed copies. The crop balance subtracts demand and modeled sales, then bounds surplus below the largest eligible supplier's per-copy capacity. The intermediate balance also accounts for compatible coproducts and constrains remaining output by storage.

Standalone crop suppliers are the default. `--embedded-plants` keeps the loops in consuming factories. Wuling's optional `--depot-components` recursively builds reusable suppliers for eligible solid intermediates. It cuts dependencies that admit an acyclic order through the Depot. A required pipe waste loop that returns a solid input stays in the same factory. Liquids and gases remain local to their pipe network. Wuling supplier modules load onto the local Depot Bus while consumers can draw from the shared regional Depot.

### Spatial packing

Movable candidates use optional intervals in `NoOverlap2D`. Each active slot selects one candidate and rotation. An edge-docked blueprint must fit its Depot segment and place its docking side flush with the area boundary.

A fixed source, Depot Bus attachment, or rebuilding port can anchor a candidate at a verified site. In an area with only anchored candidates, the solver uses one binary selection per candidate site and constrains occupied tiles directly. Bounding boxes can overlap when occupied geometry and climate constraints permit. Areas with movable candidates use rectangle packing. For eligible anchored layouts in Depot component mode, the planner can offer up to six compatible sites per original or half-turned orientation, including the primary site.

### Solver results

`--solve-seconds` controls the regional search and defaults to 30 seconds. `OPTIMAL` certifies the best objective over the generated portfolio and configured constraints. `FEASIBLE` reports an incumbent with no optimality proof. `INFEASIBLE` certifies that the modeled constraints cannot all be met. `UNKNOWN` means the search ended without an incumbent or a proof of infeasibility. Additional regional search time can improve selection and packing within the same portfolio.
