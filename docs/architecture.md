# Architecture

## Overview

fin-kit is a modular C++20 financial analysis toolkit designed for quantitative research and backtesting. The architecture emphasizes:

> **Looking for setup instead?** This file describes the system design, not the
> installation flow. For first-time setup use [SETUP.md](SETUP.md); for Redis,
> TimescaleDB, Docker Desktop, and WSL-backed local workflows use
> [LOCAL_SERVICES.md](LOCAL_SERVICES.md).

- **Swappable interfaces**: Execution, risk, strategies, and data feeds sit behind abstract interfaces
- **Modularity**: Each component is independently buildable and testable
- **Type safety**: Shared types for currencies, indices, bonds, and FX instruments (`finkit.types`)
- **Separation of concerns**: Clear boundaries between data, calculations, and frameworks

## Design Principles

### Calculation Modules are Pure
- No framework imports
- Input -> Output functions
- Stateless
- Can be used standalone (CLI, notebooks)

### Frameworks Compose Modules
- `trading`, `risk`, and `backtest` build on `types` and each other; `risk` and `backtest` also use `stats`
- They do not import `finkit.data`: callers load market data and pass it in (e.g. through `IDataFeed`)
- No circular dependencies

### Conventions as Parameters
- All calculations take conventions as parameters (day count, calendar, business day convention)
- Never hardcoded locale or market assumptions
- `get_convention()` in `finkit.types` provides convenience lookups only

### Outsource Math to Libraries
The engines and frameworks are already complicated. Outsource all strong math (where mistakes could happen) to battle-tested libraries:

| Domain | Library | Examples |
|--------|---------|----------|
| Linear algebra | **Eigen** | Covariance matrices, factor models, Cholesky decomposition |
| Interest rates | **QuantLib** | Curve bootstrapping, bond pricing, day counting |
| Statistics | **Eigen + std** | Mean, variance via Eigen; sorting/searching via `<algorithm>` |
| Data storage | **libpqxx/TimescaleDB** | SQL queries, time series, shared data store |

**Why:** A bug in a hand-rolled covariance calculation is hard to find. A bug in framework orchestration is easier to debug. Let libraries handle the math correctness; focus custom code on domain-specific orchestration.

## Module Dependency Graph

Arrows point from a module to the modules it imports.

```mermaid
graph TD
    viz --> backtest
    backtest --> risk
    backtest --> trading
    backtest --> stats
    backtest --> types
    risk --> trading
    risk --> stats
    risk --> types
    trading --> types
    analysis --> basis
    analysis --> types
    curves --> basis
    curves --> bootstrap
    curves --> types
    basis --> types
    bootstrap --> types
    valuation --> types
    portfolio --> types
    data --> core
```

`core`, `types`, and `stats` import no other fin-kit module. `types` and `data`
are independent of each other, and no calculation library or framework imports
`data`.

External libraries, by the modules that use them directly:

| Library | Modules |
|---------|---------|
| QuantLib | `types`, `bootstrap`, `basis`, `valuation`, `curves`, `analysis`, `backtest` |
| Eigen | `stats`, `valuation`, `risk` |
| spdlog | `core`, `data`, `bootstrap`, `basis`, `valuation`, `curves`, `analysis` |
| libpqxx, toml++ | `data` |
| libuuid | `backtest` |

## Layer Architecture

### Layer 1: Foundation
- **finkit.core**: Path utilities, logging
- **finkit.types**: Shared financial types
  - Currency, OvernightIndex enums
  - CurrencyConvention
  - FXSpot, FXForward, InterestRate, XCCYBasisSwap
  - Bond, FuturesContract, RepoRate
  - OptionQuote, VolSurface (types only; no option models yet)

### Layer 2: Data Access
- **finkit.data**: Database connection, config loading (depends on `core` only)
  - DataStore: Unified read/write access to TimescaleDB (shared with Python repo)

### Layer 3: External Boundaries
- **finkit.portfolio**: Versioned external portfolio snapshots
  - Strict `portfolio-feed` schema-v1 CSV validation
  - Account-grain holdings retained without conversion to trading positions

### Layer 4: Calculation Libraries
| Module | Purpose | Key Functions |
|--------|---------|---------------|
| `finkit.bootstrap` | Curve construction | `bootstrap_sofr_curve()`, `bootstrap_ois_curve()`, `calculate_fed_probability()` |
| `finkit.basis` | Basis calculations | `analyze_basket()`, `calculate_cip_basis()` |
| `finkit.stats` | Statistics | `rolling_stats()`, `calculate_covariance_matrix()`, `analyze_signal()`, `calculate_return_metrics()` |
| `finkit.valuation` | Fair value | `value_bond()`, `calculate_z_spread()`, `value_ois_swap()`, `par_swap_rate()` |
| `finkit.curves` | Curve utilities | Rate accessors (from `bootstrap`), CIP basis |
| `finkit.analysis` | Bond analysis | `analyze_basket()`, `price_bond()`, `yield_from_price()` |

Not implemented yet (these return empty or failed results and log a warning):
index futures basis, ETF basis, and delivery option values in `basis`, and
inflation curves in `bootstrap`.

### Layer 5: Frameworks
| Module | Purpose | Description |
|--------|---------|-------------|
| `finkit.trading` | Order/execution | Order types, fill models, execution engine interface |
| `finkit.risk` | Risk management | Limits, pre-trade checks, active monitoring |
| `finkit.backtest` | Simulation | Strategy interface, portfolio, backtest engine |

### Layer 6: Presentation
- **finkit.viz**: Placeholder for terminal visualization, charts, and reports

## Module Descriptions

### core
Foundation library providing:
- **expand_path**: `~`-aware filesystem path expansion
- **Logging**: `LogLevel` / `set_log_level` over spdlog

### data
Data handling with unified access:
- **DataStore**: Unified access to TimescaleDB for market data (reads) and calculation results (writes)
- **Config**: TOML configuration loading

### types
Shared financial types used across all modules:
- **Currency**: G10 currency enumeration (USD, EUR, GBP, JPY, etc.)
- **OvernightIndex**: SOFR, ESTR, SONIA, TONAR, etc.
- **Bond**: CUSIP, coupon, maturity, price
- **FXSpot/FXForward**: FX market data types

### bootstrap
Curve construction:
- SOFR OIS curve bootstrapping
- Central bank cut probability calculation
- Interpolation of discount factors (linear, log-linear, cubic)

### basis
Basis and spread calculations:
- **Bond basis**: Gross/net basis, implied repo, CTD identification
- **CIP basis**: Cross-currency basis vs OIS
- **Index futures and ETF basis**: Stubs, not implemented

### stats
Statistical functions:
- Rolling statistics (mean, std, z-score, EWMA)
- Covariance/correlation matrices
- Signal analysis (IC, autocorrelation, decay, stationarity)
- Return metrics (Sharpe, Sortino, Calmar, drawdown)

### valuation
Fair value calculations:
- Bond valuation (clean/dirty price, yield, z-spread)
- Swap valuation (par rate, NPV, DV01)

### trading
Order and execution management:
- **Order/Fill types**: Market, limit, stop orders
- **IExecutionEngine**: Swappable execution interface; `BacktestExecutionEngine` is the only implementation
- **IFillModel**: `CloseFillModel`, `NextBarOpenFillModel`

### portfolio
External portfolio ingestion boundary:
- `ExternalHoldingV1` retains account, instrument, source value, native currency,
  total cost, adjusted cost, effective cost basis, and allocation category
- `load_external_snapshot_v1()` rejects schema drift, mixed dates, duplicate
  account/symbol keys, unsupported currencies, invalid numeric fields, and
  inconsistent effective cost basis
- conversion into execution-oriented `trading::Position` is deliberately not
  implicit because it would collapse account identity, cash, and source values

### risk
Risk management framework:
- **Pre-trade and post-trade checks**: Position, concentration, and liquidity limits
- **Active monitoring**: Drawdown, exposure, VaR limits
- **Breach policies**: Continue, reject, reduce, liquidate, halt
- **VaR and stress**: Historical, parametric, and Monte Carlo VaR; scenario stress tests

### backtest
Event-driven backtesting:
- **BacktestEngine**: Main simulation loop
- **IStrategy**: User-defined trading logic interface
- **Portfolio**: Multi-currency position and P&L tracking
- **IDataFeed**: Historical data feed interface

### viz
Visualization (placeholder):
- Charts, tables, performance reports

## Threading Model

- Single-threaded: backtests run deterministically on the calling thread
- `DataStore` serializes access to its connection with a mutex, because
  `pqxx::connection` is not thread-safe
- QuantLib's evaluation date is a global singleton. Pricing on several threads
  needs external synchronization, or a QuantLib built with
  `QL_ENABLE_SESSIONS=ON` (see `scripts/build-quantlib.sh`)
- Future: parallel calculation support for independent computations

## Memory Management

- Standard containers and smart pointers with default allocators
- PostgreSQL/TimescaleDB for persistent data storage
- RAII throughout, no raw new/delete

## Error Handling

- `std::optional` for absent values
- Result structs with `success` and `error_message` where a QuantLib calculation can fail
- Exceptions for invalid external input (e.g. `SnapshotError`) and unrecoverable errors

## Data Flow

```
TimescaleDB ──► DataStore ──► caller ──► calculation libraries ──► results
                    ▲           │
                    │           └──────► backtest (IDataFeed) ──► results
                    │                                                │
                    └──────────── caller writes results ◄────────────┘
```

The library does not wire these steps together: the application reads from
`DataStore`, passes plain values to calculations and frameworks, and stores
what it needs.

## Key Interfaces

Abridged from the module sources; `[[nodiscard]]` and destructors are omitted.

### IInstrument
Abstract instrument interface for asset-class agnostic design (`finkit.trading`):
```cpp
class IInstrument {
    virtual auto symbol() const -> string = 0;
    virtual auto asset_class() const -> AssetClass = 0;
    virtual auto currency() const -> Currency = 0;
    virtual auto multiplier() const -> double = 0;
    virtual auto tick_size() const -> double = 0;
    virtual auto calculate_pnl(double entry_price, double exit_price, double quantity) const -> double = 0;
    virtual auto notional_value(double price, double quantity) const -> double = 0;
};
```

### IExecutionEngine
Swappable execution (`finkit.trading`):
```cpp
class IExecutionEngine {
    virtual auto submit_order(const Order& order) -> OrderId = 0;
    virtual auto cancel_order(OrderId id) -> bool = 0;
    virtual auto modify_order(OrderId id, optional<double> new_qty, optional<double> new_price) -> bool = 0;

    virtual auto get_order(OrderId id) -> optional<Order> = 0;
    virtual auto get_open_orders() -> vector<Order> = 0;
    virtual auto get_open_orders(const string& symbol) -> vector<Order> = 0;
    virtual auto get_fills(OrderId id) -> vector<Fill> = 0;
    virtual auto is_connected() -> bool = 0;

    // Called by the backtest engine
    virtual void on_bar(const BarEvent& bar) = 0;
    virtual void set_time(Timestamp ts) = 0;
    virtual auto get_pending_fills() -> vector<Fill> = 0;
};
```

### IRiskEngine
Bi-directional risk management (`finkit.risk`). It takes the read-only
`IPortfolio` view, which `finkit.backtest`'s `Portfolio` implements:
```cpp
class IRiskEngine {
    // Mode 1: Pre/post-trade checks (trading engine asks)
    virtual auto check_pre_trade(const Order&, const IPortfolio&, const IFXRateProvider&) -> RiskCheckResult = 0;
    virtual auto check_post_trade(const Fill&, const IPortfolio&, const IFXRateProvider&) -> RiskCheckResult = 0;

    // Mode 2: Active monitoring (risk engine watches)
    virtual auto monitor(const IPortfolio&, const IFXRateProvider&, Timestamp now) -> vector<RiskActionEvent> = 0;

    // Configuration, analytics, state
    virtual void update_limits(const RiskLimits&) = 0;
    virtual auto get_limits() const -> const RiskLimits& = 0;
    virtual auto get_metrics(const IPortfolio&, const IFXRateProvider&) const -> RiskMetrics = 0;
    virtual auto get_state() const -> PortfolioState = 0;
    virtual auto is_symbol_locked(const string& symbol) const -> bool = 0;
    virtual void reset_liquidation() {}
};
```

### IStrategy
User-implemented trading logic (`finkit.backtest`). Only `name`, `id`, and
`on_bar` are required:
```cpp
class IStrategy {
    virtual auto name() const -> string = 0;
    virtual auto id() const -> string = 0;
    virtual auto parameters() const -> map<string, string> { return {}; }

    virtual void on_init(StrategyContext& ctx) {}
    virtual void on_start(StrategyContext& ctx) {}
    virtual void on_finish(StrategyContext& ctx) {}

    virtual void on_bar(const BarEvent& bar, StrategyContext& ctx) = 0;
    virtual void on_tick(const TickEvent& tick, StrategyContext& ctx) {}

    virtual void on_fill(const Fill& fill, StrategyContext& ctx) {}
    virtual void on_order_rejected(const Order& order, const string& reason, StrategyContext& ctx) {}
    virtual void on_order_cancelled(const Order& order, const string& reason, StrategyContext& ctx) {}

    virtual void on_risk_breach(const RiskBreachEvent& event, StrategyContext& ctx) {}
    virtual void on_risk_action(const RiskActionEvent& event, StrategyContext& ctx) {}

    virtual void on_trading_day_start(const ql::Date& date, StrategyContext& ctx) {}
    virtual void on_trading_day_end(const ql::Date& date, StrategyContext& ctx) {}
};
```
