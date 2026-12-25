# finkit.types Module

Financial type definitions used across all analysis modules.

## Overview

The `finkit.types` module defines data structures for currencies, bonds, futures,
FX instruments, interest rates, and analysis results. These types provide a
consistent interface between data ingestion and analytical calculations.

## Currency and Convention Types

### Enums

```cpp
enum class Currency { USD, EUR, GBP, JPY, CHF, AUD, CAD, NZD, NOK, SEK };
enum class OvernightIndex { SOFR, ESTR, SONIA, TONAR, SARON, AONIA, CORRA, NZONIA, NOWA, SWESTR };
enum class AssetClass { Equity, Bond, Future, FX, Option, Swap, ETF, Index, Commodity, Crypto };
```

### CurrencyConvention

Market conventions for each currency:
- `ois_index` - Overnight rate index
- `day_count` - Day count of the overnight index (ACT/360 for USD, EUR, CHF and SEK,
  ACT/365F for the rest)
- `spot_lag` - FX spot settlement days (T+1 for CAD, T+2 for others)
- `pip_size` - FX pip size (0.01 for JPY, 0.0001 for others)
- `ois_settlement_days` - OIS settlement days (T+0 for GBP, T+1 for CAD, T+2 for others)
- `calendar` - Fixing calendar of the overnight index

```cpp
auto get_convention(Currency ccy) -> const CurrencyConvention&;
auto make_overnight_index(OvernightIndex index,
                          const ql::Handle<ql::YieldTermStructure>& curve = {})
    -> ql::ext::shared_ptr<ql::OvernightIndex>;
auto g10_pairs() -> vector<pair<Currency, Currency>>;  // Each currency against USD
auto currency_to_string(Currency ccy) -> string;
auto string_to_currency(std::string_view s) -> optional<Currency>;
```

All ten currencies and overnight indices are supported. `get_convention` and
`make_overnight_index` throw `std::invalid_argument` on an unknown enum value.

## QuantLib Helpers

### ScopedEvaluationDate

```cpp
{
    const ScopedEvaluationDate evaluation_date(settle_date);
    // Price here
}  // Previous evaluation date restored, including after an exception
```

RAII guard for QuantLib's global evaluation date. An unset (floating) date is
restored as unset. If an observer throws while the date is being set, the
constructor restores the previous date and rethrows. The date is process-wide, so
concurrent pricing needs external synchronization.

### make_treasury_bond

```cpp
auto make_treasury_bond(double coupon, const ql::Date& maturity,
                        const ql::Date& issue_date, const ql::Date& first_coupon_date,
                        const ql::Date& as_of) -> ql::FixedRateBond;
```

Builds a semiannual ACT/ACT Treasury with 100 face and unadjusted dates. Pass
`ql::Date()` for unknown dates:
- Without an `issue_date`, accrual starts at the last regular coupon date on or
  before `as_of`, and `first_coupon_date` is ignored
- With an `issue_date`, a `first_coupon_date` between issue and maturity sets a long
  or short first coupon

Throws `std::invalid_argument` if the maturity is unset, the bond has matured by
`as_of`, or both `issue_date` and `as_of` are unset.

## FX Types

| Struct | Purpose |
|--------|---------|
| `FXSpot` | Spot quote with bid/ask/mid, spot date |
| `FXForward` | Forward points and outright rates by tenor |
| `FXSwap` | Near/far leg dates with forward points |

## Interest Rate Types

| Struct | Purpose |
|--------|---------|
| `InterestRate` | Generic rate with tenor, bid/ask/mid; an empty `day_count` means the currency's convention |
| `XCCYBasisSwap` | Cross-currency basis swap spread |
| `SOFRFixing` | Historical SOFR fixing |
| `SOFRFuture` | SR1/SR3 futures with convexity adjustment |
| `OISQuote` | OIS swap quote by tenor |
| `FOMCMeeting` | Fed meeting date and implied move |

## Curve Types

| Struct | Purpose |
|--------|---------|
| `CurveConfig` | Interpolation method, day count, compounding |
| `BootstrapResult` | Bootstrapped curve with pillar dates and rates |

## Bond Types

### Bond

Treasury bond representation:
- Identifiers: `cusip`, `isin`
- Static data: `coupon`, `maturity`, `issue_date`, `first_coupon_date`
- Market data: `clean_price`, `accrued_interest`
- Calculated: `dirty_price`, `yield_to_maturity`, `modified_duration`, `convexity`

`full_price()` returns the cached `dirty_price` if set, otherwise
`clean_price + accrued_interest`.

### FuturesContract

Treasury futures with product type (TU, FV, TY, TN, US, WN), delivery dates,
notional (contract face), and deliverable grade specifications.

## Basis Analysis Types

| Struct | Purpose |
|--------|---------|
| `BasisResult` | Bond basis analysis: gross/net basis, implied repo, CTD rank, `hedge_ratio` in futures contracts per $1M face |
| `DeliverableBasket` | Full deliverable basket with CTD determination and `skipped_cusips` |
| `CIPBasisResult` | CIP violation analysis with arbitrage P&L; check `is_valid` |
| `G10BasisSnapshot` | Cross-sectional CIP basis across G10 pairs |
| `RepoRate` | GC and special repo rates |

## Dependencies

- `QuantLib` - Date and day count types

## Usage

```cpp
import finkit.types;

using namespace finkit::types;

// Get market conventions
auto usd_conv = get_convention(Currency::USD);
// usd_conv.ois_index == OvernightIndex::SOFR

// Create a bond
Bond bond{
    .cusip = "91282CJL6",
    .coupon = 0.04375,
    .maturity = ql::Date(15, ql::November, 2034),
    .clean_price = 99.5,
    .accrued_interest = 0.25
};
double full = bond.full_price();  // 99.75
```

## Related

- [bootstrap.md](bootstrap.md) - Uses curve types
- [basis.md](basis.md) - Uses bond and CIP types
