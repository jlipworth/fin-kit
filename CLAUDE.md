# CLAUDE.md

Guidance for Claude Code when working with this repository.

## Quick Reference

- **Setup**: See [docs/SETUP.md](docs/SETUP.md) for environment setup
- **Architecture**: See [docs/architecture.md](docs/architecture.md) for design details


## Repo-local Skills

- `skills/timescaledb-access/SKILL.md` — use for TimescaleDB / PostgreSQL / Infisical-backed tasks in this repo
- `.claude/agents/timescaledb-access.md` — Claude agent wrapper for the same workflow

## Build Commands

```bash
# Build (after setup)
cmake --build build/build/Release

# Run tests
ctest --test-dir build/build/Release --output-on-failure

# Run specific test
ctest --test-dir build/build/Release -R <test_name> --output-on-failure
```

CMake options: `-DFINKIT_NATIVE_ARCH=ON` (`-march=native`), `-DFINKIT_LTO=ON`
(ThinLTO, Release), `-DBUILD_TESTING=OFF` (skip GoogleTest and `tests/`).

## Code Style

- **Naming**: `snake_case` for functions/variables, `PascalCase` for types, `SCREAMING_CASE` for constants
- **Modules**: Use `export module` and `import` (C++20 modules), not `#include` for project code
- **Format**: Follow `.clang-format` and `.clang-tidy`

### Standard Aliases

```cpp
namespace ql = QuantLib;  // Always alias QuantLib as ql

using std::optional;
using std::string;
using std::vector;
```

## Module Structure

Module interface units are `.cppm` files. Each directory under `src/` is one
module, `finkit.<name>`, with its primary interface in `src/<name>/<name>.cppm`:

| Module | Purpose | Imports |
|--------|---------|---------|
| `core` | Path expansion, logging setup | - |
| `types` | Shared financial types (currencies, bonds, FX, rates) | - |
| `data` | TOML/env config, TimescaleDB `DataStore` (libpqxx) | core |
| `portfolio` | Versioned external holdings snapshot import | types |
| `bootstrap` | SOFR/OIS curves, Fed meeting probabilities | types |
| `basis` | Bond futures basis, CIP basis | types |
| `stats` | Rolling stats, covariance, signals, return metrics | - |
| `valuation` | Bond and OIS swap valuation | types |
| `curves` | Rate accessors, CIP utilities | types, basis, bootstrap |
| `analysis` | Bond basket analysis, QuantLib bond analytics | types, basis |
| `trading` | Orders, fills, execution engine | types |
| `risk` | Limits, monitoring, VaR, stress tests | types, trading, stats |
| `backtest` | Event-driven backtest engine, strategies | types, trading, risk, stats |
| `viz` | Placeholder, no exported API yet | backtest |

`stats`, `valuation`, `trading`, `risk` and `backtest` are split into partitions
(`<name>-<partition>.cppm`).

## Testing

- Tests in `tests/` mirror `src/` structure
- Use GoogleTest, name files `*_test.cpp`
- Import modules with `import finkit.module_name;`
