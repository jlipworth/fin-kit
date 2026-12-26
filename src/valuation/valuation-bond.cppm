/// @file valuation-bond.cppm
/// @brief Bond valuation using QuantLib
///
/// Provides bond pricing, yield calculations, and relative value analysis.
///
/// Error handling: functions returning a struct never throw and report failure via
/// `success` / `error_message`; functions returning bare numbers throw.

module;

#include <Eigen/Dense>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <optional>
#include <ql/quantlib.hpp>
#include <span>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

export module finkit.valuation:bond;

import finkit.types;

export namespace finkit::valuation {

using std::optional;
using std::span;
using std::string;
using std::vector;

namespace ql = QuantLib;

using finkit::types::Bond;
using finkit::types::Currency;

/// Bond valuation result
struct BondValuation {
    string cusip;
    double clean_price{0.0};
    double dirty_price{0.0};
    double accrued_interest{0.0};
    double yield_to_maturity{0.0}; // As decimal
    double modified_duration{0.0};
    double macaulay_duration{0.0};
    double convexity{0.0};
    double dv01{0.0};                // Dollar value of 1bp
    double spread_to_benchmark{0.0}; // Spread vs curve
    ql::Date settlement_date;

    bool success{true}; // False if valuation failed; only the identifying fields and any
                        // market clean price are then meaningful
    string error_message;
};

/// Relative value metrics for bond ranking
struct BondRelativeValue {
    string cusip;
    double z_spread{0.0};          // Zero-volatility spread, in bps (already earned in carry)
    double oas{0.0};               // Option-adjusted spread (for callables)
    double carry{0.0};             // Return over repo at unchanged yield, in price points
    double roll_down{0.0};         // Roll-down return over the horizon, in price points
    double score_bps{0.0};         // Carry + roll-down, in annualized bps of the dirty price
    double rich_cheap_zscore{0.0}; // Relative to sector
    int rank{0};                   // 1 = most attractive, 0 = not ranked (failed)

    bool success{true};
    string error_message;
};

/// Build QuantLib FixedRateBond from our Bond type
/// @param as_of Only used when the issue date is unset: accrual then starts at the last
///              regular coupon date on or before this date
[[nodiscard]] auto make_ql_bond(const Bond& bond,
                                const ql::Date& as_of = ql::Date()) -> ql::FixedRateBond {
    return finkit::types::make_treasury_bond(bond.coupon, bond.maturity, bond.issue_date,
                                             bond.first_coupon_date, as_of);
}

} // namespace finkit::valuation

// Implementation details (not exported). These take an already built QuantLib bond so
// that ranking a universe builds each one once. Callers must hold a
// ScopedEvaluationDate on the settlement date.
namespace finkit::valuation::detail {

[[nodiscard]] auto yield_day_counter() -> const ql::DayCounter& {
    static const ql::DayCounter day_counter = ql::ActualActual(ql::ActualActual::Bond);
    return day_counter;
}

[[nodiscard]] auto clean_quote(double price) -> ql::Bond::Price {
    return {price, ql::Bond::Price::Clean};
}

/// Yield and risk measures at the result's clean price
void fill_yield_metrics(BondValuation& result, const ql::FixedRateBond& ql_bond) {
    const auto& settlement_date = result.settlement_date;
    result.yield_to_maturity = ql_bond.yield(clean_quote(result.clean_price), yield_day_counter(),
                                             ql::Compounded, ql::Semiannual, settlement_date);

    const ql::InterestRate yield_rate(result.yield_to_maturity, yield_day_counter(), ql::Compounded,
                                      ql::Semiannual);
    result.macaulay_duration =
        ql::BondFunctions::duration(ql_bond, yield_rate, ql::Duration::Macaulay, settlement_date);
    result.modified_duration =
        ql::BondFunctions::duration(ql_bond, yield_rate, ql::Duration::Modified, settlement_date);
    result.convexity = ql::BondFunctions::convexity(ql_bond, yield_rate, settlement_date);

    // DV01: dollar value of 1bp yield change
    result.dv01 = result.modified_duration * result.dirty_price / 10000.0;
}

[[nodiscard]] auto value_bond(const string& cusip, ql::FixedRateBond& ql_bond,
                              const ql::ext::shared_ptr<ql::PricingEngine>& engine,
                              const ql::Date& settlement_date) -> BondValuation {
    BondValuation result;
    result.cusip = cusip;
    result.settlement_date = settlement_date;

    ql_bond.setPricingEngine(engine);
    result.dirty_price = ql_bond.dirtyPrice();
    result.clean_price = ql_bond.cleanPrice();
    result.accrued_interest = ql_bond.accruedAmount(settlement_date);
    fill_yield_metrics(result, ql_bond);
    return result;
}

/// Valuation at a quoted clean price, with accrued interest from the bond's schedule
[[nodiscard]] auto value_from_price(const string& cusip, const ql::FixedRateBond& ql_bond,
                                    double clean_price,
                                    const ql::Date& settlement_date) -> BondValuation {
    finkit::types::require_price(clean_price, "Bond clean price");
    BondValuation result;
    result.cusip = cusip;
    result.settlement_date = settlement_date;
    result.clean_price = clean_price;
    result.accrued_interest = ql_bond.accruedAmount(settlement_date);
    result.dirty_price = clean_price + result.accrued_interest;
    fill_yield_metrics(result, ql_bond);
    return result;
}

/// See calculate_carry()
[[nodiscard]] auto carry(const BondValuation& valuation, const ql::FixedRateBond& ql_bond,
                         double repo_rate, int horizon_days) -> double {
    const ql::Date horizon_date = valuation.settlement_date + horizon_days;
    if (horizon_days < 0 || horizon_date >= ql_bond.maturityDate()) {
        throw std::invalid_argument("Carry horizon must end before maturity");
    }

    double coupons = 0.0;
    for (const auto& cashflow : ql_bond.cashflows()) {
        if (cashflow->date() > valuation.settlement_date && cashflow->date() <= horizon_date) {
            coupons += cashflow->amount();
        }
    }

    // Both prices come from the yield, so the solver's tolerance cancels
    const ql::InterestRate yield_rate(valuation.yield_to_maturity, yield_day_counter(),
                                      ql::Compounded, ql::Semiannual);
    const double price_change =
        ql::BondFunctions::dirtyPrice(ql_bond, yield_rate, horizon_date) -
        ql::BondFunctions::dirtyPrice(ql_bond, yield_rate, valuation.settlement_date);
    const double financing =
        valuation.dirty_price * repo_rate * static_cast<double>(horizon_days) / 360.0;
    return price_change + coupons - financing;
}

[[nodiscard]] auto z_spread(double clean_price, const ql::FixedRateBond& ql_bond,
                            const ql::Handle<ql::YieldTermStructure>& discount_curve,
                            const ql::Date& settlement_date) -> double {
    // The solver would answer a missing price with a spread of over 1000%
    finkit::types::require_price(clean_price, "Bond clean price");
    return 10000.0 * ql::BondFunctions::zSpread(ql_bond, clean_quote(clean_price),
                                                discount_curve.currentLink(), yield_day_counter(),
                                                ql::Compounded, ql::Semiannual, settlement_date);
}

[[nodiscard]] auto failed_valuation(const Bond& bond, double clean_price,
                                    const ql::Date& settlement_date,
                                    const std::exception& error) -> BondValuation {
    BondValuation result;
    result.cusip = bond.cusip;
    result.clean_price = clean_price;
    result.settlement_date = settlement_date;
    result.success = false;
    result.error_message = error.what();
    return result;
}

} // namespace finkit::valuation::detail

export namespace finkit::valuation {

/// Value a single bond given a discount curve
/// @param bond Bond to value
/// @param discount_curve QuantLib yield term structure for discounting
/// @param settlement_date Settlement date for pricing
/// @return BondValuation with all metrics; check `success`
[[nodiscard]] auto value_bond(const Bond& bond,
                              const ql::Handle<ql::YieldTermStructure>& discount_curve,
                              const ql::Date& settlement_date) -> BondValuation {
    try {
        const finkit::types::ScopedEvaluationDate evaluation_date(settlement_date);
        auto ql_bond = make_ql_bond(bond, settlement_date);
        const auto engine = ql::ext::make_shared<ql::DiscountingBondEngine>(discount_curve);
        return detail::value_bond(bond.cusip, ql_bond, engine, settlement_date);
    } catch (const std::exception& e) {
        spdlog::warn("Bond valuation failed for {}: {}", bond.cusip, e.what());
        return detail::failed_valuation(bond, bond.clean_price, settlement_date, e);
    }
}

/// Value a bond using market clean price (for yield calculation)
/// @return BondValuation with all metrics; check `success`
[[nodiscard]] auto value_bond_from_price(const Bond& bond, double market_price,
                                         const ql::Date& settlement_date) -> BondValuation {
    try {
        const finkit::types::ScopedEvaluationDate evaluation_date(settlement_date);
        return detail::value_from_price(bond.cusip, make_ql_bond(bond, settlement_date),
                                        market_price, settlement_date);
    } catch (const std::exception& e) {
        spdlog::warn("Bond valuation from price failed for {}: {}", bond.cusip, e.what());
        return detail::failed_valuation(bond, market_price, settlement_date, e);
    }
}

/// Calculate Z-spread for a bond
/// @param bond Bond with market price
/// @param discount_curve Risk-free curve
/// @param settlement_date Settlement date
/// @return Z-spread in basis points
/// @throws std::exception if the clean price is not positive and finite, the settlement date
///         is unset, or the spread cannot be solved
[[nodiscard]] auto calculate_z_spread(const Bond& bond,
                                      const ql::Handle<ql::YieldTermStructure>& discount_curve,
                                      const ql::Date& settlement_date) -> double {
    const finkit::types::ScopedEvaluationDate evaluation_date(settlement_date);
    return detail::z_spread(bond.clean_price, make_ql_bond(bond, settlement_date), discount_curve,
                            settlement_date);
}

/// Calculate expected carry for a bond: its return over repo at an unchanged yield
///
/// carry = Dirty(t + h, y) - Dirty(t, y) + Coupons in (t, t + h] - Dirty(t) x repo x h/360
///
/// where y is the yield at the bond's clean price. The price change includes the pull to
/// par, so premium and discount bonds with the same yield carry the same per unit of price.
/// Accrued interest comes from the bond's schedule. Coupons are not reinvested.
/// @param bond Bond with market clean price
/// @param repo_rate Financing rate (decimal)
/// @param settlement_date Settlement date
/// @param horizon_days Horizon in days
/// @return Expected carry in price points
/// @throws std::exception if the price is unusable, the settlement date is unset, or the
///         horizon is negative or reaches maturity
[[nodiscard]] auto calculate_carry(const Bond& bond, double repo_rate,
                                   const ql::Date& settlement_date, int horizon_days) -> double {
    const finkit::types::ScopedEvaluationDate evaluation_date(settlement_date);
    const auto ql_bond = make_ql_bond(bond, settlement_date);
    const auto valuation =
        detail::value_from_price(bond.cusip, ql_bond, bond.clean_price, settlement_date);
    return detail::carry(valuation, ql_bond, repo_rate, horizon_days);
}

/// Calculate roll-down return on an unchanged curve
///
/// After the horizon the bond is priced off the point `horizon_days` before its maturity,
/// so roll-down = -duration x price x (zero(maturity - horizon) - zero(maturity)).
/// Positive on an upward-sloping curve, zero on a flat one.
/// @param valuation Current bond valuation
/// @param maturity Bond maturity date
/// @param curve Yield curve
/// @param horizon_days Roll horizon
/// @return Expected roll-down in price points
/// @throws std::exception if the valuation failed or has no settlement date, the horizon is
///         negative or reaches maturity, or the curve does not cover the maturity
[[nodiscard]] auto calculate_roll_down(const BondValuation& valuation, const ql::Date& maturity,
                                       const ql::Handle<ql::YieldTermStructure>& curve,
                                       int horizon_days) -> double {
    if (!valuation.success) {
        throw std::invalid_argument("Roll-down requires a successful bond valuation");
    }
    if (valuation.settlement_date == ql::Date()) {
        throw std::invalid_argument("Roll-down requires a settlement date");
    }
    if (horizon_days < 0 || maturity - horizon_days <= valuation.settlement_date) {
        throw std::invalid_argument("Roll-down horizon must end before maturity");
    }
    // The reference date of a curve can follow the evaluation date
    const finkit::types::ScopedEvaluationDate evaluation_date(valuation.settlement_date);

    // ACT/365F rather than ACT/ACT (Bond), which rounds long periods to whole months and
    // would swamp the small rate difference
    const auto zero_rate = [&](const ql::Date& date) {
        return curve->zeroRate(date, ql::Actual365Fixed(), ql::Compounded, ql::Semiannual).rate();
    };
    const double yield_change = zero_rate(maturity - horizon_days) - zero_rate(maturity);
    return -valuation.modified_duration * valuation.dirty_price * yield_change;
}

/// Rank bonds by relative value
///
/// Bonds are scored by their expected return over repo on an unchanged curve: carry plus
/// roll-down over a 30-day horizon, in annualized bps of the dirty price. The z-spread is
/// reported and drives `rich_cheap_zscore`, but is not added to the score: carry is earned
/// at the market yield, which already includes it.
///
/// Every measure uses the market clean price with accrued interest from the bond's
/// schedule; `accrued_interest` and a cached `dirty_price` are ignored.
/// @param bonds Vector of bonds with market clean prices
/// @param discount_curve Discount curve for valuation
/// @param settlement_date Settlement date
/// @param repo_rate Repo rate for carry calculation
/// @return Vector of BondRelativeValue sorted by attractiveness. Bonds that could not be
///         analyzed come last with `success == false` and rank 0. That is every bond if the
///         settlement date is unset.
[[nodiscard]] auto rank_bonds(span<const Bond> bonds,
                              const ql::Handle<ql::YieldTermStructure>& discount_curve,
                              const ql::Date& settlement_date,
                              double repo_rate) -> vector<BondRelativeValue> {
    constexpr int horizon_days = 30;

    optional<finkit::types::ScopedEvaluationDate> evaluation_date;
    if (settlement_date != ql::Date()) {
        evaluation_date.emplace(settlement_date);
    }

    vector<BondRelativeValue> results;
    results.reserve(bonds.size());

    for (const auto& bond : bonds) {
        BondRelativeValue rv;
        rv.cusip = bond.cusip;
        try {
            finkit::types::require_date(settlement_date, "Settlement date");
            const auto ql_bond = make_ql_bond(bond, settlement_date);
            const auto valuation =
                detail::value_from_price(bond.cusip, ql_bond, bond.clean_price, settlement_date);
            rv.z_spread =
                detail::z_spread(bond.clean_price, ql_bond, discount_curve, settlement_date);
            rv.carry = detail::carry(valuation, ql_bond, repo_rate, horizon_days);
            rv.roll_down =
                calculate_roll_down(valuation, bond.maturity, discount_curve, horizon_days);

            const double points_to_annual_bps =
                10000.0 / valuation.dirty_price * (365.0 / horizon_days);
            rv.score_bps = (rv.carry + rv.roll_down) * points_to_annual_bps;
            if (!std::isfinite(rv.score_bps)) {
                throw std::invalid_argument("Non-finite relative value score");
            }
        } catch (const std::exception& e) {
            spdlog::warn("Relative value failed for {}: {}", bond.cusip, e.what());
            rv = BondRelativeValue{};
            rv.cusip = bond.cusip;
            rv.success = false;
            rv.error_message = e.what();
        }
        results.push_back(std::move(rv));
    }

    // Best score first; failures last, in input order
    const auto first_failed = std::stable_partition(
        results.begin(), results.end(), [](const BondRelativeValue& rv) { return rv.success; });
    std::sort(results.begin(), first_failed,
              [](const BondRelativeValue& a, const BondRelativeValue& b) {
                  return a.score_bps > b.score_bps;
              });
    const auto ranked = static_cast<std::size_t>(first_failed - results.begin());
    if (ranked == 0) {
        return results;
    }

    // Z-scores of the z-spreads relative to the group, centered before squaring for
    // numerical stability
    Eigen::ArrayXd z_spreads(static_cast<Eigen::Index>(ranked));
    for (std::size_t i = 0; i < ranked; ++i) {
        results[i].rank = static_cast<int>(i + 1);
        z_spreads(static_cast<Eigen::Index>(i)) = results[i].z_spread;
    }
    const Eigen::ArrayXd centered = z_spreads - z_spreads.mean();
    const double std_dev = std::sqrt(centered.square().mean());
    if (std_dev > 1e-10) {
        for (std::size_t i = 0; i < ranked; ++i) {
            results[i].rich_cheap_zscore = centered(static_cast<Eigen::Index>(i)) / std_dev;
        }
    }

    return results;
}

} // namespace finkit::valuation
