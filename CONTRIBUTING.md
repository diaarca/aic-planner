# Contributing to AIC Planner

Issues and pull requests are welcome. For a bug, include the dataset, command, observed behavior, and expected result. For a new mechanic, explain its resource flow, geometry, and transport requirements.

## Development

```sh
nix develop
check
```

`check` configures and builds the project, then runs all CTest checks without network access. The terminal application targets macOS and Linux. CMake can also be used directly when OR-Tools and its dependencies are already installed.

Format C++ before submitting changes:

```sh
find src include tests -type f \( -name '*.cpp' -o -name '*.hpp' \) \
    -exec clang-format -i {} +
```

Python importer and fixture tests can run independently:

```sh
python3 -m unittest discover -s tests -p 'test_*.py' -v
```

The project targets C++17, CMake, and OR-Tools. Use `snake_case` for functions, variables, and files, `PascalCase` for types, trailing underscores for private members, and the `aic` namespace. Use enums for closed concepts such as directions and transport media; keep facility and item identities data driven.

## Architecture

Sources under `src/` and headers under `include/aic-planner/` follow the same module structure.

- `app/` parses commands, validates option combinations, and runs the selected workflow.
- `data/` loads and validates offline JSON, including regional catalog selections. The JSON reader includes the source file in its diagnostics.
- `production/` solves steady-state material balances and sizes seed loops. The production-network builder allocates per-machine flows to distinct ports and builds liquid and gas distribution chains.
- `blueprint/` owns layout geometry, facility placement, conveyor routing, fixed plant layouts, pylon coverage, and compaction. The router returns conflicts for placement retries.
- `regional/` chooses the production mix and packs completed blueprints under resource, power, storage, and area constraints.
- `output/` prints terminal maps and reports and exports layouts to EnKAD. Reports use the same facility power calculation as the regional solver.
- `tools/` contains the offline fixture and rendering scripts and the catalog importer. C++ diagnostics use the shared logging header and stderr.

Add behavior-focused regressions for new mechanics. Keep source conversion tests offline with small fixtures; do not make the test suite depend on live provider availability. For geometry, verify bounds, non-overlap, port directions, and conveyor clearance rather than an exact solver-generated arrangement. Fixed templates should match their specified geometry. CLI regressions cover invalid combinations and numeric options.

## Data changes

Follow [data maintenance](docs/DATA.md). Do not hand-edit generated `data/catalog.json`. Refresh it with the importer, review the version and change report, and validate affected regions. Keep local regression fixtures intentionally small and update them explicitly.

Catalog-backed markets discover their sale products automatically. Keep all imported offers and their eligibility metadata even when a manufacturing mechanic is not yet supported. Adding support requires appropriate dependency, placement, routing, and model documentation changes. An unsupported recipe must produce an actionable diagnostic.

## Pull requests

Describe the problem, resulting behavior, and checks performed. Keep mechanical renames separate from algorithm changes where practical. Contributions to source code are provided under the MIT License; game data retains its rights-holder attribution in NOTICE. Follow [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md).
