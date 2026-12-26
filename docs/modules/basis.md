# finkit.basis Module

Basis calculations for Treasury bond futures, CIP arbitrage, and index futures.

## Overview

The `finkit.basis` module provides analytical tools for:
- Treasury bond basis: gross/net basis, implied repo, CTD determination
- CIP (Covered Interest Parity) basis: FX forward vs interest rate differentials
- Index futures basis and ETF premium/discount (stubs)

## Treasury Bond Basis

### Conversion Factor

```cpp
auto conversion_factor(double coupon, const ql::Date& maturity,
                       const ql::Date& delivery_date,
                       TreasuryFuturesProduct product = TreasuryFuturesProduct::TY) -> double;
```

CME conversion factor assuming 6% yield, semiannual compounding. Time to
maturity runs from the first day of the delivery month and is rounded down to
the month for TU and FV, or to the quarter for TY, TN, US and WN. Returns the
unrounded factor, or 0.0 if the bond has matured by `delivery_date`. CME publishes
the factor to four decimals and invoices on that, so round it before computing an
invoice; `analyze_basket` does.

### Basis Calculations

```cpp
auto gross_basis(const Bond& bond, const FuturesContract& futures, double cf) -> double;
constexpr auto to_32nds(double decimal_price) noexcept -> double;
auto accrued_interest_at(const Bond& bond, const ql::Date& date) -> double;
auto interim_coupon_income(const Bond& bond, const ql::Date& settle_date,
                           const ql::Date& delivery_date,
                           double reinvestment_rate = 0.0) -> double;
auto implied_repo_rate(const Bond& bond, const FuturesContract& futures, double cf,
                       const ql::Date& settle_date, const ql::Date& delivery_date,
                       optional<double> accrued_at_delivery = std::nullopt) -> double;
auto carry_cost(const Bond& bond, double repo_rate, const ql::Date& settle_date,
                const ql::Date& delivery_date,
                optional<double> interim_coupons = std::nullopt,
                optional<double> accrued_at_delivery = std::nullopt) -> double;
```

Accrued interest and interim coupons come from the bond's coupon schedule. Only the
interim coupons and the accrued at delivery can be supplied instead. Accrued at settlement
never is: `Bond::accrued_interest` and `dirty_price` are ignored, because an unset or
stale value would make the bond look cheap. Coupons count when paid after settlement, up
to and including delivery.

These functions throw `std::invalid_argument` on an unset date. `gross_basis` and
`carry_cost` also throw on a price that is not positive and finite.

**Implied repo** is the rate `r` (simple, ACT/360) at which cash-and-carry breaks
even. The purchase price `P` (clean price plus accrued at settlement) is financed for `d` days, and each coupon `C_i` is
reinvested at the same rate for the `d_i` days between its payment and delivery:

```
P x (1 + r x d/360) = I + sum(C_i x (1 + r x d_i/360))
r = (I + sum(C_i) - P) / (P x d/360 - sum(C_i x d_i/360))
I = Futures x CF + Accrued at delivery
```

It takes no market repo rate, so it can be compared with one. It returns 0.0
when delivery is not after settlement or the prices are unusable.

**Carry** is coupon carry minus financing, positive when the position earns more
than it costs. Interim coupons are reinvested at `repo_rate`. Net basis = gross
basis - carry, and is zero exactly when implied repo equals `repo_rate`.

### Basket Analysis

```cpp
auto analyze_basket(const FuturesContract& futures, const vector<Bond>& bonds,
                    const ql::Date& settle_date, double repo_rate) -> DeliverableBasket;
```

Analyzes all deliverable bonds for a futures contract:
- Calculates gross basis, net basis (BNOC), implied repo for each bond, using the
  conversion factor rounded to four decimals
- Ranks by net basis to determine CTD (cheapest-to-deliver)
- Provides summary statistics (min/max/avg net basis)
- Reports `hedge_ratio`, the futures contracts per $1M face of the cash bond:
  `CF x $1M / contract face`. This is a DV01 hedge for the CTD and an
  approximation for other bonds. The contract face is `futures.notional`, or the
  product's standard size ($200k for TU, $100k otherwise) if that is unset

Delivery is assumed on the first delivery day, or on `settle_date` if later.
`repo_rate` drives carry and net basis, but not implied repo.

Bonds that have matured by delivery, that fall outside the contract's `min_maturity_years` to
`max_maturity_years`, or whose clean price is not positive and finite, are listed in
`skipped_cusips` and not ranked. A maturity limit of 0.0 (the default), or a maximum above 100, is not applied, so pass
only deliverable bonds or set the limits. Limits on a note's original term are not checked. If the futures price is not positive and
finite, or the settlement or first delivery date is unset, every bond is skipped and
`ctd_cusip` is empty.

## CIP Basis

### Single Pair

```cpp
auto calculate_cip_basis(const FXSpot& spot, const FXForward& forward,
                         const InterestRate& rate_base,
                         const InterestRate& rate_quote) -> CIPBasisResult;

auto calculate_cip_basis(const FXSwap& swap, const InterestRate& rate_base,
                         const InterestRate& rate_quote) -> CIPBasisResult;
```

Returns `CIPBasisResult` with:
- `theoretical_forward` - CIP-implied forward rate
- `cip_basis_bps` - Implied minus actual quote-currency rate, in basis points
- `basis_bid`, `basis_ask` - Transaction-cost adjusted basis. An arbitrage exists
  when `basis_bid > 0` or `basis_ask < 0`
- `is_exploitable`, `arb_direction`, `arb_pnl_per_million`
- `is_valid` - False when the inputs cannot define a basis. All measures are then 0.0

Each rate accrues on its own `day_count`, or on its currency's convention if that
is empty. A rate read from a curve must use the same one: `forward_rate` defaults to ACT/360,
which is wrong by about 6bp for currencies on ACT/365, such as GBP, AUD and NOK, unless you
pass that day count to `forward_rate` or set it on the `InterestRate`.

The `FXSwap` overload takes `forward_points` in pips of the pair as quoted (see
`fx_pip_size` in [types.md](types.md)); for JPYUSD that is 0.000001. It assumes no FX
bid/ask spread.

Bid, ask and mid must all be populated. A result is invalid when:
- any spot, forward or rate field is NaN or infinite
- an FX quote is not positive, or any quote does not have bid <= mid <= ask. A mid
  without its bid and ask is therefore rejected
- the spot or forward date is unset
- the tenor is not positive, or `1 + r x t <= 0` for a base rate
- `forward.base`/`forward.quote` differ from the spot's, or `rate_base.currency`/
  `rate_quote.currency` differ from the pair's

### G10 Cross-Section

```cpp
auto analyze_g10_basis(const ql::Date& as_of, const string& tenor,
                       const vector<FXSpot>& spots,
                       const vector<FXForward>& forwards,
                       const vector<InterestRate>& rates,
                       const InterestRate& usd_rate) -> G10BasisSnapshot;
```

Analyzes CIP basis across the nine G10/USD pairs (EUR, GBP, JPY, CHF, AUD, CAD,
NZD, NOK and SEK), identifying richest/cheapest pairs and calculating dispersion.
Every pair is quoted as USD per unit of the other currency, including JPY. Pairs
with missing or invalid quotes are left out. The forwards, rates and `usd_rate` must all
carry the requested `tenor`; if `usd_rate` does not, the snapshot is empty.

### Cross-Currency Funding

```cpp
auto implied_funding_rate(const XCCYBasisSwap& xccy,
                          double domestic_ois_rate) -> double;
```

Cost of synthetic quote-currency (USD) funding: `domestic_ois_rate - basis` when
the spread is on the base leg, `domestic_ois_rate + basis` when it is on the quote
leg.

## Stub Functions

The following are not yet implemented:
- `calculate_index_basis` - SPX/ES, NDX/NQ basis
- `calculate_etf_basis` - ETF premium/discount vs NAV
- `value_delivery_options` - Quality, timing, end-of-month options

## Dependencies

- `finkit.types` - Bond, FX, and basis result types
- `QuantLib` - Date calculations

## Usage

```cpp
import finkit.basis;
import finkit.types;

using namespace finkit::basis;
using namespace finkit::types;

// Treasury basis analysis
FuturesContract ty_future{.code = "TYH5", .product = TreasuryFuturesProduct::TY,
                          .price = 110.5, /* ... */};
vector<Bond> deliverables = { /* ... */ };
auto basket = analyze_basket(ty_future, deliverables, settle_date, 0.05);

// CTD is first bond (lowest net basis); empty if nothing could be analyzed
if (!basket.bonds.empty()) {
    const auto& ctd = basket.bonds[0];
    double net_basis_32nds = ctd.net_basis_32nds;
    double implied_repo = ctd.implied_repo;
}

// CIP basis: bid, ask, mid, dates and currencies are all required
FXSpot eurusd{.base = Currency::EUR, .quote = Currency::USD,
              .mid = 1.0850, .bid = 1.0849, .ask = 1.0851, .spot_date = spot_date};
FXForward fwd{.base = Currency::EUR, .quote = Currency::USD, .tenor = "3M",
              .outright_mid = 1.0891, .outright_bid = 1.0889, .outright_ask = 1.0893,
              .value_date = forward_date};
InterestRate eur_rate{.currency = Currency::EUR, .tenor = "3M",
                      .rate_mid = 0.035, .rate_bid = 0.0349, .rate_ask = 0.0351};
InterestRate usd_rate{.currency = Currency::USD, .tenor = "3M",
                      .rate_mid = 0.05, .rate_bid = 0.0499, .rate_ask = 0.0501};

auto cip = calculate_cip_basis(eurusd, fwd, eur_rate, usd_rate);
if (cip.is_valid) {
    // cip.cip_basis_bps shows deviation from parity
}
```

## Related

- [types.md](types.md) - Bond, FX, and result type definitions
- [bootstrap.md](bootstrap.md) - Curve construction for rate inputs
- [INPUT_REQUIREMENTS.md](../INPUT_REQUIREMENTS.md) - Data requirements
