# Loading portfolio snapshots

fin-kit consumes strict, versioned holdings CSVs produced by `portfolio-feed`.
The import boundary retains source values at account and instrument grain; it
does not silently convert them into execution-oriented trading positions.

```cpp
import finkit.portfolio;

auto snapshot = finkit::portfolio::load_external_snapshot_v1(
    "/path/to/finkit-holdings-YYYY-MM-DD.csv");
```

Schema version 1 requires the exact producer-defined 17-column header. Loading
fails on unknown versions, reordered or missing columns, mixed snapshot dates,
duplicate or out-of-order `(account_id, symbol)` rows, unsupported currencies,
invalid numbers, or inconsistent cost-basis fields.

Each `ExternalHoldingV1` preserves:

- account identity and tax classification;
- security-versus-cash kind;
- native quantity, price, market value, and currency;
- source total and adjusted cost;
- effective `cost_basis` (adjusted cost when available, otherwise total cost);
- allocation category.

Consumers must explicitly choose whether and how to aggregate accounts, convert
currencies, or map holdings into backtest/trading state.

The test fixture is a fully synthetic snapshot in the v1 format: fictional
accounts, instruments, and values covering cash, a bond with distinct total and
adjusted cost, blank costs, a quoted description, a non-USD row, and both
account types. Never copy a portfolio-feed export or golden file into this
public repository. A future incompatible producer contract must add a new
versioned loader and fixture; it must not silently change the v1 parser.
