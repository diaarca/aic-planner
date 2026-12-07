# Blueprint generation model

Blueprint generation produces candidate factories at a full-speed final production rate. It checks material and transport capacity at steady state, physical routes, and local power coverage. See the [architecture overview](MODEL.md) for the boundary with regional optimization.

## Material balance

Let $x_r$ be the cycles per second of recipe $r$, $\tau_r$ its cycle time, and $a_{ir}$ its net output of item $i$ per cycle. The balance for item $i$ is

$$
\sum_r a_{ir}x_r + u_i = T_i + C_i + D_i + F_i.
$$

Here $u_i$ is eligible external supply, $T_i$ the target output, $C_i$ exported coproducts, $D_i$ treatment, and $F_i$ any dedicated feed. The solver tries eligible final recipes in descending nominal output and fixes the chosen final recipe at full speed. Standalone plant and seed loops instead use their net steady-state rate. Only declared supplies can enter the balance. A dependency cycle is feasible only if it can meet the target and the rest of the balance.

GLOP minimizes occupied machine capacity $\tau_r x_r$, weighted by footprint with a small power term. The planner rounds continuous capacities up to machine counts and adjusts where necessary for crop modules and port capacity. Wuling can use CBC when installed counts affect the balance through activation, climate, or Array feeds. The relation $\tau_r x_r \le n_r$ bounds the rate by installed count $n_r$, and the feed is charged per machine. A mixed-integer balance can also favor a simpler pipe network.

## Seed loops and Depot supply

A seed picker consumes one plant and produces two seeds. One planter returns a plant to its picker and the spare seed goes to a harvesting planter or the output of a seed-only loop. The pair can run concurrently once primed. With recipe times $\tau_{pick}$ and $\tau_{plant}$ and belt capacity $C$, the steady-state period is $\max(\tau_{pick}, \tau_{plant}, 1/C)$. The two-second Valley IV recipes yield **30 spare seeds/minute** or **30 harvested plants/minute**. Startup stock primes the two recipe cycles. Row expansion also accounts for transit on longer return belts.

By default, factories unload plants from the shared regional Depot and standalone crop loops supply it. `--embedded-plants` keeps the loop in the consuming blueprint. The straight Valley IV crop module is 15×9. Row expansion can rotate it or try a folded 11×13 module. Wuling crop suppliers deliver through a Depot Loader, and hydroponic planting uses a local water feed.

## Stream allocation

`build_factory_network` instantiates individual production machines and infrastructure. An integer-scaled CP-SAT flow model assigns material streams to compatible endpoints. For flow $f_e$ and activity $b_e$ on a possible lane $e$, the bounds are $b_e \le f_e \le C_e b_e$ in scaled units. The model enforces each machine's material demand and supply. Each lane needs its own input and output ports. Parallel lanes can carry a stream whose rate exceeds one lane's capacity. The objective penalizes active lanes and uses entity index distance as a smaller term.

Solid belts carry up to 30 items/minute per lane. Pipes carry up to 120 units/minute, subject to source capacity and compatible port bindings. Wuling pipe distribution can insert splitters, convergers, and flow controls. Dedicated activation feeds use the designated port. The target leaves through a stash, Depot Loader, or configured Rebuilding Supply Port depending on the candidate.

## Placement algorithms

[Row expansion](src/blueprint/placement/row_expansion.cpp) and [CP-SAT](src/blueprint/placement/cp_sat.cpp) live in the `blueprint/placement/` folder. Both CP-SAT modes share one implementation.

| Mode | Search |
| --- | --- |
| `row-expansion` | Pack facilities by dependency depth and keep each seed loop together. Start at the maximum of total unloader frontage and widest block, then prioritize additional vertical room before widening. The Valley IV default ranks routed layouts by width, footprint area, and belt tiles. |
| `cp-sat-grouped` | Try CP-SAT with dependency rows, then mixed-material columns for appropriate anchored networks. Fall back to the general placement search. This is the Wuling default. |
| `cp-sat` | Start with the general model over integer positions and quarter-turns. Use non-overlapping rectangles, permitted orientations, Depot attachments, port approach clearance, and applicable site and climate constraints. Dense anchored networks can also use a wiring-oriented search in either CP-SAT mode. |

Row expansion rejects placements where the number of belts that must cross a horizontal cut exceeds its open crossing capacity. For a fixed shelf order, the next shelf starts at depth $d_{i+1}=d_i+h_i+g_i$, where $h_i$ is current shelf height and $g_i$ is the gap. After a conflict it estimates which $g_i$ to increase by sweeping the projected horizontal intervals of competing streams. It can also try unused compatible ports. The physical router checks the resulting paths. See the original references for [layered layout](https://emden.github.io/_pages/Documentation/TSE93.pdf), [congestion-aware spreading](https://web.eecs.umich.edu/~imarkov/pubs/conf/iccad09-crisp.pdf), and [negotiated routing](https://janders.eecg.utoronto.ca/1387_2015/readings/pathfinder.pdf).

## Routing

The negotiated-congestion router uses A* over tile coordinates, layer, and incoming direction. Manhattan distance times the cheapest possible step cost is its heuristic. Costs account for bends, bridge use, occupancy, and congestion history. Routes respect machine footprints, endpoint approach, and phase-specific crossing rules. The router reroutes contested streams and can try alternate combinations for residual conflicts. An unresolved route returns conflict information to placement, which can move facilities, clear routing space, or try a different port or pose. [Routing implementation](src/blueprint/conveyor_router.cpp)

In Wuling, configured Depot Bus pieces are shared ground facilities. Their footprints block facility placement and solid routes. Liquid and gas pipe routes may use the tiles above the bus, including at a port approach. The blueprint map shows nearby bus pieces as context for its loaders, unloaders, and pipes.

## Power coverage

A CP-SAT set-cover pass places pylons after routing. A facility is covered when its footprint intersects a pylon's supply rectangle. Candidate pylons clear routes and facility footprints. The objective favors fewer pylons inside the existing bounds. Valley IV uses the Electric Pylon, which covers 12×12 tiles with its footprint included. Wuling defaults to the Xiranite Pylon. Wire connections to the external grid are handled in game. [Power coverage implementation](src/blueprint/power_coverage.cpp)

## Compaction

Compaction can collapse rows or columns across straight belts while preserving route, port, and bridge geometry. For eligible movable layouts, `--compact-seconds` allows further search after a feasible result. CP-SAT compares area, belt length, and perimeter. Anchored candidates keep the coordinates tested against area logistics. Use `--blueprint-size WIDTHxHEIGHT` to bound movable search geometry or cap the finished footprint of an anchored factory. [Compaction implementation](src/blueprint/blueprint_compactor.cpp)

## Wuling candidate generation

Wuling balances candidates per area using local extraction, climate and Array settings, and Depot Bus geometry. It can reuse a routed layout when the network geometry and transport topology match and an area translation preserves the required attachments. Each candidate retains its own recipe and material rates. Bounded recipe exclusions can produce up to two additional routed variants per target and area when their external inputs, throughput, or coproducts differ. Internal intermediates such as Hetonite can use the shared Depot, in which case the planner also generates eligible supplier factories. See [Wuling configuration](docs/DATA.md#wuling-reference-dataset).

## Diagnose an incomplete portfolio

1. `--validate` checks the material balance and required Depot supplier plans. Review missing inputs, recipes, and local sources first.
2. `--show-recipe-graph` displays the balance and `--show-production-network` displays the allocated machines, ports, and flows. If the balance succeeds and allocation fails, inspect lane capacity and compatible ports.
3. Run a target with `--product`, `--blueprints-only`, and `--log-level debug` to inspect placement and routing failures. A time limit or exhausted search leaves other layouts possible.
4. A routed factory still needs enough space, power, and supply in the regional plan. See the [regional model](NEW_MASTER_MODEL.md) for those constraints.
