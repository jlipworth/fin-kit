# fin-kit Status

Last updated: 2026-12-25

> **Onboarding note:** this file is a project snapshot, not the authoritative
> setup guide. For first-time setup, use [docs/SETUP.md](SETUP.md). For Redis,
> Docker Desktop / WSL, and TimescaleDB-backed workflows, use
> [docs/LOCAL_SERVICES.md](LOCAL_SERVICES.md).

## Current State

### Build System
- C++20 modules working with LLVM Clang 21+ and CMake 3.28+
- Conan for most deps (libpqxx, redis-plus-plus, spdlog, tomlplusplus, eigen)
- QuantLib 1.40 built from source with LLVM libc++ (ABI compatibility)
- Boost headers from Homebrew/Linuxbrew (required by QuantLib)
- Repo workflow uses `uv run conan ...`
- Redis/Docker Desktop is required for dashboard and streaming workflows
- Optional build settings: `FINKIT_NATIVE_ARCH`, `FINKIT_LTO`, `BUILD_TESTING`

### Modules

"Working" means the module's listed features are implemented; anything exported
but not implemented is called out as a stub.

| Module | Status | Partitions | Notes |
|--------|--------|------------|-------|
| `finkit.core` | Working | - | Path utils, logging |
| `finkit.types` | Working | - | Currency, Bond, FX, rates types; option types are declared but unused |
| `finkit.data` | Working | - | TOML/env config, TimescaleDB via libpqxx, DataStore |
| `finkit.portfolio` | Working | - | Strict schema-v1 external holdings import |
| `finkit.bootstrap` | Working, one stub | - | SOFR curve, OIS, Fed meeting probabilities. **Stub:** inflation curve |
| `finkit.basis` | Partial | - | Bond futures and CIP basis. **Stubs:** index futures basis, ETF basis, delivery option values |
| `finkit.stats` | Working | rolling, covariance, signals, returns | Rolling stats, covariance matrices, signal analysis, return metrics |
| `finkit.valuation` | Working | bond, swap | Bond and OIS swap valuation with QuantLib |
| `finkit.curves` | Working | - | Rate accessors, CIP utilities |
| `finkit.analysis` | Working | - | Bond basket analysis and ranking, QuantLib bond analytics; delivery option values are a stub |
| `finkit.trading` | Working | types, engine | Orders, fills, execution engine, bid/ask half-spread |
| `finkit.risk` | Working | types, engine, var, stress | Limits, pre-trade checks, active monitoring, VaR (historical/parametric/Monte Carlo) + expected shortfall, scenario stress testing, ADV liquidity limits, sector/currency concentration limits |
| `finkit.backtest` | Working | types, strategy, engine | Full backtest engine with strategies; look-ahead guard, listing/delisting universe with forced liquidation, borrow costs + hard-to-borrow |
| `finkit.viz` | Placeholder | - | No exported API yet |

`apps/bond_basis` is also a placeholder: it links the libraries and prints a banner.

### Architecture
- **6 calculation libraries**: bootstrap, basis, curves, analysis, valuation, stats
- **3 frameworks**: trading, risk, backtest
- **4 supporting modules**: core, types, data, portfolio (plus the viz placeholder)
- **Storage is separate**: calculation libraries and frameworks do not import `finkit.data`; see the dependency graph in [architecture.md](architecture.md)
- **Module partitions**: Large modules split by type for maintainability

### Documentation
- `docs/architecture.md` - Complete module structure and design principles
- `docs/roadmap.md` - Development roadmap and planned features
- `docs/concepts/backtest-lifecycle.md` - Educational guide
- `docs/guides/writing-a-strategy.md` - Strategy implementation how-to
- `docs/INPUT_REQUIREMENTS.md` - Data specs for all calculations

### Testing
- `ctest` reports the current count; no number is kept here because it goes stale
- The `DataStoreTest` cases that need a live TimescaleDB are skipped without one
- Backtest tests include: Portfolio, DataFeed, Engine, Strategy, full-engine
  integration (known P&L, order rejection, no-strategy runs), and realism
  behavior (look-ahead guard, listing/delisting forced liquidation, borrow
  cost accrual, hard-to-borrow, bid/ask half-spread)
- Trading tests cover orders, positions, the order book, execution engine
  fill models, commission schedules, and half-spread pricing
- Risk tests cover limits/pre-trade/post-trade/monitoring, VaR (historical,
  parametric, Monte Carlo) and expected shortfall, stress scenarios, ADV
  liquidity limits, and sector/currency concentration limits
- Precise expected value tests for P&L and drawdown calculations

## Key Design Decisions

1. **Calculation modules are stateless**: Pure functions, no framework dependencies
2. **Conventions as parameters**: Never hardcoded locale/market assumptions
3. **Multi-currency support**: Portfolio, risk limits in base currency with FX conversion
4. **Bi-directional risk**: Pre-trade approval AND active monitoring
5. **Module partitions for file splitting**: Avoid 1500+ line files

## Open Questions

### Data Pipeline
1. **Data source integration** - Market data flows from Python repo into shared TimescaleDB
2. **Historical data backfill** - How far back? What instruments?

### Calculations
3. **Convexity adjustment** - What model for futures?
4. **FOMC handling** - Step function between meetings?
5. **Transaction costs** - Bid/ask spread parameterization

### Infrastructure
6. **Time zone handling** - UTC storage with display conversion?
7. **Config file location** - Currently checks XDG and ~/.finkit/

## What's Next

See [roadmap.md](roadmap.md) for current priorities and planned phases.

## Quick Build

After completing `docs/SETUP.md`:

```bash
# Build
cmake --build build/build/Release

# Test
ctest --test-dir build/build/Release --output-on-failure
```

## Full Setup

See `docs/SETUP.md` for complete environment setup instructions and
`docs/LOCAL_SERVICES.md` for Redis/Docker/TimescaleDB workflows.
