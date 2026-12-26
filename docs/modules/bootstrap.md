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

`fixings` override QuantLib's global SOFR history during the call only. Date each by the
business day the rate applies to, not by its publication on the next one. Fixings for
`settle_date` or later are ignored, whether supplied or already stored in QuantLib: they are
not published yet at settlement. The previous history is restored on return, including after
a failure, and so is the global evaluation date.

The bootstrap fails, rather than returning a distorted curve, when:
- `settle_date`, a fixing date or a reference date is unset
- a swap rate, a fixing, or the rate implied by a futures price (before or after
  `convexity_adj`) is not between -10% and 50%. A missing price of 0.0 implies 100%
- every rate in a contract's reference period is already known at settlement
- two swaps end on the same date. A swap that ends on the same date as a future is dropped
- a solved zero rate is outside the same range, which happens when a nearly expired contract
  disagrees with its fixings

A swap rate of exactly 0.0 is accepted as a real rate.

The returned curve is fixed: it does not change with later evaluation dates or
fixings. It ends at its last pillar and does not extrapolate. The exception is an
SR1 month ending on a non-business day, where the curve extends to the next
business day because the last overnight rate runs until then. For example, a curve
ending with the May 2025 SR1 has its last pillar on Sunday 1 June and a
`maxDate()` of Monday 2 June. If a later instrument follows such a month, the contract
reprices only approximately, because that last rate belongs to the next segment: within
about 1bp if a future follows, but several bp off if a swap ends within days of it.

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
| AUD | AONIA | T+1 |
| CAD | CORRA | T+1 (unconfirmed) |
| NZD | NZONIA | T+2 |
| NOK | NOWA | T+2 |
| SEK | SWESTR | T+2 |

The index and settlement lag come from `get_convention(currency)`. `day_count` is
the curve's own day count and takes precedence over `config.day_count`. `calendar`
drives settlement, fixing and payment dates; pass `ql::Calendar()` for the
currency's standard one. Rates and stored fixings follow the same rules as for SOFR.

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

Pass the current effective fed funds rate (EFFR) as `current_target_rate`, not the midpoint or
a bound of the FOMC's target range. Fed Funds futures settle on the average EFFR, which usually
differs from the midpoint. With EFFR at 4.33% and no move priced, the 4.375% midpoint can give a
45% chance of a cut; the figure depends on the meeting date.

A new target takes effect the day after the meeting, so the contract for the following
month settles entirely at the new rate. When `next_month_futures_price` is supplied and at most
10 days of the month are left after the meeting, it is the only price used. Otherwise the
post-meeting rate is backed out of the meeting month's own contract, which multiplies any noise
in the price by `days in month / days left`. For a meeting on the 30th, half a basis point
becomes 15.5bp. A meeting on the last day of the month fails without the next month's price.

The price can normally be supplied every time. When the following month has a meeting too, its
average mixes two decisions, but meetings are usually at least six weeks apart. That case then
only follows a meeting with more than 10 days left, where the meeting month's own contract is
reliable and is used instead. If two meetings are closer (20 September and 25 October 2006),
leave the price out or use the cumulative function with both meetings.

A result also fails when:
- a date is unset or the meeting is before `valuation_date`. A meeting on that day counts as
  ahead
- the current target rate, the rate implied by the price used, or the post-meeting rate is not
  between -10% and 50%
- the implied move is more than 5 percentage points

On failure both probabilities are 0 and `implied_rate_post` equals `current_target_rate`.
`implied_rate_from_ff_futures` applies the same range to a single price, and throws.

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

`next_month_futures_prices` is empty or parallel to `meetings`. A price for a month in which
another of the `meetings` falls is never used. Each meeting starts from the rate implied after
the previous one. A meeting that fails, including one before `valuation_date`, leaves the rate
path and the totals unchanged, so `current_target_rate` (again the EFFR) must already reflect
past meetings. The year-end totals cover meetings in the valuation date's calendar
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
