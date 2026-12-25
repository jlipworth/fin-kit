module;

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <optional>
#include <ql/quantlib.hpp>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

export module finkit.basis;

import finkit.types;

// Implementation details (not exported)
namespace finkit::basis::detail {

namespace ql = QuantLib;

using finkit::types::TreasuryFuturesProduct;

/// Coupons per 100 face received over a holding period, before any reinvestment
struct InterimCoupons {
    double amount{0.0};     // sum(C_i)
    double amount_yrs{0.0}; // sum(C_i x d_i / 360), with d_i days from payment to delivery
};

/// Coupon dates after `settle_date` up to and including `delivery_date`
[[nodiscard]] auto interim_coupons(const finkit::types::Bond& bond, const ql::Date& settle_date,
                                   const ql::Date& delivery_date) -> InterimCoupons {
    InterimCoupons coupons;
    if (delivery_date <= settle_date) {
        return coupons;
    }

    const auto ql_bond = finkit::types::make_treasury_bond(
        bond.coupon, bond.maturity, bond.issue_date, bond.first_coupon_date, settle_date);
    for (const auto& cashflow : ql_bond.cashflows()) {
        const ql::Date pay_date = cashflow->date();
        if (pay_date <= settle_date || pay_date > delivery_date) {
            continue;
        }
        // Skip the redemption, which is not a coupon
        if (ql::ext::dynamic_pointer_cast<ql::Coupon>(cashflow)) {
            coupons.amount += cashflow->amount();
            coupons.amount_yrs +=
                cashflow->amount() * static_cast<double>(delivery_date - pay_date) / 360.0;
        }
    }
    return coupons;
}

[[nodiscard]] auto is_positive_finite(double value) -> bool {
    return std::isfinite(value) && value > 0.0;
}

/// Face value of one contract, from the product when the contract does not state it
[[nodiscard]] auto contract_face(const finkit::types::FuturesContract& futures) -> double {
    if (is_positive_finite(futures.notional)) {
        return futures.notional;
    }
    return futures.product == TreasuryFuturesProduct::TU ? 200'000.0 : 100'000.0;
}

/// Finite, positive and uncrossed
[[nodiscard]] auto is_valid_fx_quote(double mid, double bid, double ask) -> bool {
    return is_positive_finite(mid) && is_positive_finite(bid) && is_positive_finite(ask) &&
           bid <= ask;
}

/// Finite and uncrossed; negative rates are fine
[[nodiscard]] auto is_valid_rate_quote(const finkit::types::InterestRate& rate) -> bool {
    return std::isfinite(rate.rate_mid) && std::isfinite(rate.rate_bid) &&
           std::isfinite(rate.rate_ask) && rate.rate_bid <= rate.rate_ask;
}

} // namespace finkit::basis::detail

export namespace finkit::basis {

using std::optional;
using std::string;
using std::vector;

namespace ql = QuantLib;

// Re-export types for convenience
using finkit::types::BasisResult;
using finkit::types::Bond;
using finkit::types::CIPBasisResult;
using finkit::types::Currency;
using finkit::types::DeliverableBasket;
using finkit::types::DeliveryOptionValues;
using finkit::types::FuturesContract;
using finkit::types::FXForward;
using finkit::types::FXSpot;
using finkit::types::FXSwap;
using finkit::types::G10BasisSnapshot;
using finkit::types::InterestRate;
using finkit::types::RepoRate;
using finkit::types::TreasuryFuturesProduct;
using finkit::types::XCCYBasisSwap;

// Use types functions
using finkit::types::currency_to_string;
using finkit::types::g10_pairs;
using finkit::types::get_convention;
using finkit::types::string_to_currency;

// ============================================================================
// Treasury Bond Basis Calculations
// Reference: CME "Calculating U.S. Treasury Futures Conversion Factors"
// ============================================================================

/// CME conversion factor for Treasury futures (6% yield, semiannual compounding)
///
/// Time to maturity is measured in complete calendar months from the first day of
/// the delivery month, then rounded down to the nearest month for TU and FV or the
/// nearest quarter for TY, TN, US and WN. The product defaults to quarterly rounding.
///
/// Returns the unrounded factor; CME publishes it to four decimals. Returns 0.0 if
/// the bond has matured by `delivery_date`, since it cannot be delivered.
[[nodiscard]] auto
conversion_factor(double coupon, const ql::Date& maturity, const ql::Date& delivery_date,
                  TreasuryFuturesProduct product = TreasuryFuturesProduct::TY) -> double {
    if (maturity <= delivery_date) {
        return 0.0;
    }

    // The delivery month starts on the 1st, so the maturity's day of month never
    // leaves a partial month to subtract
    const int months =
        12 * (maturity.year() - delivery_date.year()) +
        (static_cast<int>(maturity.month()) - static_cast<int>(delivery_date.month()));

    const bool monthly_rounding =
        product == TreasuryFuturesProduct::TU || product == TreasuryFuturesProduct::FV;
    const int rounded_months = monthly_rounding ? months : (months / 3) * 3;

    const int n = rounded_months / 12;   // Whole years
    const int z = rounded_months % 12;   // Remaining months
    const int v = (z < 7) ? z : (z - 6); // Months to the next coupon

    constexpr double a = 1.0 / 1.03; // Semiannual discount factor at 6%

    // c: discounted principal, d: annuity of the semiannual coupons after the first
    const double c_term = std::pow(a, (z < 7) ? 2 * n : 2 * n + 1);
    const double d = (coupon / 0.06) * (1.0 - c_term);

    return std::pow(a, v / 6.0) * (coupon / 2.0 + c_term + d) - (coupon / 2.0) * (6.0 - v) / 6.0;
}

/// Calculate gross basis
/// Gross Basis = Clean Cash Price - (Futures Price x Conversion Factor)
[[nodiscard]] auto gross_basis(const Bond& bond, const FuturesContract& futures,
                               double cf) -> double {
    return bond.clean_price - futures.price * cf;
}

/// Convert basis to 32nds (standard quoting convention)
[[nodiscard]] constexpr auto to_32nds(double decimal_price) noexcept -> double {
    return decimal_price * 32.0;
}

/// Accrued interest per 100 face on `date`, from the bond's coupon schedule
[[nodiscard]] auto accrued_interest_at(const Bond& bond, const ql::Date& date) -> double {
    return finkit::types::make_treasury_bond(bond.coupon, bond.maturity, bond.issue_date,
                                             bond.first_coupon_date, date)
        .accruedAmount(date);
}

/// Coupons per 100 face received while holding from settlement to delivery.
///
/// Counts coupon dates after `settle_date` up to and including `delivery_date`,
/// each reinvested to delivery at `reinvestment_rate` (simple interest, ACT/360).
[[nodiscard]] auto interim_coupon_income(const Bond& bond, const ql::Date& settle_date,
                                         const ql::Date& delivery_date,
                                         double reinvestment_rate = 0.0) -> double {
    const auto coupons = detail::interim_coupons(bond, settle_date, delivery_date);
    return coupons.amount + reinvestment_rate * coupons.amount_yrs;
}

/// Implied repo rate (simple interest, ACT/360)
///
/// The rate r at which cash-and-carry breaks even, with the purchase price P financed for
/// d days and each coupon C_i reinvested for the d_i days from its payment to delivery:
///
///   P x (1 + r x d/360) = I + sum(C_i x (1 + r x d_i/360))
///   r = (I + sum(C_i) - P) / (P x d/360 - sum(C_i x d_i/360))
///
/// where I = Futures x CF + Accrued at delivery is the invoice price. It depends on no
/// external repo rate. Accrued at delivery is derived from the bond's schedule unless
/// supplied; the coupons always are, since their timing matters. Returns 0.0 when delivery
/// is not after settlement or the prices cannot define a rate (non-finite, or a
/// non-positive purchase price).
[[nodiscard]] auto
implied_repo_rate(const Bond& bond, const FuturesContract& futures, double cf,
                  const ql::Date& settle_date, const ql::Date& delivery_date,
                  optional<double> accrued_at_delivery = std::nullopt) -> double {
    const auto days = delivery_date - settle_date;
    const double purchase_price = bond.full_price();
    if (!(days > 0 && detail::is_positive_finite(purchase_price))) {
        return 0.0;
    }

    const auto coupons = detail::interim_coupons(bond, settle_date, delivery_date);
    const double financed = purchase_price * static_cast<double>(days) / 360.0 - coupons.amount_yrs;
    const double accrued =
        accrued_at_delivery ? *accrued_at_delivery : accrued_interest_at(bond, delivery_date);
    const double profit = futures.price * cf + accrued + coupons.amount - purchase_price;
    if (!(financed > 0.0 && std::isfinite(profit))) {
        return 0.0;
    }
    return profit / financed;
}

/// Carry to delivery: coupon carry minus financing cost, in price points
///
/// carry = (Accrued at delivery - Accrued at settlement + Coupons) - Financing
///
/// Positive when the position earns more than it costs to finance, so that
/// net basis = gross basis - carry. Accrued at delivery and interim coupons
/// (reinvested at `repo_rate`) are derived from the bond's schedule unless supplied.
[[nodiscard]] auto carry_cost(const Bond& bond, double repo_rate, const ql::Date& settle_date,
                              const ql::Date& delivery_date,
                              optional<double> interim_coupons = std::nullopt,
                              optional<double> accrued_at_delivery = std::nullopt) -> double {
    const auto days = delivery_date - settle_date;
    if (days <= 0) {
        return 0.0;
    }

    const double accrued =
        accrued_at_delivery ? *accrued_at_delivery : accrued_interest_at(bond, delivery_date);
    const double coupons = interim_coupons
                               ? *interim_coupons
                               : interim_coupon_income(bond, settle_date, delivery_date, repo_rate);

    // Take settlement accrued from the financed price, so a cached dirty price that
    // disagrees with accrued_interest cannot break the no-arbitrage identity
    const double accrued_at_settle = bond.full_price() - bond.clean_price;
    const double financing = bond.full_price() * repo_rate * static_cast<double>(days) / 360.0;

    return (accrued - accrued_at_settle + coupons) - financing;
}

/// Analyze a deliverable basket for a futures contract
///
/// Assumes delivery on the first delivery day, or on `settle_date` if later. Bonds
/// that cannot be analyzed (matured by delivery, or without a positive finite price) are
/// listed in `skipped_cusips` and left out of the ranking and summary statistics. Without
/// a positive finite futures price that is every bond.
[[nodiscard]] auto analyze_basket(const FuturesContract& futures, const vector<Bond>& bonds,
                                  const ql::Date& settle_date,
                                  double repo_rate) -> DeliverableBasket {
    DeliverableBasket basket;
    basket.futures = futures;
    basket.settle_date = settle_date;
    basket.analysis_date = settle_date;
    basket.repo_rate = repo_rate;
    basket.bonds.reserve(bonds.size());

    if (!detail::is_positive_finite(futures.price)) {
        spdlog::warn("Skipping {} basket: unusable futures price {}", futures.code, futures.price);
        for (const auto& bond : bonds) {
            basket.skipped_cusips.push_back(bond.cusip);
        }
        return basket;
    }

    const ql::Date delivery_date = std::max(settle_date, futures.first_delivery);

    for (const auto& bond : bonds) {
        try {
            if (bond.maturity <= delivery_date) {
                throw std::invalid_argument("bond matures on or before delivery");
            }
            // An unpriced bond would look infinitely cheap and win the ranking
            if (!detail::is_positive_finite(bond.clean_price) ||
                !detail::is_positive_finite(bond.full_price())) {
                throw std::invalid_argument("bond has no positive finite price");
            }

            BasisResult result;
            result.cusip = bond.cusip;
            result.futures_code = futures.code;

            result.conversion_factor = conversion_factor(bond.coupon, bond.maturity,
                                                         futures.first_delivery, futures.product);

            const double accrued_at_delivery = accrued_interest_at(bond, delivery_date);
            result.invoice_price = futures.price * result.conversion_factor + accrued_at_delivery;

            result.gross_basis = gross_basis(bond, futures, result.conversion_factor);
            result.gross_basis_32nds = to_32nds(result.gross_basis);

            result.coupon_income =
                interim_coupon_income(bond, settle_date, delivery_date, repo_rate);
            result.carry = carry_cost(bond, repo_rate, settle_date, delivery_date,
                                      result.coupon_income, accrued_at_delivery);

            // Net basis (BNOC)
            result.net_basis = result.gross_basis - result.carry;
            result.net_basis_32nds = to_32nds(result.net_basis);

            result.implied_repo =
                implied_repo_rate(bond, futures, result.conversion_factor, settle_date,
                                  delivery_date, accrued_at_delivery);

            // Contracts per $1M face = (Cash DV01 / Futures DV01) x ($1M / Contract face).
            // Futures DV01 is roughly CTD DV01 / CTD CF, so for the CTD the DV01 ratio is
            // its CF. Used for every bond as a simplification.
            result.hedge_ratio =
                result.conversion_factor * 1'000'000.0 / detail::contract_face(futures);

            // A NaN would break the strict weak ordering of the sort below
            if (!std::isfinite(result.net_basis)) {
                throw std::invalid_argument("non-finite net basis");
            }
            basket.bonds.push_back(std::move(result));
        } catch (const std::exception& e) {
            spdlog::warn("Skipping {} in {} basket: {}", bond.cusip, futures.code, e.what());
            basket.skipped_cusips.push_back(bond.cusip);
        }
    }

    if (basket.bonds.empty()) {
        return basket;
    }

    // Sort by net basis and assign ranks
    std::sort(basket.bonds.begin(), basket.bonds.end(),
              [](const BasisResult& a, const BasisResult& b) { return a.net_basis < b.net_basis; });

    double sum_basis = 0.0;
    for (std::size_t i = 0; i < basket.bonds.size(); ++i) {
        basket.bonds[i].ctd_rank = static_cast<int>(i + 1);
        sum_basis += basket.bonds[i].net_basis;
    }

    auto& ctd = basket.bonds.front();
    ctd.is_ctd = true;
    basket.ctd_cusip = ctd.cusip;
    basket.ctd_gross_basis_32nds = ctd.gross_basis_32nds;
    basket.ctd_net_basis_32nds = ctd.net_basis_32nds;
    basket.ctd_implied_repo = ctd.implied_repo;

    basket.min_net_basis = basket.bonds.front().net_basis;
    basket.max_net_basis = basket.bonds.back().net_basis;
    basket.avg_net_basis = sum_basis / static_cast<double>(basket.bonds.size());

    return basket;
}

// ============================================================================
// CIP Basis Calculations
// Reference: Du, Tepper, Verdelhan (2018)
// ============================================================================

/// Calculate CIP basis from FX forward and interest rates
///
/// CIP: F/S = (1 + r_quote x t_quote) / (1 + r_base x t_base), where each year
/// fraction uses its rate's `day_count`, or its currency's convention if that is empty.
/// Basis = implied_r_quote - actual_r_quote
///
/// Bid rates are what a lender earns and ask rates what a borrower pays. Returns
/// `is_valid == false` with zero measures when the inputs cannot define a basis:
/// - a non-positive tenor,
/// - a non-finite or crossed (bid > ask) quote, or a non-positive FX quote,
/// - a base rate with 1 + r x t <= 0,
/// - a forward or rate in a different currency from the spot's.
[[nodiscard]] auto calculate_cip_basis(const FXSpot& spot, const FXForward& forward,
                                       const InterestRate& rate_base,
                                       const InterestRate& rate_quote) -> CIPBasisResult {

    CIPBasisResult result;
    result.base = spot.base;
    result.quote = spot.quote;
    result.tenor = forward.tenor;
    result.start_date = spot.spot_date;
    result.end_date = forward.value_date;

    const auto year_fraction = [&](const InterestRate& rate, Currency currency) {
        const auto& day_count =
            rate.day_count.empty() ? get_convention(currency).day_count : rate.day_count;
        return day_count.yearFraction(spot.spot_date, forward.value_date);
    };
    const double t_base = year_fraction(rate_base, spot.base);
    const double t_quote = year_fraction(rate_quote, spot.quote);
    result.year_fraction = t_quote;

    result.fx_spot = spot.mid;
    result.fx_forward = forward.outright_mid;
    result.rate_base = rate_base.rate_mid;
    result.rate_quote = rate_quote.rate_mid;
    result.arb_direction = "none";

    const double r_q = rate_quote.rate_mid;
    const double base_growth = 1.0 + rate_base.rate_mid * t_base;

    const bool currencies_match = forward.base == spot.base && forward.quote == spot.quote &&
                                  rate_base.currency == spot.base &&
                                  rate_quote.currency == spot.quote;
    const bool quotes_usable = detail::is_valid_fx_quote(spot.mid, spot.bid, spot.ask) &&
                               detail::is_valid_fx_quote(forward.outright_mid, forward.outright_bid,
                                                         forward.outright_ask) &&
                               detail::is_valid_rate_quote(rate_base) &&
                               detail::is_valid_rate_quote(rate_quote);
    const bool growth_positive = t_base > 0.0 && t_quote > 0.0 && base_growth > 0.0 &&
                                 1.0 + rate_base.rate_bid * t_base > 0.0 &&
                                 1.0 + rate_base.rate_ask * t_base > 0.0;
    if (!currencies_match || !quotes_usable || !growth_positive) {
        return result;
    }
    result.is_valid = true;

    // Theoretical forward (CIP condition)
    result.theoretical_forward = spot.mid * (1.0 + r_q * t_quote) / base_growth;

    // Quote rate earned by swapping into base, investing there and swapping back
    const auto implied_quote_rate = [&](double fwd, double spot_rate, double base_rate) {
        return ((fwd / spot_rate) * (1.0 + base_rate * t_base) - 1.0) / t_quote;
    };

    // CIP basis = implied - actual
    result.annualized_basis =
        implied_quote_rate(forward.outright_mid, spot.mid, rate_base.rate_mid) - r_q;
    result.cip_basis_bps = result.annualized_basis * 10000.0;

    // Synthetic quote lending: buy base at spot ask, lend it at the base bid, sell it
    // forward at the forward bid. Funded by borrowing quote at the ask.
    const double implied_bid =
        implied_quote_rate(forward.outright_bid, spot.ask, rate_base.rate_bid);
    // Synthetic quote borrowing: borrow base at the ask, sell it at spot bid, buy it
    // back at the forward ask. The proceeds are lent in quote at the bid.
    const double implied_ask =
        implied_quote_rate(forward.outright_ask, spot.bid, rate_base.rate_ask);

    result.basis_bid = (implied_bid - rate_quote.rate_ask) * 10000.0;
    result.basis_ask = (implied_ask - rate_quote.rate_bid) * 10000.0;
    result.round_trip_cost_bps = result.basis_ask - result.basis_bid;

    // 1bp on 1M is 100 per year, earned over the tenor
    if (result.basis_bid > 0.0) {
        result.is_exploitable = true;
        result.arb_direction = "borrow_quote_lend_base";
        result.arb_pnl_per_million = result.basis_bid * 100.0 * t_quote;
    } else if (result.basis_ask < 0.0) {
        result.is_exploitable = true;
        result.arb_direction = "borrow_base_lend_quote";
        result.arb_pnl_per_million = -result.basis_ask * 100.0 * t_quote;
    }

    return result;
}

/// Calculate CIP basis from FX swap
[[nodiscard]] auto calculate_cip_basis(const FXSwap& swap, const InterestRate& rate_base,
                                       const InterestRate& rate_quote) -> CIPBasisResult {

    // Convert FX swap to spot + forward
    FXSpot spot;
    spot.base = swap.base;
    spot.quote = swap.quote;
    spot.mid = swap.spot_rate;
    spot.bid = swap.spot_rate; // Simplified
    spot.ask = swap.spot_rate;
    spot.spot_date = swap.near_date;

    FXForward forward;
    forward.base = swap.base;
    forward.quote = swap.quote;
    forward.outright_mid = swap.spot_rate + swap.forward_points;
    forward.outright_bid = forward.outright_mid;
    forward.outright_ask = forward.outright_mid;
    forward.value_date = swap.far_date;

    return calculate_cip_basis(spot, forward, rate_base, rate_quote);
}

/// Synthetic domestic funding rate via a cross-currency basis swap
///
/// `domestic_ois_rate` and the result are both in the swap's quote (USD) currency.
/// Borrow the base currency at its OIS rate and swap the proceeds into quote: the swap
/// pays us the base floating leg and we pay the quote floating leg.
/// - Spread on the base leg: we receive base OIS + b, so the cost is domestic OIS - b.
/// - Spread on the quote leg: we pay domestic OIS + b.
///
/// A negative basis on the base leg therefore makes synthetic USD dearer than OIS,
/// matching a positive `cip_basis_bps`. The conversion of b between the two currencies'
/// annuities is ignored.
[[nodiscard]] auto implied_funding_rate(const XCCYBasisSwap& xccy,
                                        double domestic_ois_rate) -> double {
    const double spread = xccy.basis_spread / 10000.0;
    return xccy.spread_on_base_leg ? domestic_ois_rate - spread : domestic_ois_rate + spread;
}

/// Analyze CIP basis across all G10 USD pairs for a given tenor
/// Pairs with missing or unusable quotes (see `calculate_cip_basis`) are left out of the
/// snapshot
[[nodiscard]] auto analyze_g10_basis(const ql::Date& as_of, const string& tenor,
                                     const vector<FXSpot>& spots, const vector<FXForward>& forwards,
                                     const vector<InterestRate>& rates,
                                     const InterestRate& usd_rate) -> G10BasisSnapshot {

    G10BasisSnapshot snapshot;
    snapshot.as_of = as_of;
    snapshot.tenor = tenor;

    for (const auto& [base_ccy, quote_ccy] : g10_pairs()) {
        // Find matching spot
        auto spot_it = std::find_if(spots.begin(), spots.end(), [&](const FXSpot& s) {
            return s.base == base_ccy && s.quote == quote_ccy;
        });
        if (spot_it == spots.end())
            continue;

        // Find matching forward for tenor
        auto fwd_it = std::find_if(forwards.begin(), forwards.end(), [&](const FXForward& f) {
            return f.base == base_ccy && f.quote == quote_ccy && f.tenor == tenor;
        });
        if (fwd_it == forwards.end())
            continue;

        // Find matching base currency rate
        auto rate_it = std::find_if(rates.begin(), rates.end(), [&](const InterestRate& r) {
            return r.currency == base_ccy && r.tenor == tenor;
        });
        if (rate_it == rates.end())
            continue;

        auto result = calculate_cip_basis(*spot_it, *fwd_it, *rate_it, usd_rate);
        if (!result.is_valid) {
            spdlog::warn("Skipping {}{} {} CIP basis: unusable quotes",
                         currency_to_string(base_ccy), currency_to_string(quote_ccy), tenor);
            continue;
        }
        snapshot.basis_by_pair.push_back(std::move(result));
    }

    const auto& pairs = snapshot.basis_by_pair;
    if (pairs.empty()) {
        return snapshot;
    }

    const auto [cheapest, richest] = std::minmax_element(
        pairs.begin(), pairs.end(), [](const CIPBasisResult& a, const CIPBasisResult& b) {
            return a.cip_basis_bps < b.cip_basis_bps;
        });
    const auto pair_name = [](const CIPBasisResult& pair) {
        return currency_to_string(pair.base) + currency_to_string(pair.quote);
    };
    snapshot.cheapest_pair = pair_name(*cheapest);
    snapshot.richest_pair = pair_name(*richest);

    const auto count = static_cast<double>(pairs.size());
    double sum = 0.0;
    for (const auto& pair : pairs) {
        sum += pair.cip_basis_bps;
    }
    snapshot.avg_basis_bps = sum / count;

    // Center before squaring: E[x^2] - E[x]^2 cancels when the dispersion is small
    double sum_sq_dev = 0.0;
    for (const auto& pair : pairs) {
        const double deviation = pair.cip_basis_bps - snapshot.avg_basis_bps;
        sum_sq_dev += deviation * deviation;
    }
    snapshot.basis_dispersion = std::sqrt(sum_sq_dev / count);

    return snapshot;
}

// ============================================================================
// Index Futures Basis (Stub)
// ============================================================================

struct IndexBasisResult {
    string index_symbol; // e.g., "SPX"
    string futures_code; // e.g., "ESH5"
    double index_level{0.0};
    double futures_price{0.0};
    double theoretical_basis{0.0}; // Dividend-adjusted fair value
    double actual_basis{0.0};      // Market basis
    double mispricing_bps{0.0};
    double implied_financing_rate{0.0};
    double dividend_yield{0.0};
    int days_to_expiry{0};
};

/// Calculate index futures basis (SPX vs ES, NDX vs NQ, etc.)
/// TODO: Implement with proper dividend forecasting
auto calculate_index_basis(const string& /* index_symbol */, double /* index_level */,
                           const string& /* futures_code */, double /* futures_price */,
                           double /* risk_free_rate */, double /* dividend_yield */,
                           const ql::Date& /* settle_date */,
                           const ql::Date& /* expiry_date */) -> IndexBasisResult {
    spdlog::warn("calculate_index_basis: Not yet implemented");
    return {};
}

// ============================================================================
// ETF Basis (Stub)
// ============================================================================

struct ETFBasisResult {
    string etf_symbol; // e.g., "SPY"
    double etf_price{0.0};
    double nav{0.0}; // Net Asset Value
    double premium_discount_pct{0.0};
    double implied_tracking_error{0.0};
    bool is_significant{false}; // Outside normal bid-ask
};

/// Calculate ETF premium/discount vs NAV
/// TODO: Implement with proper NAV calculation
auto calculate_etf_basis(const string& /* etf_symbol */, double /* etf_price */,
                         double /* nav */) -> ETFBasisResult {
    spdlog::warn("calculate_etf_basis: Not yet implemented");
    return {};
}

// ============================================================================
// Delivery Option Valuation (Stub)
// See: docs/INPUT_REQUIREMENTS.md Section 1.5
// ============================================================================

/// TODO: Implement delivery option models
/// These require yield curve vol and potentially Monte Carlo
auto value_delivery_options(const DeliverableBasket& /* basket */,
                            const ql::Handle<ql::YieldTermStructure>& /* curve */,
                            double /* yield_vol */) -> DeliveryOptionValues {
    spdlog::warn("value_delivery_options: Not yet implemented");
    return DeliveryOptionValues{0.0, 0.0, 0.0, 0.0};
}

} // namespace finkit::basis
