# Regional optimization model

[`src/regional/solver.cpp`](src/regional/solver.cpp) uses CP-SAT to optimize over the [routed blueprint portfolio](NEW_BLUEPRINT_MODEL.md). It chooses production rates, active batteries, factory copies, and factory placement. The solver operates on one region at a time.

## Variables and objective

| Symbol | Meaning |
| --- | --- |
| $b$, $a$, $f$ | Blueprint candidate, area, and battery type |
| $n_{ba}$ | Copies of candidate $b$ installed in area $a$ |
| $q_b$ | Modeled production rate in units/minute, after allocation to Depot intermediate consumers where applicable |
| $R_b$ | Full-speed output per minute of one copy |
| $v_b$, $v_f$ | Sale value per unit of the candidate's product and of fuel item $f$ |
| $k_f$, $d_f$ | Number of active batteries and burn duration in seconds |

The objective is net sale value per minute. Eligible prices are applied before outpost cash limits and liaison bonuses. Internal suppliers and rebuilding deliveries have zero sale value.

$$
\max \sum_b v_b q_b - \sum_f v_f \frac{60}{d_f} k_f
$$

Production rates and factory counts are integers. Each candidate is limited by $q_b \le R_b\sum_a n_{ba}$. Ordinary sale candidates also have an upper bound on idle capacity to avoid installing an unnecessary copy. An installed factory can be assigned a rate below its blueprint's full-speed capacity. Fuel production aggregated by item must cover $60k_f/d_f$ burned per minute.

## Resources, power, and inventory

- **Solids.** For each region-wide resource $i$, aggregate consumption across candidates must fit its recurring supply limit. The solver uses gross output for intermediate suppliers so it charges resources for production even when it goes to an internal consumer.
- **Power.** Installed factories and fixed infrastructure draw power. The total must fit base power plus the sum of output from active batteries. Local pylon coverage is already checked during blueprint generation.
- **Inventory.** Retained production for each item must fit its storage capacity over 48 hours. This includes relevant coproducts. Fuel burned for grid power is deducted before applying the inventory bound.
- **Facility limits and rebuilding.** A configured regional facility cap includes fixed infrastructure and generated copies. Each configured per-area Depot cap applies to fixed and generated facilities of that type within the area. A shared bus piece counts once regardless of how many factories use it. Rebuilding deliveries meet a separate required rate and use eligible delivery ports.

Candidates for the same sale item can differ by area and recipe. Market values, storage, and fuel balances use item totals. Resource costs, local eligibility, footprint, and power are candidate-specific. Consumption coefficients and cycle times use conservative fixed-point scaling at one million. Prices retain up to three decimal places.

## Depot transfers

Every installed consumer reserves crop and solid intermediate inputs at its full blueprint rate. For crop $c$, a candidate with demand $d_{bc}$ in units/minute contributes $d_{bc}\sum_a n_{ba}$ to the regional Depot demand. Eligible crop suppliers contribute their full capacity per installed copy, less any crop output earmarked for sale. The remaining surplus must be nonnegative and below the largest eligible crop supplier's per-copy output.

Solid intermediate suppliers reserve their full output per installed copy. Regional Depot production and eligible coproducts must cover the installed consumers' demand before remaining output can be sold or stored. Suppliers and consumers can occupy different areas in the same region. Each still needs compatible geometry, material inputs, and power.

## Spatial packing

Each active slot selects exactly one eligible candidate and one quarter-turn orientation. Let $s_{akb}$ equal one when slot $k$ in area $a$ selects candidate $b$. Counts satisfy $n_{ba}=\sum_k s_{akb}$. Slot dimensions follow the selected rotated footprint. Slot counts are bounded using the smallest candidate footprints and available frontage, with room for eligible fixed candidates. Depot-free candidates can use areas with no static Depot edge.

Movable footprints use optional horizontal and vertical intervals in `NoOverlap2D`. For a static Depot connection, the blueprint's docking side must be flush to the corresponding area boundary after rotation. Its projected footprint must fit the configured segment's inclusive endpoints. The model also bounds aggregate area and Depot edge use. Slot ordering reduces symmetry among interchangeable copies.

Wuling candidates can have a fixed origin imposed by their sources, Depot Bus, or Rebuilding Supply Port. A fixed candidate can be installed once in its verified position and orientation. When all eligible layouts in an area are anchored, shared occupied tiles are constrained directly and bounding boxes may overlap if their facilities and routes remain disjoint. With movable layouts present the model uses rectangle packing. It excludes pairs with incompatible climate coverage. Per-site pipe capacities are validated upstream. When separate outlets use the same external feed, their configured rates must divide its sustainable supply.

## Results and time limit

`--solve-seconds` defaults to 30 seconds for the regional search. `FEASIBLE` reports an incumbent and objective bound. `OPTIMAL` proves the best objective over the routed candidates and configured constraints. More regional solve time can improve selection and packing within that portfolio. Recipe variants and factory geometry are generated in the earlier stage.
