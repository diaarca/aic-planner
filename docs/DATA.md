# Planner datasets

## Source and artifacts

The importer reads AKEData's [public data interface](https://github.com/NagiYume/AKEDatabase/blob/main/DATA_API.md). It selects a snapshot through `https://data.akedata.wiki/manifest.json`, follows its `tableCfgPath`, and fetches:

- `FactoryBuildingTable`: dimensions, power, ports, and facility IDs.
- `FactoryMachineCraftTable`: ingredients, outputs, machine IDs, and recipe timing fields.
- `FactoryMachineCraftGroupTable`: crafting-round duration and port/buffer bindings.
- `ItemTable` and `I18nTextTable_EN`: item identity and readable English names.
- `DomainDataTable` and `SettlementBasicDataTable`: regional currencies, all outpost levels, sellable items, prices, event/time conditions, and cash-pool metadata.
- `FactoryItemTable`, `FactoryFuelItemTable`, and `FactoryBatteryItemTable`: item states, transport/region metadata, and fuel specifications.
- Facility specialization tables: mining, power, storage, machine modes, ports, and transport properties. The full source building and recipe records are also retained in each record's `properties` field; per-facility `specializations` and the top-level specialization tables preserve the additional specifications.

`data/catalog.json` is generated. Do not edit it by hand. Schema version 2 contains facilities, recipes, referenced items, regions/outposts, fuel specifications, source URLs, the selected game/hotfix version, and SHA-256 hashes of the original table bytes. Python preserves localization IDs without losing 64-bit integer precision. Full localization tables and descriptions are not copied into the catalog.

`tools/catalog_aliases.json` preserves existing planner names for recognized upstream IDs. New facilities and items use their upstream ID as their planner name. Display names never establish identity. Recipe IDs remain upstream IDs. Alias changes require regenerating the catalog and checking regional references.

## Refresh workflow

```sh
python3 tools/import_catalog.py --latest > changes.json
# Or pin the manifest version ID:
python3 tools/import_catalog.py --version 1.7.2@12153128-4 > changes.json
./build/bin/aic_planner --validate data/valley_iv
./build/bin/aic_planner --validate data/wuling
ctest --test-dir build --output-on-failure
```

The report lists added, removed, and changed facility, recipe, item, region, and fuel IDs, plus imported recipe mechanics that require further solver support. Runtime dependency and stream-allocation checks can identify additional unsupported chains.

Downloads are cached in `.cache/akedata`. Ordinary online updates fetch the manifest but reuse cached tables for the selected version. Use `--refresh` to redownload those tables; use `--offline` with the same `--cache` directory to regenerate from cached inputs. `--output` and `--aliases` accept alternative paths for review or experiments. A fresh cache cannot regenerate offline. The complete output is replaced atomically only after every table parses and conversion succeeds. A failed or interrupted refresh leaves the previous catalog intact; partial valid cache downloads may be retained.

To review an update before replacing the checked-in artifact:

```sh
python3 tools/import_catalog.py --latest --output .cache/catalog-candidate.json > .cache/changes.json
```

For comparisons against the checked-in catalog, use the default output or first copy the current catalog to the candidate path. Change reports compare against the previous contents of the chosen output path.

## Conversion conventions

- Facility footprint is source `range.width × range.depth`; source `height` is vertical height, not grid depth.
- Planner coordinates are `x = source.x`, `y = depth - 1 - source.z`.
- Source yaw 0/90/180/270 corresponds to +z/+x/-z/-x. Input-port direction is reversed to obtain its outward normal, then z is reflected into planner y. Both `fx` and `fy` are stored explicitly; corner ports are never guessed for imported records.
- Recipe seconds are `progressRound × group.msPerRound / 1000`. `totalProgress` is not interpreted as milliseconds. Verified examples include the two-second refinery cycle and ten-second SC Valley Battery cycle.
- Original port indices, elevations, pipe types, buffer groups, bindings, and environmental requirements are retained. Ingredients and outputs include their material phase. The importer also records activation feeds, waste treatment rates, and pipeline junction geometry. The change report flags recipes with mechanics that need explicit solver support or area configuration.
- Only the ports for solid transport are passed to placement when all selected recipes for a machine are solid-only. The complete catalog remains unchanged.

## Regional configuration

A catalog-backed region needs a market ID, not a manual list of products and prices:

```json
{
  "base_power": 200,
  "storage": 80000,
  "resources": [
    {"item": "item_originium_ore", "limit": 560},
    {"item": "item_quartz_sand", "limit": 240},
    {"item": "item_iron_ore", "limit": 1080}
  ],
  "catalog": "../catalog.json",
  "market_region": "domain_1"
}
```

`domain_1` is Valley IV and `domain_2` is Wuling in the checked-in source snapshot. `catalog.regions[].products` lists the complete imported product/price coverage; `outposts[].levels[].offers` preserves the exact prices and eligibility conditions. Valley IV has 14 distinct products. Wuling has 12 permanent products plus four event products.

Permanent outposts default to their highest configured level. Optional `settlement_levels` maps outpost IDs to actual levels, with zero meaning locked. The loader uses only that level's offers. `active_activities` and `active_time_ids` enable conditional offers and default to empty. If multiple eligible outposts buy the same item, the objective uses the highest available price in the region's currency. The catalog retains cash-pool capacity and replenishment. The production objective uses eligible prices before cash limits and liaison bonuses.

Products, sale prices, and battery fuels load directly from the catalog. Use `aic_planner --list-products data/valley_iv` to inspect the full objective input. Outpost `rewardMoneyCount` supplies sale prices. `FactoryItemTable.value` supplies the logistics value.

Facility placement domains and available machine modes filter the eligible recipes. Optional `enabled_facilities` and `enabled_recipes` restrict those candidates by upstream ID. An explicit recipe allowlist retains strict ambiguity checking. The market list retains products whose recipes or inputs are currently unavailable. [Recipe balance model](MODELS.md#recipe-balance)

The protocol stash and depot unloader are explicit catalog infrastructure facilities. Their geometry and power come from the selected records; the unloader output is oriented toward the factory.

Catalog paths are relative to the dataset directory. Resource entries may use upstream item IDs or compatibility names. Supply limits are items per minute; recipe times and fuel durations are seconds. `storage` is per-item capacity with the existing 48-hour horizon. Prices support three decimal places. Power uses integer game units; fuel durations are positive integer seconds with bounded common-denominator scaling. Fractional resource and production-time coefficients are conservatively rounded at a scale of one million.

Depot segments use inclusive endpoints on x=0, x=width, y=0, or y=height. Only one continuous segment per area edge is currently supported. Width and height are integer tiles. Movable factories that use static unloaders need a compatible Depot segment. Valley IV crop and seed loops can be placed without Depot frontage. Wuling uses fixed Depot Bus attachments for local unloading and loading.

Each area has a unique `area` name and a grid defined by `pac_width` and `pac_height`. Coordinates increase east and north from the southwest tile at `(0, 0)`. Facility positions specify the southwest corner of the rotated footprint, with rotation in clockwise multiples of 90 degrees. Static infrastructure is an `areas.json` `facilities` map from facility IDs or planner names to integer counts. Its power draw comes from the facility definitions. Set `base_power` to the fixed generation available before those configured loads and the generated factories.

The importer records unlock and market data but does not infer the player's current progression, mining availability, or infrastructure counts. Maximum permanent unlocks are the configured default; player-specific supplies and infrastructure remain explicit.

## Wuling reference dataset

The checked-in [areas](../data/wuling/areas.json) describe an expanded City Core and four Sub-PACs, with fixed Depot Bus geometry and movable conduit outlets. The [regional configuration](../data/wuling/region.json) sets solid inputs, base power, storage, and facility caps. Match these settings to your save before using the plan.

| Area | Grid | Depot Bus port / section caps | Finite local supply per minute |
| --- | --- | --- | --- |
| Wuling City Core | 80 × 80 | 2 / 25 | 60 Inergen |
| Jingyu Valley | 50 × 50 | 2 / 12 | 20 Inergen |
| Marker Stone | 50 × 50 | 2 / 12 | 20 Inergen, 60 Precipitation Acid |
| Yinglung Pass | 50 × 50 | 2 / 12 | 60 Inergen, 150 Xiragen, 60 Precipitation Acid |
| Old Dam | 65 × 65 | 3 / 35 | 20 Xiragen |

Yinglung Pass's Xiragen budget combines 100/min from the North Wuling Exclusion Zone and 50/min from Snowy Forest. The reference budgets are planning inputs. Adapt bus and grid limits to your purchased upgrades and record sustainable extraction rates for your connections. [AIC Steward upgrades](https://endfield.wiki.gg/wiki/AIC_Steward) · [Yinglung feeds](https://endfieldhub.org/guides/restore-factory-after-chubby-lung-attacks) · [Old Dam sources](https://endfieldhub.org/guides/exclusion-zone-rebuilding-south-blueprint)

| Area field | Configuration |
| --- | --- |
| `depot_bus` | List fixed ports (`log_hongs_bus_source`) and sections (`log_hongs_bus`) by `facility`, `x`, `y`, and `rotation`. Leave room for loaders and unloaders on exposed sides. The planner reserves the ground footprint and allows overhead pipes. |
| `depot_limits` | Map facility IDs for ports, sections, loaders, or unloaders to configured caps. The validator checks preinstalled counts and the regional solver counts fixed and generated facilities together. |
| `output_to_depot_bus` | Use a Depot Loader for a sale factory's output instead of a Protocol Stash. The factory needs a compatible additional attachment. |
| `allow_pipe_over_belt` | Permit a straight elevated pipe to cross a straight belt perpendicularly wherever geometry allows. |
| `movable_conduit_outlets`, `sources` | In movable mode, outlets are placed with the factory, water is unlimited upstream, and `sources` supplies finite area budgets. In fixed mode, enter source coordinates and rotation as well as item, facility, and rate. |
| `climates` | List recipe environment IDs and their matching gas, units/minute, and coverage extensions `range_x` and `range_y` beyond the disperser footprint. Stable uses Inergen. |
| `array_fields` | Configure supported `L`, `T`, or `E` conversions with `belt_rotation`, sustainable `cycle_seconds`, and projector mode, offsets, rotation, and Xiragen feed. E fields require matching L and T projections. |
| `rebuilding_port` | Record the delivery port's `x`, `y`, and `rotation`. Set delivery rates by item in the region's `rebuilding_orders`. |
| `power_pylon` | Select the area pylon. Wuling defaults to the Xiranite Pylon (`power_diffuser_2`, displayed as `XP`). |

Each source uses `item`, `facility`, and `limit` in units/minute. For an external conduit, use the matching `udpipe_unloader_1` or `udpipe_unloader_2` and a unique `conduit_connection` name across the region. Divide the sustainable rate when several connections draw from the same upstream supply. The planner checks each outlet's throughput and sums the full-speed factory demands against each area's budget. Connect those outlets to the configured supply in game.

The [synthetic Wuling fixture](../tests/fixtures/wuling/areas.json) illustrates climate and Array fields with test geometry. Use `--validate` to check a modified dataset's material plans. Use `--show-blueprints` to inspect the fixed Depot Bus, occupied factory tiles, and local routing, and check the regional **Depot Facility Limits** report for configured caps. [Planner diagnostics](PLANNER.md#trace-a-planning-run)

## Fixed test data

`data/test/facilities.json` and its target list intentionally remain small. Online refreshes never modify this fixture. Expand it deliberately when adding a supported facility, and add a regression demonstrating the chain. To regenerate a full catalog for inspection without replacing fixtures, use the importer's `--output` option.

`tests/fixtures/akedata_sample.json` contains only a small set of source mechanics and localization names from snapshot `1.6.4@11529267-11`, used for offline importer regression checks. It is independent of future provider changes.

The regression suite covers the Valley IV sale blueprints and Wuling mechanics including physical pipe routes, climate placement, Depot Bus attachments, and required supplier plans.

To explicitly regenerate a self-contained fixture from a catalog-backed region:

```sh
python3 tools/make_fixture.py --dataset data/valley_iv --output .cache/new-fixture
./build/bin/aic_planner --validate .cache/new-fixture
```

Fixture extraction applies the same outpost levels, activity/time conditions, and unknown-outpost checks as the runtime loader. The destination must not already exist. Review the generated fixture before replacing a checked-in test dataset; extraction is never part of an ordinary catalog refresh.
