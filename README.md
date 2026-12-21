# AIC Planner

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

Generate factory blueprints and optimize regional production for the Automated Industry Complex in **Arknights: Endfield**.

The C++17 planner uses OR-Tools for material planning, power coverage, regional optimization, and CP-SAT facility placement. It also offers heuristic placement and uses a grid router for belts and pipes. Game data is imported separately, so planning works offline.

## Blueprint examples

These compact examples were generated with CP-SAT from the self-contained [`data/test`](data/test) fixture. Each map shows one factory blueprint. The regional solver then chooses how many copies to build and where to place them. Exact placements can vary between runs.

**Ferrium Part — 6×10 tiles, 30 parts/minute**

Ferrium Ore passes through a refining unit (`R1`), then a fitting unit (`F1`), before the finished parts enter the protocol stash (`PS`). The unloader at the top connects to the depot boundary.

<img src="docs/images/ferrium_part.png" alt="Ferrium Part factory blueprint with colored refining and fitting units, a protocol stash, and item-colored conveyors" width="446">

Facility backgrounds identify machine types. Conveyor lines connect the facilities; their colors and the active port arrows identify transported items.

```sh
./build/bin/aic_planner --blueprint-algorithm cp-sat \
  --product ferrium_part --blueprints-only --show-blueprints data/test
```

<details>
<summary>SC Valley Battery — a compact multi-input factory (17×13 tiles, 6 batteries/minute)</summary>

This example combines Ferrium Part and Originium Powder production in a packaging unit (`PK`). It includes two refining units (`R1–R2`), two fitting units (`F1–F2`), three shredding units (`S1–S3`), and a protocol stash (`PS`).

<img src="docs/images/sc_valley_battery.png" alt="SC Valley Battery factory blueprint with colored refining, fitting, shredding and packaging units, plus item-colored conveyors" width="668">

```sh
./build/bin/aic_planner --blueprint-algorithm cp-sat \
  --product sc_valley_battery --blueprints-only --show-blueprints data/test
```

</details>

These PNG previews are terminal captures. To refresh them, run the commands above and replace the corresponding PNG files in `docs/images/`.

## Install with Nix

The Nix package builds and installs the planner together with its runtime dependencies and offline datasets. It is available on macOS and Linux. Nix must be installed; the flake commands below require the `nix-command` and `flakes` features enabled.

From a checkout:

```sh
nix build
./result/bin/aic_planner --validate ./result/share/aic-planner/data/valley_iv
nix run . -- --help
```

`nix build` creates a `result` link to the installed package. The datasets are under `result/share/aic-planner/data`; the game-data attribution is installed alongside the code license under `result/share/doc/aic-planner`.

Run directly from GitHub or install the command in your user profile:

```sh
nix run github:diaarca/aic-planner -- --help
nix profile install github:diaarca/aic-planner
# With a local or custom dataset:
aic_planner data/valley_iv
```

The GitHub commands use `main`; append `/COMMIT_SHA` to pin a specific revision. For profile upgrades, use `nix profile list` to find the installed entry, then `nix profile upgrade NAME`.

For Home Manager, add this repository as a flake input and include `inputs.aic-planner.packages.${pkgs.system}.default` in `home.packages`. The exported `overlays.default` also exposes `pkgs.aic_planner`.

Without flakes, `default.nix` accepts a `pkgs` argument and exposes `aic_planner`, `default`, and `overlay`. With a configured `<nixpkgs>` search path:

```sh
nix-build -A aic_planner
nix-env -f . -iA aic_planner
```

The legacy entry point uses the caller's Nixpkgs; the flake pins its dependencies in `flake.lock`. `nix flake check` builds the package and runs its offline regression suite. For contributing, use the development shell below, which shares the package's dependencies and adds build helpers.

## Build and run

```sh
nix develop
configure
build
./build/bin/aic_planner --validate data/test
./build/bin/aic_planner data/test
check
```

The terminal project targets macOS and Linux. `check` configures, builds, and runs the offline regression suite.

A normal run reports blueprint generation progress and displays the regional plan. Combine these options to inspect the stages of a run.

- `--show-recipe-graph` prints the selected recipes, their inputs and outputs per cycle, and the planned supply and production rates.
- `--show-production-network` prints the individual facilities and the material flows between their ports before placement.
- `--show-blueprints` prints each successfully routed factory map as it becomes available and includes packed area maps in the regional plan.

Use `--blueprints-only` to require successful generation for every requested target and skip regional optimization. Combine it with `--show-blueprints` to inspect the factory maps. The `--plant-loop` and `--seed-loop` commands skip regional optimization automatically. Progress and diagnostics go to stderr. Plans and requested views go to stdout. Select diagnostic detail with `--log-level error|warning|info|debug`.

### Require minimum production

Use `--min-production NAME=RATE` to require a sellable product's net output in positive whole units per minute. Repeat the flag for different products. Get their names with `--list-products`.

```sh
./build/bin/aic_planner --min-production ferrium_part=10 \
  --min-production sc_valley_battery=6 data/test
./build/bin/aic_planner --min-production heavy_xiranite=12 data/wuling
```

The regional solver enforces all minimums together while maximizing net sale value with the available materials, power, and space. The requested products remain eligible for sale and can exceed their minimums. Rates add up across factory variants and areas. The minimum applies to output available after Depot consumption and fuel burn. Use this flag in a full regional run, with `--product` and `--blueprints-only` omitted.

`OPTIMAL` and `FEASIBLE` both confirm that the minimums were met. `INFEASIBLE` means the generated blueprints and regional constraints cannot satisfy all targets. `UNKNOWN` means the search ended without a feasible plan or a proof of infeasibility. Both failure statuses return a nonzero exit code. [Regional solver results](docs/MODELS.md#solver-results)

### Inspect performance and choose algorithms

Use `--profile` to report elapsed time in seconds for dataset extraction, recipe graph generation, production network generation, blueprint generation, and global regional optimization. The report is logged at info level. It sums work across products, areas, and retries and marks stages that were skipped. Total runtime also includes terminal views, exports, and other work outside the five stages.

The blueprint breakdown separates CP-SAT model construction and updates, facility placement, candidate routing, power coverage, compaction, routing during compaction, layout assembly, and cache work. Placement, routing, and compaction report the algorithms used, including any ungrouped CP-SAT fallback. The indented rows add up to the blueprint generation total before rounding. Layout assembly covers building and finalizing the blueprint data.

```sh
./build/bin/aic_planner --profile data/wuling
```

For function-level profiling, build with debug symbols (`configure -DCMAKE_BUILD_TYPE=RelWithDebInfo` and `build`) and record a run with Samply. [Samply documentation](https://github.com/mstange/samply#readme)

```sh
nix shell nixpkgs#samply -c samply record ./build/bin/aic_planner data/wuling
```

`--validate` checks inputs and material balances without running placement. Invalid datasets and unsupported explicitly selected recipe chains fail validation. With automatic recipes, unsupported targets are reported and counted. Ordinary planning skips unsupported targets and fails if no blueprint can be generated or the regional solve fails.

The dataset determines the defaults. Each setting can be overridden independently.

| Setting | Valley IV | Wuling |
| --- | --- | --- |
| `--blueprint-algorithm` | `row-expansion` | `greedy` |
| `--routing-algorithm` | `pathfinder` | `hybrid` |
| `--compaction-algorithm` | `line-deletion` | `constraint-graph` |
| Depot component factories | Disabled | `--depot-components` |

Both regions default to standalone crop loops that supply factories through the regional Depot.

- `--blueprint-algorithm row-expansion` packs dependency levels with minimal spacing and adds vertical room for belts and pylons before widening. It can retry unused ports and use routing conflicts to choose which gaps to expand.
- `--blueprint-algorithm cp-sat` uses general CP-SAT placement. `--blueprint-algorithm cp-sat-grouped` also tries grouping facilities by dependency level before general placement.
- `--blueprint-algorithm greedy` tries a bounded series of grid placements using port distance, footprint, and clearance. It supports area-local Depot Bus attachments and flush connections at compatible pipe conditioners. Embedded crop modules and Array projectors use CP-SAT placement. Routing and power coverage are checked for every accepted blueprint.
- `--depot-plants` selects standalone crop supply explicitly. `--embedded-plants` puts plant loops inside the factories that consume them.
- `--depot-components` splits Wuling production into Depot-linked factories for solid intermediates. Each routed component can serve multiple chains, and the regional solver chooses its bus position and number of copies. Use `--no-depot-components` to keep eligible intermediate production inside the consuming factory. [Wuling component factories](docs/MODELS.md#depot-supply)

For area-anchored networks with up to 12 material streams, both CP-SAT modes first try a short search that minimizes facility bounds and Manhattan distances between ports. The search relaxes uniform spacing and grouped orientations. The planner accepts a candidate after routing and power checks and continues with the regular search if the attempt runs out of time or fails those checks. The profiler reports this search as `CP-SAT compact probe`.

Choose routing with `--routing-algorithm pathfinder|hybrid`. The `pathfinder` router uses negotiated A*. The `hybrid` router checks capacity across horizontal and vertical cuts before path search, starts with short straight and few-bend ground routes, and can solve small groups of conflicting routes together with CP-SAT. Both modes use the same port, crossing, and obstacle checks. The profiler counts cut rejections, pattern routes, and joint repair attempts for hybrid runs.

Choose what happens after placement with `--compaction-algorithm`.

- `line-deletion` removes empty rows or columns and shortens straight belts in eligible movable layouts. Set `--compact-seconds` to also give it time to reroute belts around candidate deletions.
- `destroy-repair` repositions small groups of facilities near footprint edges or long routes. It also tries removing a strip from the facility envelope and reinserting every displaced facility. It accepts a smaller routed footprint or, at equal area, fewer transport tiles. Fixed crop modules and Array projectors keep their verified layout.
- `constraint-graph` shifts groups of facilities along one or both axes while preserving separation and holding fixed connections in place. It keeps compatible routes between unmoved facilities when possible, reroutes the others, and checks pylon coverage. Fixed crop modules and Arrays keep their verified layout.
- `none` returns the first routed, powered layout from the selected placer.

Destroy-and-repair and constraint-graph compaction get a fresh `--compact-seconds` budget per newly placed blueprint, with 0.1 seconds by default and a cap on attempts. Cached blueprints can be reused directly. [Placement and compaction models](docs/MODELS.md#network-and-blueprint-feasibility)

```sh
./build/bin/aic_planner --blueprint-algorithm cp-sat-grouped \
  --compaction-algorithm destroy-repair --product cuprium_part \
  --blueprints-only --show-blueprints --profile --compact-seconds 1 data/wuling

./build/bin/aic_planner --product separator_core \
  --blueprints-only --show-blueprints --profile \
  --placement-seconds 3 --compact-seconds 1 data/wuling
```

During a run, products with matching facility geometry and transport connections can share a routed layout. Each product keeps its own recipes, item labels, throughput, and startup stock. In Wuling, equivalent plans with movable conduit outlets share stream allocation across areas. The planner checks area supply and recipe eligibility, then tries to translate or rotate the routed geometry to match the local Depot Bus and any fixed connections. An incompatible site or a different production network can require fresh placement. The regional optimizer compares verified sites and routed recipe alternatives.

Use `--blueprint-size WIDTHxHEIGHT` to set the maximum finished footprint, including routes and pylons. It also bounds the initial search box for movable layouts. Anchored layouts search in area coordinates and check the limit against the finished footprint.

```sh
./build/bin/aic_planner --product hc_valley_battery --blueprints-only \
  --show-blueprints --blueprint-size 62x70 --compact-seconds 1 data/valley_iv
```

### View a blueprint in EnKAD

```sh
./build/bin/aic_planner --plant-loop sandleaf --export-enkad exports data/valley_iv
```

Copy the contents of `exports/sandleaf.json`. Open a new plan, paste onto the factory grid, and click to place the blueprint. For factories with unloaders, place them against a depot bus in the editor. [EnKAD factory editor](https://enkad.enka.network/)

Use `--product NAME --blueprints-only` to export one sale product and any standalone crop blueprints it requires. Omit the target to export all generated blueprints. The exporter includes recipes, configured unloader items, pylons, and directed belts. It supports solid, movable layouts with known EnKAD IDs and searches for ground-only belt routes. Some factories can exhaust that search. The command reports incomplete exports and returns a failure status while retaining successful files.

## Update facilities and recipes

The repository contains a generated [catalog](data/catalog.json) from [AKEData](https://github.com/NagiYume/AKEDatabase). Refresh it after a game update:

```sh
python3 tools/import_catalog.py --latest > changes.json
```

Pin a snapshot for reproducible updates, or regenerate it without network access after downloading it once:

```sh
python3 tools/import_catalog.py --version 1.7.2@12153128-4
python3 tools/import_catalog.py --version 1.7.2@12153128-4 --offline
```

Review the change report and catalog diff before committing. New facilities, recipes, and regional sale offers are discovered automatically. Catalog-backed regions use their imported market to build the complete product objective; no manual product/price list is needed. See [data maintenance](docs/DATA.md) for caching, conversion, compatibility names, and adding supported chains.

## Datasets and supported behavior

Inspect every imported regional sale price without running placement:

```sh
./build/bin/aic_planner --list-products data/valley_iv
```

- `data/test` is a fixed, self-contained regression fixture for SC Valley Battery and Ferrium Part production.
- `data/valley_iv` uses every imported permanent sale product for Valley IV (14 in the checked-in snapshot), with prices and fuel specifications loaded from the shared catalog. Outposts default to maximum permanent unlocks. Area capacities and resource budgets are inherited project settings; infrastructure counts are not populated.
- `data/wuling` includes the expanded Wuling City Core and four Sub-PAC reference layouts, with regional supply budgets. See the [Wuling reference dataset](docs/DATA.md#wuling-reference-dataset) for the source data and how to adapt it to your save.
- `region.json` stores external supplies, base power, inventory capacity, catalog location, and market region ID. `areas.json` stores building areas and depot segments. Catalog-backed markets derive targets, prices, and fuel data automatically. Self-contained test fixtures retain `products.json`, `fuels.json`, and `facilities.json`.

The default Valley IV configuration is tested against all 14 sale targets and their required standalone crop loops. Per-machine flow allocation checks transport capacity and physical ports. Wuling adds area-local extraction, liquid and gas pipelines, co-product treatment, and recipes that require a supplied gaseous environment.

Valley IV blueprints include Electric Pylons to cover facilities marked as requiring power. The planner models a facility as covered when at least one footprint tile lies inside a pylon's 12×12 supply area. Pylons auto-connect in the Core AIC Area. Connect them to the grid where manual power transmission is required.

Valley IV plant production uses a module with two planting units, one seed picker, and an electric pylon. One planter replenishes the picker while the other exports **30 plants/minute** at steady state. The standalone module includes a protocol stash and needs no depot frontage or recurring seed supply.

The CP-SAT layout uses the **15×9** straight module. Row expansion can also rotate the module to **9×15** or use a folded **11×13** variant. The straight feedback loop lists two starter flowers per picker. The folded loop budgets extra flowers to fill its longer return belt. Use `--blueprint-algorithm row-expansion --blueprint-size 11x13 --plant-loop sandleaf` to select the folded layout within those bounds.

A seed-only target uses a picker/planter pair and exports **30 seeds/minute** at steady state. Row expansion can rotate that pair as well.

Each generated production blueprint is sized to run its final production facility at **100% utilization**. Upstream machines can run below capacity when they already supply enough material. The blueprint legend shows each machine’s planned utilization at the stated output. Regional optimization can schedule a factory below that design rate.

```sh
./build/bin/aic_planner --list-seed-loops data/valley_iv
./build/bin/aic_planner --plant-loop sandleaf --show-blueprints data/valley_iv
./build/bin/aic_planner --seed-loop sandleaf_seed --show-blueprints data/valley_iv
./build/bin/aic_planner --product hc_valley_battery --blueprints-only --show-blueprints data/valley_iv
./build/bin/aic_planner --blueprints-only data/valley_iv
```

### Supply plants through the depot

With depot plant supply, the regional solver places enough standalone loops to cover the full-speed demand of every installed consumer. It counts the loops' footprint and power. Valley IV crop loops can occupy areas without depot frontage. Wuling crop loops load into a local Depot Bus and hydroponic crops need a local water connection. The `Depot Plant Supply` report shows loop counts, demand, and capacity across the shared regional Depot.

```sh
./build/bin/aic_planner --product hc_valley_battery data/valley_iv
```

One HC Valley Battery factory needs 50 Sandleaf/min to produce six batteries per minute, so it requires two 30/min Sandleaf loops. `--blueprints-only` generates both blueprint types and reports the consumer's input rate. `--export-enkad` includes the crop-loop files and configures the plants on the consuming unloaders.

Material-balance optimization, facility rounding, placement, and routing generate candidate factory designs. A regional `OPTIMAL` result is scoped to those candidates. Regional optimization defaults to 30 seconds. It reports `FEASIBLE` when it has a plan but has yet to prove optimality, and `UNKNOWN` when search stops without a plan or proof of infeasibility. Increase the search budget with `--solve-seconds 120`. Areas with only fixed-site candidates solve directly over those sites. See the [planner architecture](docs/PLANNER.md) and [mathematical models](docs/MODELS.md) for the solver stages and how to diagnose failures.

## Contributing and license

See [CONTRIBUTING.md](CONTRIBUTING.md) and [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md). Code is MIT licensed. Game data and names belong to their respective rights holders; see [NOTICE](NOTICE) for data attribution.
