# finkit.bootstrap Module

Interest rate curve bootstrapping for SOFR and G10 OIS curves.

## Overview

The `finkit.bootstrap` module provides yield curve construction from market
instruments using QuantLib. It supports SOFR curve building from futures and
swaps, generic OIS curve bootstrapping for G10 currencies, and Fed probability
calculations from futures prices.

## Curve Bootstrapping

### SOFR Curve

```cpp
auto bootstrap_sofr_curve(
    const vector<SOFRFixing>& fixings,
    const vector<SOFRFuture>& futures,
    const vector<OISQuote>& swaps,
    const ql::Date& settle_date,
    const CurveConfig& config = CurveConfig{}
) -> BootstrapResult;
```

Builds USD SOFR curve using:
1. Historical fixings before `settle_date` (for futures already accruing)
2. SR1/SR3 futures (short end, with convexity adjustment). SR1 settles to the
   simple average of daily rates, SR3 to the compounded rate
3. OIS swaps (long end)

`fixings` override QuantLib's global SOFR history during the call only. The
previous history is restored on return, including after a failure, and so is the
global evaluation date.

The returned curve is fixed: it does not change with later evaluation dates or
fixings. It ends at its last pillar and does not extrapolate. The exception is an
SR1 month ending on a non-business day, where the curve extends to the next
business day because the last overnight rate runs until then. For example, a curve
ending with the May 2025 SR1 has its last pillar on Sunday 1 June and a
`maxDate()` of Monday 2 June.

Both bootstrap functions report problems through `success` and `error_message`
rather than throwing.

### Generic OIS Curve

```cpp
auto bootstrap_ois_curve(
    const vector<OISQuote>& quotes,
    Currency currency,
    const ql::DayCounter& day_count,
    const ql::Calendar& calendar,
    const ql::Date& settle_date,
    const CurveConfig& config = CurveConfig{}
) -> BootstrapResult;
```

Supports all G10 currencies:

| Currency | Index | Settlement |
|----------|-------|------------|
| USD | SOFR | T+2 |
| EUR | ESTR | T+2 |
| GBP | SONIA | T+0 |
| JPY | TONAR | T+2 |
| CHF | SARON | T+2 |
| AUD | AONIA | T+2 |
| CAD | CORRA | T+1 |
| NZD | NZONIA | T+2 |
| NOK | NOWA | T+2 |
| SEK | SWESTR | T+2 |

The index and settlement lag come from `get_convention(currency)`. `day_count` is
the curve's own day count and takes precedence over `config.day_count`. `calendar`
drives settlement, fixing and payment dates; pass `ql::Calendar()` for the
currency's standard one.

### Curve Configuration

`CurveConfig` selects the interpolation (`Linear`, `LogLinear`, `Cubic`,
`MonotonicCubic`) and the interpolated variable (`DiscountFactors`, `ZeroRates`,
`ForwardRates`). Log-linear forward rates are not supported and return an error.
`compounding` applies to the reported `zero_rates`.

## Curve Accessors

```cpp
auto forward_rate(const ql::YieldTermStructure& curve,
                  const ql::Date& start, const ql::Date& end,
                  ql::DayCounter day_count = ql::Actual360()) -> double;

auto zero_rate(const ql::YieldTermStructure& curve,
               const ql::Date& date,
               ql::DayCounter day_count = ql::Actual360()) -> double;

auto discount_factor(const ql::YieldTermStructure& curve,
                     const ql::Date& date) -> double;
```

## Fed Probability Calculations

### Single Meeting

```cpp
auto calculate_fed_probability(
    double ff_futures_price,
    const ql::Date& meeting_date,
    double current_target_rate,
    const ql::Date& valuation_date,
    optional<double> next_month_futures_price = std::nullopt
) -> FedProbabilityResult;
```

Returns `FedProbabilityResult` with:
- `implied_rate_pre`, `implied_rate_post`
- `expected_move_bps`
- `lower_move_bps`, `prob_lower` — lower 25bp bracket and its probability
- `upper_move_bps`, `prob_upper` — upper 25bp bracket and its probability
- `success`, `error_message` — check `success` before using the probabilities

An exact 25bp multiple puts all the probability on the lower bracket.

A new target takes effect the day after the meeting. A meeting on the last day of
the month therefore needs `next_month_futures_price`, the contract for the
following month, and fails without it.

The current target rate and the rate implied by the futures price used must be
finite and between -10% and 50%. On failure both probabilities are 0 and
`implied_rate_post` equals `current_target_rate`.

### Cumulative Probabilities

```cpp
auto calculate_cumulative_fed_probabilities(
    const vector<double>& ff_futures_prices,
    const vector<FOMCMeeting>& meetings,
    double current_target_rate,
    const ql::Date& valuation_date,
    const vector<optional<double>>& next_month_futures_prices = {}
) -> CumulativeFedProbabilities;
```

`next_month_futures_prices` is empty or parallel to `meetings`. Each meeting starts
from the rate implied after the previous one. A meeting that fails leaves the rate
path unchanged. The year-end totals cover meetings in the valuation date's calendar
year; `implied_terminal_rate` covers all of them.

## Utilities

```cpp
auto parse_tenor(const string& tenor) -> ql::Period;
```

Parses tenor strings like `"1W"`, `"3M"`, `"5Y"` to QuantLib periods: a positive
count and one unit (D, W, M or Y, any case). Throws `std::invalid_argument` on
anything else.

## Stub Functions

- `bootstrap_inflation_curve` - returns `success == false`

## Dependencies

- `finkit.types` - Curve and rate types
- `QuantLib` - Curve construction and date handling

## Usage

```cpp
import finkit.bootstrap;
import finkit.types;

using namespace finkit::bootstrap;
using namespace finkit::types;

// Build SOFR curve
vector<SOFRFuture> futures = { /* ... */ };
vector<OISQuote> swaps = { /* ... */ };
auto result = bootstrap_sofr_curve({}, futures, swaps, ql::Date(15, ql::January, 2025));

if (result.success) {
    double df_1y = discount_factor(*result.curve, ql::Date(15, ql::January, 2026));
    double zr_1y = zero_rate(*result.curve, ql::Date(15, ql::January, 2026));
}
```

## Related

- [types.md](types.md) - Curve and rate type definitions
- [basis.md](basis.md) - Uses curves for basis calculations
