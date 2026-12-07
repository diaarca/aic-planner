# Mathematical models

The planner generates feasible factory candidates before optimizing the region. Recipe balancing, factory layout search, and regional selection have separate objectives. See the [planner architecture](PLANNER.md) for the corresponding inputs and implementations.

## Recipe balance

Let $x_r$ be the cycles per second of recipe $r$, $\tau_r$ its cycle time, and $a_{ir}$ its net output of item $i$ per cycle. The steady-state balance of each item is

$$
\sum_r a_{ir}x_r + u_i = T_i + C_i + D_i + F_i.
$$

Here $u_i$ is eligible external supply, $T_i$ is target output, $C_i$ is a Depot coproduct, $D_i$ is waste treatment, and $F_i$ is any fixed feed. The solver tries final recipes in descending nominal output and fixes the designated final recipe at full speed for the requested machine count, usually one. Standalone crop and seed loops use their net steady-state throughput. Upstream utilization follows from the material balance.

For a selected final recipe $r^\star$ and requested count $N$, the balance fixes $x_{r^\star}=N/\tau_{r^\star}$ and disables the other recipes that output the target. Each recipe rate is nonnegative, and an external supply variable has bounds $0\le u_i\le U_i$ when the input is available. The normal objective weights occupied machine capacity $\tau_r x_r$ by footprint in tiles plus $0.01$ times machine power, with additional costs for external inputs and disposal or coproduct outputs.

GLOP solves the continuous model. The planner rounds continuous capacities up to machine counts and adjusts the plan for crop modules and port capacity. CBC handles cases with fixed feeds and the pipe simplification search. For recipes with integer counts $n_r$, the model imposes $\tau_r x_r\le n_r\le\tau_r x_r+1-10^{-6}$ and charges $F_i=\sum_r \phi_{ir} n_r$ when recipe $r$ needs fixed feed $\phi_{ir}$ per machine. In the pipe simplification pass, the objective emphasizes machine counts and penalizes recipes with more fluid ingredients, fluid outputs, or dedicated feeds. [Recipe balance implementation](../src/production/recipe_graph.cpp)

A seed picker converts one plant into two seeds. One planter returns plants to the picker and the other seed can be exported or planted for harvest. For the one-item feedback loop with picker and planter times $\tau_{pick}$ and $\tau_{plant}$ and belt capacity $C$ in items per second, the steady-state period is $\max(\tau_{pick},\tau_{plant},1/C)$. The two-second Valley IV recipes yield 30 spare seeds or harvested plants per minute. Startup stock primes the loop and can be larger for a longer return path. [Plant modules](../src/blueprint/plant_module.cpp)

## Network and blueprint feasibility

### Stream allocation

Let $E^+_{mi}$ and $E^-_{mi}$ be the potential outgoing and incoming lanes for material $i$ at entity $m$. Let $S_{mi}$ and $D_{mi}$ be its fixed supply and demand in scaled units. The CP-SAT variables are integer flows $f_e$ and binary lane activations $b_e$.

$$
b_e \le f_e \le C_e b_e,\qquad
\sum_{e\in E^+_{mi}} f_e=S_{mi},\qquad
\sum_{e\in E^-_{mi}} f_e=D_{mi}.
$$

The number of active lanes at each entity is bounded by the available input and output ports. In area-specific plans, binary variables $z_{ep}$ assign each active lane to one compatible port per endpoint. Thus $\sum_p z_{ep}=b_e$ for each endpoint and $\sum_e z_{ep}\le 1$ for each physical port. Dedicated activation ports also have a prescribed total flow. For parallel lanes with the same endpoints and material, the model orders the flows from largest to smallest. It minimizes $\sum_e(100000+|\operatorname{src}(e)-\operatorname{dst}(e)|)b_e$ with an extra preference for ports near corners in the pipe simplification pass. The source and destination indices in this objective are entity IDs.

Solid belts carry up to 30 items/minute per lane. Pipes carry up to 120 units/minute, subject to source capacity and compatible bindings. Pipe distribution can insert splitters, convergers, and flow controls. [Stream allocation](../src/production/production_network.cpp) · [Pipe distribution](../src/production/pipe_distribution.cpp)

The flow scale is a common multiple of the recovered denominators of the per-second entity rates, starting with the belt period in seconds. The allocator rounds the scaled rates to integers and rejects a common denominator above $10^7$. The regional model uses a separate fixed-point scale. [Integer scaling and rounding](#integer-scaling-and-rounding)

For each piped material, the topology builder splits consumer demands into requests bounded by lane capacity. With request remainder $d$ and source remainder $s$, an assignment transfers $\min(d,s)$ and subtracts it from both. The normal pass consumes producer capacity in order. The compact pass sorts requests by descending rate and uses the smallest source that can satisfy a request in full, or the largest remaining source when no single source suffices. Convergers combine partial supplies, splitters fan out shared supplies, and flow controls set dedicated feed rates where required. The stream allocator then enforces the resulting topology. [Pipe topology implementation](../src/production/pipe_distribution.cpp)

### Placement

| Mode | Search and layout preference |
| --- | --- |
| `row-expansion` | Pack dependency levels as shelves, starting at the maximum of total unloader frontage and widest block. Increase depth before widening, and try unused compatible ports when needed. Rank feasible layouts by frontage, area, then belt length. This is the Valley IV default. |
| `cp-sat` | Search over integer positions and legal quarter-turns with non-overlap, port clearance, attachment, and applicable site and climate constraints. |
| `cp-sat-grouped` | Try CP-SAT with dependency rows and applicable mixed-material groupings before general placement. This is the Wuling default. |
| `greedy` | Try a bounded series of legal grid poses using port distance, shape, and clearance. Embedded crop modules and Array projectors use CP-SAT placement. |

#### CP-SAT facility placement

For each facility $i$, integer variables $(x_i,y_i)$ give the origin, and a one-hot rotation vector chooses the effective width $w_i$, height $h_i$, and transformed ports. The facility must fit inside the placement grid. Rectangles cannot overlap. Where a search pass requires extra clearance, it also enforces a separation such as $x_i+w_i+g_x\le x_j$ along at least one of the four possible directions. A used port at local coordinate $p$ with outward normal $n$ reserves its approach at $(x_i,y_i)+p+n$, using rotation-adjusted $p$ and $n$. Compatible adjacent pipe ports can dock directly. Fixed installations, Depot Bus attachments, crop templates, and climate coverage further restrict the allowed poses.

Let $W,H$ bound the placed bodies, $D$ be the sum of Manhattan distances between stream approaches, and $J$ count selected direct pipe connections. The standard placement objective is

$$
\min\ \alpha(W+H)+\beta\max(W,H)+\gamma(D-2J).
$$

The weights $(\alpha,\gamma)$ are $(100,5)$ for general placement, $(100,25)$ for grouped rows, and $(10,20)$ for grouped columns. The longest-side weight $\beta$ is 30 for anchored candidates and zero for movable ones. The compact probe relaxes spacing and uses a short search for compact poses. The wiring-oriented objective is $D+8D_{\mathrm{metered}}-18J$, where $D_{\mathrm{metered}}$ is the distance of streams from flow-limited pipe sources. Some search passes seek feasibility directly.

The solver routes each selected pose and checks pylon coverage. When routing fails, it can exclude that pose, increase clearance, or pin unaffected facilities and reoptimize the conflicting connections. Eligible movable refinement passes extend the bounds to used port approaches and can minimize $WH$ subject to the incumbent routed area, with $W+H$ as the secondary term. The acceptance and ranking of complete layouts use the routed footprint. [CP-SAT placement](../src/blueprint/placement/cp_sat.cpp)

#### Row expansion

Treat facilities as vertices and streams as directed edges. Contract each seed feedback module into one block. A topological sweep computes earliest levels $\ell(v)=\max_{u\to v}(\ell(u)+1)$, with $\ell(v)=0$ at sources. A backward sweep from the output determines latest levels, allowing blocks to move closer to their consumers while preserving precedence. The placer packs blocks on shelves at their assigned levels and groups unloaders along the depot edge.

For a fixed shelf order, the next shelf starts at $d_{i+1}=d_i+h_i+g_i$, with shelf height $h_i$ and gap $g_i$. The cut test rejects a pose when the number of belts that must cross between two grid rows exceeds the number of open vertical tracks at that cut. If routing fails, the search can try compatible unused ports or expand a gap. It scores gap $i$ by the peak overlap of the horizontal projections of conflicting belts, plus their endpoint demand next to the gap, minus $g_i$. Feasible layouts are ranked lexicographically by $(W,WH,L)$ for belt tile count $L$. [Row expansion implementation](../src/blueprint/placement/row_expansion.cpp) · [Layered layout](https://emden.github.io/_pages/Documentation/TSE93.pdf) · [Congestion-aware spreading](https://web.eecs.umich.edu/~imarkov/pubs/conf/iccad09-crisp.pdf)

#### Greedy placement

At each step, prioritize fixed facilities, then facilities with restricted poses such as bus attachments, then facilities with more connections to already placed neighbors. For each legal pose of the selected facility, let $W,H$ be the updated bounds and $D$ its distance to already placed port approaches, including directional penalties. The score before deterministic tie-breaking is proportional to

$$
w_D D + w_B\left(W+H+\lfloor WH/8\rfloor\right)+\max(W,H).
$$

The lowest scoring legal pose is kept for that step. Restarts change the score weights, clearance, and tie-breaking. The shared router and pylon solver check each complete placement. [Greedy placement implementation](../src/blueprint/placement/greedy.cpp)

### Routing, coverage, and compaction

Route each stream with A* on a graph of states $(x,y,\lambda,d)$ for tile, elevation, and incoming direction. Legal moves depend on the stream's phase, port directions, footprints, and bridge geometry. The A* priority is $g(s)+h(s)$, where $g(s)$ is accumulated cost and $h(s)=10(|x-x_t|+|y-y_t|)$. Each move advances one tile and costs at least 10. Bridge steps, ground turns, existing occupancy, and congestion history add to the cost.

The first pass routes all streams with soft occupancy penalties. For each subsequent pass, find illegal overlaps, increase history at contested cells, remove the conflicting paths, and reroute those streams. The occupancy multiplier starts at $p_0=1$ and grows by $p_{k+1}=\min(25,1.3p_k)$. A bounded repair search can try combinations of alternate paths for remaining conflicts. The router returns valid paths or a conflict set for placement to act on. In Wuling, shared Depot Bus tiles reserve the ground while allowing overhead pipes. [Router implementation](../src/blueprint/conveyor_router.cpp) · [PathFinder](https://janders.eecg.utoronto.ca/1387_2015/readings/pathfinder.pdf)

Pylon coverage uses a CP-SAT set-cover model with non-overlap constraints. For each machine $m$ that still needs local coverage, let $P_m$ be the legal pylon poses whose supply rectangle intersects its footprint. Let $T_p$ be the footprint of pose $p$. The binary selections $z_p$ satisfy $\sum_{p\in P_m} z_p \ge 1$ for each such machine and $\sum_{p:\, t\in T_p}z_p\le1$ for each tile $t$. If $M$ machines need coverage, the objective minimizes $\sum_p (M+1+e_p)z_p$, where $e_p=1$ when the pose expands the layout bounds. The regional power budget separately accounts for electrical generation and draw. [Power coverage](../src/blueprint/power_coverage.cpp)

Compaction is a local search over individual row or column deletions. It protects lines containing facilities, port approaches, bridge clearance, or fixed crop geometry. Deleting line $k$ removes its route tiles and maps each coordinate $u>k$ to $u-1$ on that axis. In the first pass, belts can only cross the deleted line on a straight segment perpendicular to it. An optional repair pass holds unaffected routes fixed and tries routing up to three affected belts again. Each step keeps the best legal deletion under the lexicographic score $(WH,L,W+H)$ and stops when no eligible deletion improves it. `--compact-seconds` gives eligible searches more time to improve feasible layouts. Anchored candidates keep their verified positions. A time limit or exhausted search can leave feasible geometry undiscovered. [Layout compaction](../src/blueprint/blueprint_compactor.cpp)

## Regional selection and packing

Let $n_{ba}$ be the number of copies of blueprint candidate $b$ in area $a$, $N_b=\sum_a n_{ba}$ its total copies, $q_b$ its modeled output rate in units/minute, and $R_b$ its full-speed rate per copy. The capacity constraint is $q_b\le R_bN_b$. For candidates whose output is outside the crop and intermediate Depot balances, the model also requires $R_bN_b-q_b<R_b$ to exclude an idle copy. An installed factory can be assigned a rate below its blueprint's full-speed capacity.

If $v_b$ is unit sale value and fuel type $f$ has unit value $v_f$, burn duration $d_f$ seconds, and $k_f$ active batteries, the regional objective is net sale value per minute.

$$
\max \left(\sum_b v_b q_b - \sum_f v_f \frac{60}{d_f}k_f\right).
$$

Rates and counts are integer decisions. Fuel production aggregated by item must cover $60k_f/d_f$ per minute. Internal suppliers and rebuilding deliveries carry zero sale value. The objective uses prices before outpost cash limits and liaison bonuses. [Regional model implementation](../src/regional/solver.cpp)

In the constraints below, $G_b$ is gross output charged to a candidate, equal to $R_bN_b$ for intermediate suppliers and $q_b$ for other candidates. Let $Q_i$ be the sum of modeled non-rebuilding output for item $i$, and $S$ the per-item inventory capacity.

| Constraint | What is enforced |
| --- | --- |
| Regional inputs | For solid input $i$, $\sum_b m_{bi}G_b\le U_i$, with per-unit use $m_{bi}$ and regional supply $U_i$. |
| Local inputs | For finite area input $i$, $\sum_b \ell_{bi}n_{ba}\le U_{ai}$, with full-speed local demand $\ell_{bi}$ per copy and supply $U_{ai}$. The Wuling reference dataset budgets Inergen, Xiragen, and Precipitation Acid and treats upstream water as unlimited. |
| Power | $P_{\rm fixed}+\sum_b P_b N_b\le P_{\rm base}+\sum_f P_f k_f$, with draw $P_b$ per factory and generation $P_f$ per active battery. |
| Storage and fuel | Primary output satisfies $0\le Q_i-B_i\le S/2880$, where $B_i=60 k_f/d_f$ for a fuel item or zero otherwise. The inventory horizon is 48 hours, or 2,880 minutes. Retained coproducts and Depot surplus are also bounded. |
| Infrastructure | For facility type $j$ with cap $L_j$, $F^{\rm fixed}_j+\sum_b F_{bj}N_b\le L_j$, where $F_{bj}$ is its count per copy. Area Depot caps apply the equivalent inequality to $n_{ba}$ and count each shared bus piece once. |
| Rebuilding | The sum of $q_b$ over rebuilding candidates delivering the same item equals the configured demand for that item. |

### Integer scaling and rounding

The regional model uses a factor of $10^6$ for fractional rate coefficients. It generally rounds usage and seconds per unit up, and resource limits down, with a small tolerance for floating-point noise in several conversions. For example, an area limit is encoded as $\sum_b \lceil 10^6\ell_{bi}-10^{-7}\rceil n_{ba}\le \lfloor10^6 U_{ai}+10^{-7}\rfloor$. The crop balance rounds supplier capacity down and demand up. The separate intermediate Depot balance rounds full-speed output and demand to the nearest scaled integer.

The objective uses $1000\operatorname{lcm}_f(d_f)$ as its multiplier so that three-decimal unit prices and fuel burn durations in integer seconds can be represented together. Sale coefficients and the associated fuel deductions are rounded to the nearest integer after scaling. The solver rejects a common duration multiplier above $10^6$. [Regional scaling implementation](../src/regional/solver.cpp)

### Depot supply

Consumers reserve crops and Depot intermediates at their full blueprint input rates. Let $D_i=\sum_b d_{bi}N_b$ be Depot demand for item $i$, $A_i$ be its installed supplier capacity, and $C_i$ its compatible coproduct output. The crop balance enforces $0\le A_i-D_i-Q_i<\max_{b\text{ supplying }i}R_b$. For intermediate items, $Q_i\le A_i+C_i-D_i\le S/2880$. The two balances account for production already committed to consumers before assigning output to sale or storage.

Standalone crop suppliers are the default. `--embedded-plants` keeps the loops in consuming factories. Wuling's optional `--depot-components` recursively builds reusable suppliers for eligible solid intermediates. The planner computes recipe depth by starting configured supplies at depth zero and relaxing each reachable recipe output to one plus the maximum depth of its inputs. An intermediate with known depth must rank strictly before its consumer to be cut. When both depths are unknown, the fallback tests whether the intermediate already depends on the consumer through the recipe graph. A required pipe waste loop that returns a solid input stays in the same factory. Liquids and gases remain local to their pipe network. Wuling supplier modules load onto the local Depot Bus while consumers can draw from the shared regional Depot. [Depot dependency selection](../src/production/recipe_graph.cpp)

### Spatial packing

For slot $k$ in area $a$, let $u_{ak}$ indicate activity, and let $s_{akb}$ and $r_{akj}$ select candidate $b$ and quarter-turn $j$. The model imposes $\sum_b s_{akb}=\sum_j r_{akj}=u_{ak}$ and $n_{ba}=\sum_k s_{akb}$. The chosen candidate and rotation determine interval sizes for `NoOverlap2D`. An edge-docked blueprint must fit its Depot segment and place its docking side flush with the area boundary. For example, a top-edge slot with origin $(x,y)$, width $w$, and height $h$ requires $y+h=H_a$ and $l\le x\le x+w-1\le r$ for inclusive segment $[l,r]$.

To reduce equivalent permutations, order slot types nondecreasingly by $4b+j$, using $4|\mathcal B|$ as the inactive sentinel for candidate set $\mathcal B$. Active slots come first. Within each equal active type, order origins by $x$ for turns 0 and 2, or $y$ for turns 1 and 3. This lets the solver choose a consistent labeling of interchangeable slots while retaining every feasible packing.

A fixed source, Depot Bus attachment, or rebuilding port can anchor a candidate at a verified site. In an area with only anchored candidates, $n_{ba}$ is binary and each occupied tile $t$ gives $\sum_{b:\,t\in T_{ba}}n_{ba}\le1$, where $T_{ba}$ consists of facility and routed tiles in area coordinates. Candidate pairs with incompatible climate coverage are excluded. Bounding boxes can overlap when occupied geometry and climate constraints permit. Areas with movable candidates use rectangle packing. For eligible anchored layouts in Depot component mode, the planner can offer up to six compatible sites per original or half-turned orientation, including the primary site.

### Solver results

`--solve-seconds` controls the regional search and defaults to 30 seconds. `OPTIMAL` certifies the best objective over the generated portfolio and configured constraints. `FEASIBLE` reports an incumbent with no optimality proof. `INFEASIBLE` certifies that the modeled constraints cannot all be met. `UNKNOWN` means the search ended without an incumbent or a proof of infeasibility. Additional regional search time can improve selection and packing within the same portfolio.
