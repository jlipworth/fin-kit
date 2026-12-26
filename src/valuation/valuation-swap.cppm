/// @file valuation-swap.cppm
/// @brief Interest rate swap valuation using QuantLib
///
/// Provides swap pricing, par rate calculation, and risk metrics.
///
/// Error handling: functions returning a struct never throw and report failure via
/// `success` / `error_message`; functions returning bare numbers throw.

module;

#include <cmath>
#include <exception>
#include <optional>
#include <ql/quantlib.hpp>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <vector>

export module finkit.valuation:swap;

import finkit.types;

export namespace finkit::valuation {

using std::optional;
using std::string;
using std::vector;

namespace ql = QuantLib;

using finkit::types::Currency;
using finkit::types::OvernightIndex;

/// Swap valuation result
struct SwapValuation {
    double npv{0.0};              // Net present value
    double par_rate{0.0};         // Fair fixed rate (decimal)
    double fixed_leg_bpv{0.0};    // Fixed leg NPV change for +1bp on the fixed rate
    double floating_leg_bpv{0.0}; // Floating leg NPV change for +1bp on the floating spread
    double dv01{0.0};             // NPV change for a +1bp parallel zero-curve shift
                                  // (positive for a payer, negative for a receiver)
    double fixed_leg_npv{0.0};
    double floating_leg_npv{0.0};
    ql::Date effective_date;
    ql::Date maturity_date;

    bool success{true}; // False if valuation failed; the measures are then all 0.0
    string error_message;
};

/// OIS swap specification
struct OISSwapSpec {
    Currency currency{Currency::USD};
    OvernightIndex index{OvernightIndex::SOFR}; // Must be the currency's OIS index
    double notional{1000000.0};                 // Positive; direction is set by pay_fixed
    double fixed_rate{0.0};                     // As decimal (0.05 = 5%)
    int tenor_years{0};                         // Tenor in years
    bool pay_fixed{true};                       // True = pay fixed, receive float
};

/// Get QuantLib overnight index
auto get_ql_overnight_index(OvernightIndex idx, const ql::Handle<ql::YieldTermStructure>& curve)
    -> ql::ext::shared_ptr<ql::OvernightIndex> {
    return finkit::types::make_overnight_index(idx, curve);
}

/// Get calendar for currency
auto get_calendar(Currency ccy) -> ql::Calendar {
    return finkit::types::get_convention(ccy).calendar;
}

/// Get day counter for currency OIS
auto get_ois_day_counter(Currency ccy) -> ql::DayCounter {
    return finkit::types::get_convention(ccy).day_count;
}

} // namespace finkit::valuation

// Implementation details (not exported)
namespace finkit::valuation::detail {

/// Index and engine for one currency on one pair of curves, reusable across swaps.
/// While it lives, the index has no fixings from the valuation date on: a swap starting that
/// day would otherwise use a rate that is only published later.
class OISPricer {
public:
    OISPricer(Currency currency, OvernightIndex index,
              const ql::Handle<ql::YieldTermStructure>& forecast_curve,
              const ql::Handle<ql::YieldTermStructure>& discount_curve,
              const ql::Date& valuation_date)
        : settlement_days_(finkit::types::get_convention(currency).ois_settlement_days),
          index_(finkit::types::make_overnight_index(index, forecast_curve)),
          known_fixings_(*index_, valuation_date),
          engine_(ql::ext::make_shared<ql::DiscountingSwapEngine>(discount_curve)) {
        if (finkit::types::get_convention(currency).ois_index != index) {
            throw std::invalid_argument(fmt::format("Overnight index {} does not match currency {}",
                                                    index_->name(),
                                                    finkit::types::currency_to_string(currency)));
        }
    }

    /// Spot-starting swap with annual payments, settled per the currency's convention.
    /// Fixed-leg day count and all calendars follow the overnight index.
    [[nodiscard]] auto
    make_swap(int tenor_years, double fixed_rate, double notional,
              bool pay_fixed) const -> ql::ext::shared_ptr<ql::OvernightIndexedSwap> {
        if (tenor_years <= 0) {
            throw std::invalid_argument(
                fmt::format("Swap tenor must be positive, got {}Y", tenor_years));
        }
        if (!(notional > 0.0 && std::isfinite(notional))) {
            throw std::invalid_argument(
                fmt::format("Swap notional must be positive and finite, got {}", notional));
        }
        if (!std::isfinite(fixed_rate)) {
            throw std::invalid_argument(
                fmt::format("Swap fixed rate must be finite, got {}", fixed_rate));
        }
        return ql::MakeOIS(ql::Period(tenor_years, ql::Years), index_, fixed_rate)
            .withType(pay_fixed ? ql::Swap::Payer : ql::Swap::Receiver)
            .withNominal(notional)
            .withSettlementDays(static_cast<ql::Natural>(settlement_days_))
            .withPricingEngine(engine_);
    }

    [[nodiscard]] auto make_swap(const OISSwapSpec& spec) const {
        return make_swap(spec.tenor_years, spec.fixed_rate, spec.notional, spec.pay_fixed);
    }

private:
    int settlement_days_;
    ql::ext::shared_ptr<ql::OvernightIndex> index_;
    finkit::types::ScopedIndexFixings known_fixings_;
    ql::ext::shared_ptr<ql::PricingEngine> engine_;
};

/// The curve shifted up in parallel by 1bp (continuously compounded zero rates)
[[nodiscard]] auto shift_up_1bp(const ql::Handle<ql::YieldTermStructure>& curve)
    -> ql::Handle<ql::YieldTermStructure> {
    if (curve.empty()) {
        throw std::invalid_argument("Swap valuation requires a yield curve");
    }
    const ql::Handle<ql::Quote> spread(ql::ext::make_shared<ql::SimpleQuote>(0.0001));
    return ql::Handle<ql::YieldTermStructure>(
        ql::ext::make_shared<ql::ZeroSpreadedTermStructure>(curve, spread));
}

} // namespace finkit::valuation::detail

export namespace finkit::valuation {

/// Value an OIS swap
/// @param spec Swap specification
/// @param forecast_curve Curve for projecting floating rates
/// @param discount_curve Curve for discounting (usually same as forecast for OIS)
/// @param valuation_date Valuation date
/// @return SwapValuation with NPV and risk metrics; check `success`
[[nodiscard]] auto value_ois_swap(const OISSwapSpec& spec,
                                  const ql::Handle<ql::YieldTermStructure>& forecast_curve,
                                  const ql::Handle<ql::YieldTermStructure>& discount_curve,
                                  const ql::Date& valuation_date) -> SwapValuation {
    try {
        const finkit::types::ScopedEvaluationDate evaluation_date(valuation_date);

        const detail::OISPricer pricer(spec.currency, spec.index, forecast_curve, discount_curve,
                                       valuation_date);
        const detail::OISPricer shifted_pricer(
            spec.currency, spec.index, detail::shift_up_1bp(forecast_curve),
            detail::shift_up_1bp(discount_curve), valuation_date);
        const auto swap = pricer.make_swap(spec);

        SwapValuation result;
        result.effective_date = swap->startDate();
        result.maturity_date = swap->maturityDate();
        result.npv = swap->NPV();
        result.fixed_leg_npv = swap->fixedLegNPV();
        result.floating_leg_npv = swap->overnightLegNPV();
        result.par_rate = swap->fairRate();
        result.fixed_leg_bpv = swap->fixedLegBPS();
        result.floating_leg_bpv = swap->overnightLegBPS();
        result.dv01 = shifted_pricer.make_swap(spec)->NPV() - result.npv;
        return result;

    } catch (const std::exception& e) {
        spdlog::warn("OIS swap valuation failed for {}Y tenor: {}", spec.tenor_years, e.what());
        SwapValuation failed;
        failed.success = false;
        failed.error_message = e.what();
        return failed;
    }
}

/// Generate par swap curve
/// @param tenors Vector of tenors in years
/// @param forecast_curve Projection curve
/// @param discount_curve Discount curve
/// @param currency Currency for conventions
/// @param index Overnight index
/// @param valuation_date Valuation date
/// @return Vector of par rates corresponding to tenors
/// @throws std::exception if any tenor cannot be priced
[[nodiscard]] auto par_swap_curve(const vector<int>& tenors,
                                  const ql::Handle<ql::YieldTermStructure>& forecast_curve,
                                  const ql::Handle<ql::YieldTermStructure>& discount_curve,
                                  Currency currency, OvernightIndex index,
                                  const ql::Date& valuation_date) -> vector<double> {
    const finkit::types::ScopedEvaluationDate evaluation_date(valuation_date);
    const detail::OISPricer pricer(currency, index, forecast_curve, discount_curve, valuation_date);

    vector<double> rates;
    rates.reserve(tenors.size());
    for (const int tenor : tenors) {
        rates.push_back(pricer.make_swap(tenor, 0.0, 1.0, true)->fairRate());
    }
    return rates;
}

/// Generate par swap curve, projecting and discounting on a single curve
[[nodiscard]] auto par_swap_curve(const vector<int>& tenors,
                                  const ql::Handle<ql::YieldTermStructure>& curve,
                                  Currency currency, OvernightIndex index,
                                  const ql::Date& valuation_date) -> vector<double> {
    return par_swap_curve(tenors, curve, curve, currency, index, valuation_date);
}

/// Calculate par swap rate for given tenor
/// @param tenor_years Swap tenor in years
/// @param forecast_curve Projection curve
/// @param discount_curve Discount curve
/// @param currency Currency for conventions
/// @param index Overnight index
/// @param valuation_date Valuation date
/// @return Par swap rate as decimal
/// @throws std::exception if the swap cannot be priced
[[nodiscard]] auto par_swap_rate(int tenor_years,
                                 const ql::Handle<ql::YieldTermStructure>& forecast_curve,
                                 const ql::Handle<ql::YieldTermStructure>& discount_curve,
                                 Currency currency, OvernightIndex index,
                                 const ql::Date& valuation_date) -> double {
    return par_swap_curve({tenor_years}, forecast_curve, discount_curve, currency, index,
                          valuation_date)
        .front();
}

/// Calculate DV01 for a swap portfolio
/// @param swaps Swap specs (with current fixed rates), all in one currency
/// @param curve That currency's yield curve
/// @param valuation_date Valuation date
/// @return Portfolio NPV change for a +1bp parallel zero-curve shift, in that currency
/// @throws std::invalid_argument if the swaps mix currencies
/// @throws std::exception if any swap cannot be priced, rather than omitting its risk
[[nodiscard]] auto portfolio_dv01(const vector<OISSwapSpec>& swaps,
                                  const ql::Handle<ql::YieldTermStructure>& curve,
                                  const ql::Date& valuation_date) -> double {
    if (swaps.empty()) {
        return 0.0;
    }

    // One curve cannot price several currencies, nor can their risks be added
    const Currency currency = swaps.front().currency;
    const OvernightIndex index = swaps.front().index;
    for (const auto& spec : swaps) {
        if (spec.currency != currency) {
            throw std::invalid_argument(
                fmt::format("Portfolio DV01 requires a single currency, got {} and {}",
                            finkit::types::currency_to_string(currency),
                            finkit::types::currency_to_string(spec.currency)));
        }
        if (spec.index != index) {
            throw std::invalid_argument("Portfolio DV01 requires a single overnight index");
        }
    }

    const finkit::types::ScopedEvaluationDate evaluation_date(valuation_date);
    const auto shifted_curve = detail::shift_up_1bp(curve);
    const detail::OISPricer pricer(currency, index, curve, curve, valuation_date);
    const detail::OISPricer shifted_pricer(currency, index, shifted_curve, shifted_curve,
                                           valuation_date);

    double total_dv01 = 0.0;
    for (const auto& spec : swaps) {
        total_dv01 += shifted_pricer.make_swap(spec)->NPV() - pricer.make_swap(spec)->NPV();
    }
    return total_dv01;
}

} // namespace finkit::valuation
