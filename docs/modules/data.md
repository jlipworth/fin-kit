# finkit.data Module

Configuration loading and database management for market data and calculation results.

## Overview

The `finkit.data` module provides:
- TOML configuration loading with sensible defaults
- TimescaleDB connections via libpqxx with thread-safe query execution
- Unified DataStore for reading market data and writing calculation results
- Run management for tracking backtest/calculation executions
- Shared schema with the Python repo for seamless data exchange

## Configuration

### Structs

| Struct | Purpose |
|--------|---------|
| `DatabaseConfig` | TimescaleDB connection parameters (host, port, database, user, password) |
| `LoggingConfig` | Log level setting |
| `BacktestConfig` | Default timezone |
| `Config` | Combined configuration |

### Functions

```cpp
auto default_config_paths() -> vector<fs::path>;
auto load_config(const fs::path& path) -> optional<Config>;
auto load_config() -> Config;  // Environment variables, then the first config file
auto load_database_config_from_env() -> optional<DatabaseConfig>;
```

Config files searched in order:
1. `~/.config/finkit/config.toml`
2. `~/.finkit/config.toml`
3. `./finkit.toml`

### Environment Variables

Connection parameters can also be set via environment variables. If a host is
set, they replace the whole TOML `[database]` section; otherwise they are ignored.

| Variable | Fallback | Default | Purpose |
|----------|----------|---------|---------|
| `TSDB_HOST` | `POSTGRES_HOST` | (none: use TOML) | Database host |
| `TSDB_PORT` | `POSTGRES_PORT` | `5432` | Database port |
| `TSDB_DATABASE` | `POSTGRES_DB` | `finkit` | Database name |
| `TSDB_USER` | `POSTGRES_USER` | (empty) | Username |
| `TSDB_PASSWORD` | `POSTGRES_PASSWORD` | (empty) | Password |

- An empty variable counts as unset, so `TSDB_HOST=""` uses `POSTGRES_HOST`.
- The port must be a whole number from 1 to 65535. Anything else logs a warning
  and uses 5432.
- The web server (`web/server`) reads the same variables with the same defaults,
  except that the user defaults to `postgres`.

## Data Store

### DataStore

Unified read/write access to TimescaleDB. The schema is shared with the Python repo, so market data written by the Python pipeline is directly available.

| Method | Purpose |
|--------|---------|
| `query(sql)` | Run SQL without parameters or an explicit transaction |
| `execute(sql, args...)` | Run one parameterized statement in a transaction |
| `with_transaction(fn)` | Run `fn(pqxx::work&)` in one transaction; `fn` must not call back into the `DataStore` |
| `bulk_insert(table, columns, rows)` | Load rows with `COPY`, all or nothing; returns the row count |
| `ensure_schema()` | Create missing tables and migrate old ones |

`ensure_schema()` is idempotent, runs as one transaction, and may be called by
several processes at once. It widens the primary key of `risk_events` tables
that predate `symbol` being part of it. That migration holds an exclusive lock
on the table and changes `NULL` symbols to `''` (portfolio-level events).

**Read tables** (populated by Python repo):
- `timeseries_ohlcv` - OHLCV price bars (external — owned/created by the Python repo)
- `rates_sofr_fixings`, `rates_sofr_futures`, `rates_ois_quotes` - Interest rates
- `rates_repo` - Repo rates
- `bonds_reference`, `bonds_prices` - Bond data
- `futures_treasury` - Treasury futures
- `fx_spot`, `fx_forwards` - FX data
- `reference_fomc_meetings`, `reference_holidays` - Reference data

**Write tables** (populated by fin-kit calculations):
- `runs` - Run metadata
- `trades`, `orders`, `positions` - Trade records
- `equity` - Portfolio equity curve
- `signals`, `risk_events` - Strategy outputs
- `calculated_curves`, `calculated_basis` - Computed analytics
- `analytics_summary` - Performance metrics

### Factory Functions

```cpp
auto create_data_store(const DatabaseConfig& config) -> unique_ptr<DataStore>;
auto create_data_store(const Config& config) -> unique_ptr<DataStore>;
auto create_data_store_from_env() -> unique_ptr<DataStore>;
```

The factories return `unique_ptr<DataStore>`, so access members with `->`
(e.g. `store->query(...)`).

## Run Management

```cpp
auto start_run(DataStore& db, string_view name, string_view git_commit = "",
               string_view config_json = "{}") -> string;  // returns the run_id
void complete_run(DataStore& db, string_view run_id);
void fail_run(DataStore& db, string_view run_id, string_view error_msg = "");
```

## Dependencies

- `finkit.core` - Path expansion
- `libpqxx` - PostgreSQL/TimescaleDB client
- `toml++` - Configuration parsing
- `spdlog` - Logging

## Usage

```cpp
import finkit.data;

// Option 1: From config file
auto config = finkit::data::load_config();
auto store = finkit::data::create_data_store(config);

// Option 2: From environment variables
auto store = finkit::data::create_data_store_from_env();

// Query market data (populated by Python repo)
auto result = store->execute("SELECT * FROM rates_sofr_fixings WHERE fixing_date >= $1", as_of);

// Start a calculation run
auto run_id = finkit::data::start_run(*store, "backtest_v1");
// ... perform calculations ...
finkit::data::complete_run(*store, run_id);
```

## Related

- [core.md](core.md) - Path expansion utilities
- [INPUT_REQUIREMENTS.md](../INPUT_REQUIREMENTS.md) - Data schema details
