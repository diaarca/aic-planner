# Configure Wuling

Wuling uses the shared AKEData catalog. The shipped dataset provides a reference layout for the expanded Wuling City Core and four Sub-PACs. Adjust the geometry and supply rates to match your save.

```sh
./build/bin/aic_planner --list-products data/wuling
./build/bin/aic_planner --validate data/wuling
./build/bin/aic_planner --product cuprium_part --blueprints-only --show-blueprints data/wuling
./build/bin/aic_planner data/wuling
```

The pinned snapshot is `1.7.2@12153128-4`. It contains 12 permanent Wuling sale targets and four activity targets. Use `--list-products` to see the planner names, such as `cuprium_part`, `hetonite_part`, `pyrrolite_part`, and `heavy_xiranite`. The original game IDs, such as `item_copper_cmpt`, also work with `--product`. Select active offers with the same controls as Valley IV. [Catalog maintenance](DATA.md) · [AKEData manifest](https://data.akedata.wiki/manifest.json)

## Reference scenario

The build grids assume Area Expansion II. The reference Depot Bus uses extended trunks and branches in Wuling City, Jingyu Valley, Marker Stone, and Yinglung Pass to supply modular factories across the build area. Old Dam keeps its existing trunk for pipe-heavy factories. The planner uses those fixed bus coordinates and positions conduit outlets inside each factory. It assumes unlimited upstream water and charges each outlet and pipe against its physical throughput. Connect the generated outlets to a supply that can deliver the required rates. [AIC Steward expansions](https://endfield.wiki.gg/wiki/AIC_Steward) · [Old Dam Sub-PAC release](https://endfield.gryphline.com/en-us/news/0740)

| Area | Grid | Depot Bus port / section caps | Shared supply limits per minute |
| --- | --- | --- | --- |
| Wuling City Core | 80 × 80 | 2 / 25 | 60 Inergen |
| Jingyu Valley, Sky King Flats | 50 × 50 | 2 / 12 | 20 Inergen |
| Marker Stone, Cardiac Remediation Station | 50 × 50 | 2 / 12 | 20 Inergen, 60 Precipitation Acid |
| Yinglung Pass, Xiranflow Cloudseeder Station | 50 × 50 | 2 / 12 | 60 Inergen, 150 Xiragen, 60 Precipitation Acid |
| Old Dam | 65 × 65 | 3 / 35 | 20 Xiragen |

The reference caps assume the listed Depot Bus construction upgrades are purchased. Set the caps to match your AIC Steward screen, since bus upgrades and grid expansion are acquired separately. [AIC Steward upgrade tables](https://endfield.wiki.gg/wiki/AIC_Steward)

- Marker Stone and Yinglung Pass each have a Precipitation Acid pump. Yinglung Pass combines two local Inergen extractors and receives Xiragen from the North Wuling Exclusion Zone at 100/min and Snowy Forest at 50/min. Each upstream Xiragen feed is allocated once. Old Dam uses a separate vent east of the dam. [Factory builder’s pump and vent setup](https://endfieldhub.org/guides/endgame-blueprints-part-11) · [Both Yinglung Xiragen feeds](https://endfieldhub.org/guides/restore-factory-after-chubby-lung-attacks) · [Old Dam pumps and vent](https://endfieldhub.org/guides/exclusion-zone-rebuilding-south-blueprint)
- Yinglung's separate North Wuling Inergen outlet budgets 20/min from two sites at 10/min each. This uses the low-purity rate as a conservative reference. [North Wuling vent locations](https://www.youtube.com/watch?v=nf1Yvehfo3s&t=105s) · [Gas extraction rates](https://endfield.wiki.gg/wiki/Item/Natural_Resources)
- The regional Depot budget uses **540 Originium Ore, 120 Ferrium Ore, and 470 Cuprium Ore per minute**. It combines the earlier build’s 420 Cuprium Ore/min with a 50/min allowance for Old Dam’s one high-purity and three low-purity mining spots. Old Dam counts a separate pump for the four Hydro Mining Rigs. The 16-Forge cap assumes Forge Expansion V. [Builder’s ore rates](https://www.reddit.com/r/ArknightsEndfield/comments/1v5as81/updated_w_asia_blueprints_wuling_yinglung_only/) · [Old Dam mineral bed](https://endfieldhub.org/guides/exclusion-zone-rebuilding-south-blueprint#step-2-mine-cuprium-in-the-old-dam) · [Mining rates by purity](https://endfield.wiki.gg/wiki/Ore) · [Forge research](https://endfieldtools.dev/aic-tech-tree/forge-of-the-sky)
- Stable and Acrid use **6 gas/min** each and a **13 × 13** coverage square. The catalog disperser footprint is 3 × 3, giving five tiles of extension per side. [Disperser measurements](https://endfield.wiki.gg/wiki/Gas_Dispersing_Unit) · [Acrid environment](https://endfield.wiki.gg/wiki/Stable_ENV)

Array geometry, rebuilding deliveries, and additional infrastructure depend on your save. Configure those inputs as described below.

The reference `base_power` is 200 W. The configured pumps use 140 W, leaving 60 W before factories or thermal generation. A Cuprium Part factory needs 80 W, so a Cuprium-only regional run needs additional fixed power to place one.

## Enter regional values in `data/wuling/region.json`

| Key | What to enter | Where to find it |
| --- | --- | --- |
| `base_power` | Integer grid power already available before adding the generated factories. Use zero if the model should start with no available power. | Read available fixed generation from the PAC power panel. Account for fixed generation and loads exactly once. Enter fixed facility loads under the relevant area's `facilities`. |
| `storage` | Positive per-item Depot storage capacity, in units. | Check the Depot stack or regional storage limit. The planner uses its existing 48-hour inventory horizon. |
| `resources` | One entry per solid item that reaches the Wuling Depot independently of the generated factories. Each entry has `item` and a sustainable `limit` in units/min. | Read extraction rates or measured unloading rates. Include net recurring imports only if you can sustain the stated rate. Common inputs include `cuprium_ore`, `item_carbon_mtl`, `ferrium_ore`, and `originium_ore`. |
| `facility_limits` | Optional regional placement limits by facility name. Set zero for a locked facility you want the regional optimizer to exclude. | Read the current placement cap from AIC technology or the build menu. The catalog provides the base Forge of the Sky limit. Override `xiranite_oven_1` when research increases it. |
| `settlement_levels` | Optional map of outpost ID to actual level. Level zero locks an outpost. | Read the stock redistribution terminals. The default uses each permanent outpost's highest catalog level. |
| `enabled_facilities`, `enabled_recipes` | Optional allowlists of upstream IDs for the unlocked facilities and formulas to consider. | Use your Wuling AIC plan and the shared catalog. |
| `rebuilding_orders` | Optional map from planner item name to required delivery rate in whole units/min. | Read the phase's accepted supplies and choose the delivery rate for your planned production. Configure a Rebuilding Supply Port in an eligible area as well. |

If you are configuring an area that requires manually connected pylons, provide an operating power connection in the game. The planner checks pylon coverage and the regional power budget. [In-game factory tutorials](https://endfieldtools.dev/guides/tutorials/factory)

## Enter local geometry in `data/wuling/areas.json`

Add one object per Core AIC Area you plan to use. The file is a JSON array. Count the buildable grid tiles for `pac_width` and `pac_height`; give the area a unique name in `area`. Use the area's southwest tile as `(0, 0)`. Increasing `x` moves east and increasing `y` moves north. For each facility, enter the southwest corner of its rotated footprint. Rotation is clockwise in quarter turns from the orientation in the catalog. The catalog's port locations and directions define the reference orientation.

| Key | What to enter | Where to find it |
| --- | --- | --- |
| `depot_bus` | Placement of each Depot Bus Port (`log_hongs_bus_source`) and Section (`log_hongs_bus`). Each entry uses `facility`, `x`, `y`, and `rotation`. | Place or preview a bus in-game. Record the grid coordinates of connected pieces and leave room on exposed sides for loaders and unloaders. Bus pieces occupy ground tiles. Liquid and gas pipes can run overhead. |
| `depot_limits` | Optional object mapping `log_hongs_bus_source`, `log_hongs_bus`, `loader_1`, or `unloader` to nonnegative whole counts. Omitted entries use the existing placement rules. | Read the area's unlocked counts. The caps apply to fixed installations and any copies the regional solver adds. |
| `output_to_depot_bus` | Optional boolean. Set to `true` to use a Depot Loader as the final output of each sale factory. The default uses a Protocol Stash. | Leave one more unoccupied attachment position on the connected bus for each factory using a Depot Loader. |
| `allow_pipe_over_belt` | Optional boolean. Set to `true` to allow perpendicular crossings where a straight elevated pipe can pass over a straight belt. It defaults to `false`. | Confirm the crossing is buildable in the area. Pipe supports and machine ports need clear tiles. |
| `movable_conduit_outlets` | The reference dataset enables this option in every area. The planner positions conduit outlets and assumes unlimited upstream water. | Omit the option or set it to `false` for a dataset with fixed extractor footprints and finite water. |
| `sources` | One entry per upstream supply. Enter `item`, `facility`, and a sustainable `limit` in units/min. In fixed mode, also enter `x`, `y`, and `rotation`. | Use exact catalog IDs such as `item_liquid_acid`, `item_gas_inert`, and `item_gas_xiranite`. The loader checks the rate against the supplying facility's capacity. |
| `climates` | One entry per climate you want to use. Enter the recipe's `environment` number, the matching `gas` item ID, the disperser's `rate` in whole units/min, and coverage extensions `range_x`, `range_y` in tiles beyond each side of its footprint. | Read `environment` in the catalog recipe. Confirm the gas, its required rate, and the field size in the in-game Dispersing Unit or factory simulation. Stable uses Inergen. An Acrid recipe requires its own compatible feed and coverage. |
| `array_fields` | A map keyed by `L`, `T`, or `E`. Enter the `belt_rotation` from eastbound, the sustainable `cycle_seconds` per conversion, and `projectors` with `mode`, `dx`, `dy`, `rotation`, and Xiragen `feed` in whole units/min. Offsets are from the conversion belt tile to the southwest corner of the forge. An E field requires both matching L and T projections. | In the Array AIC mode, place and activate a Forge of Luminance. Read the covered grid tiles, check the intended overlapping fields, and measure sustained conversion with the planned belt direction and feed. Use a conservative cycle time for chance-based conversions. |
| `rebuilding_port` | The port's `x`, `y`, and `rotation` if this area accepts configured rebuilding deliveries. | Place the Rebuilding Supply Port in an eligible area and check that the project accepts the requested item. |
| `facilities`, `power_pylon` | Optional fixed infrastructure counts by facility name and a pylon ID for generated coverage. The Wuling default is `power_diffuser_2`, shown as `XP` for Xiranite Pylon. | Read the existing installations and unlocked pylon type in-game. |

In movable mode, entries in `sources` supply budgets and their coordinates are optional. The regional optimizer sums the full-speed demand of all selected factories against each area's budget. Every generated outlet still has its own throughput limit. Omit water from the sources list in this mode. For an external connection, use `udpipe_unloader_1` or `udpipe_unloader_2` as the supplying facility and enter a region-wide unique `conduit_connection` name. Divide the sustainable rate if several connections draw from the same upstream production.

The repository includes a [synthetic fixture](../tests/fixtures/wuling/areas.json) that illustrates the file structure. Its dimensions, source coordinates, climate range, and projector geometry are test values. [In-game factory tutorials](https://endfieldtools.dev/guides/tutorials/factory) · [Wuling simulation dialogue](https://endfieldtools.dev/story/factory-simulation-wuling/)

## Read the resulting plans

Wuling defaults to `cp-sat-grouped`. The placement options include `cp-sat` and the experimental `greedy` mode. [Blueprint placement options](../README.md#build-and-run)

An area-bound blueprint reports its absolute origin. Add that origin to each local tile position in the map. Nearby Depot Bus Ports (`DP`) and Sections (`DB`) appear as shared area facilities. A colored route on the Depot Bus background is a liquid or gas pipe above it. This overlap is available independently of `allow_pipe_over_belt`, which controls pipe crossings over belts. The reported factory bounding box covers the factory and its routes. Shared bus pieces can extend the preview beyond that box.

With `--show-blueprints`, the regional area map draws the entire configured Depot Bus once per area, including areas with no selected factories. Regional placement reserves those ground tiles for the bus and allows anchored pipes to cross overhead.

`--validate` rejects a configured bus that is already over a cap. The regional solve enforces the caps on installed and generated facilities together. It reports each configured cap under **Depot Facility Limits**, including areas where it places no factories. Enter bus pieces in `depot_bus` and use the `facilities` counts for additional infrastructure.

The facility legend gives the flow settings for activation feeds and the mode of array projectors. A regional model can choose only candidates built for the relevant area. Factories that rely on a specific source or bus location reserve their footprint at that location. A blueprint can send surplus solid coproducts to the Depot through dedicated loaders. The regional plan counts those outputs against the same 48-hour storage limit. Rebuilding deliveries have a separate configured demand and do not earn stock bills.

When a balanced production network matches a previously routed layout, the planner tries to fit it to the area's Depot Bus and any fixed installations. Movable outlets travel with the layout. The planner searches a new layout when the required geometry does not fit. For each sale product and area, it also tries up to two extra recipe plans that change external inputs, net output, or coproducts. All routed options enter the regional solve.

`--validate` checks material balances, including required Depot suppliers in eligible areas. Use `--blueprints-only` to require at least one routed candidate per requested target and required supplier across the configured areas. A product can balance in one area even if another area lacks a source or Array configuration. Wood has no manufacturing recipe in the catalog. For plans that consume it, configure the sustainable rate that actually reaches the Depot. Increase `--placement-seconds` for a difficult blueprint. EnKAD export covers compatible solid Valley IV layouts.

Hetonite and Pyrrolite assembly can pull solid intermediates from the Depot. When an assembly blueprint uses that route, the planner also generates its missing supplier blueprints. The regional optimizer reserves enough output to feed each installed assembly at full speed and counts the suppliers' ore, power, and space. The Depot Intermediate Supply report shows the resulting material flows.

### Depot component factories

Use `--depot-components` to try a more modular portfolio.

```sh
./build/bin/aic_planner --depot-components --blueprint-algorithm greedy \
  --product lc_wuling_battery --show-blueprints data/wuling
```

The planner splits the recipe graph at solid intermediate inputs and recursively builds shared suppliers for the materials the routed factories actually use. Liquids and gases stay on local pipes. The planner only cuts dependencies that can be ordered without a Depot cycle. When producing an item requires a gas or liquid coproduct loop that returns a solid input, the planner keeps both stages together. The crop flags still control how seed loops are placed. Each component outputs through a Depot Loader, and the regional solver reserves enough copies to supply all installed consumers at their blueprint rates.

Each area gets up to six compatible sites for each of the original and half-turned orientations of a routed layout. A half-turn can use the opposite side of a bus when the facilities and routes fit. All alternatives preserve fixed sources. The solver checks every chosen site's overlap with other factories. This uses spare Depot frontage but adds loader and unloader footprints and can require more machines or spare inventory capacity than an integrated chain. The regional report compares used frontage with the number of attachment tiles on the configured bus. Nearby obstacles and factory geometry can reduce how much of that frontage a specific blueprint can use.

By default, crop-consuming factories unload plants from the shared Depot. Standalone crop loops use a Depot Loader, and hydroponic loops route water through a physical pipe. Use `--embedded-plants` to put the loops directly in the consuming blueprints. The regional plan reports the standalone loops under Depot Plant Supply.

The model uses rectangular build areas and configured bus placements. It treats extractors and conduit outlets as local entry points and places each fixed candidate at most once. Current coverage includes pipe splitters, convergers, bridges, waste treatment, and flow controls. Depot Bus trunks and upstream conduit connections are supplied by the player. Bipolar projector optimization and chance-based byproducts are outside the current routing model. Array throughput uses the cycle time you provide. The regional objective uses eligible sale prices before outpost cash limits and liaison bonuses.

Pipe Control Ports can attach directly to facing facility ports without a separate pipe tile. [Version 1.7 update notes](https://endfield.gryphline.com/en-us/news/0740)
