module;

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <exception>
#include <optional>
#include <ql/quantlib.hpp>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

export module finkit.bootstrap;

import finkit.types;

// Implementation details (not exported)
namespace finkit::bootstrap::detail {

namespace ql = QuantLib;

using finkit::types::BootstrapResult;
using finkit::types::CurveConfig;

using RateHelpers = std::vector<ql::ext::shared_ptr<ql::RateHelper>>;

[[nodiscard]] auto make_quote(double value) -> ql::Handle<ql::Quote> {
    return ql::Handle<ql::Quote>(ql::ext::make_shared<ql::SimpleQuote>(value));
}

/// Par OIS helper with settlement, fixing and payments all on `calendar`
[[nodiscard]] auto make_ois_helper(
    double rate, const ql::Period& tenor, int settlement_days, const ql::Calendar& calendar,
    const ql::ext::shared_ptr<ql::OvernightIndex>& index) -> ql::ext::shared_ptr<ql::RateHelper> {
    return ql::ext::make_shared<ql::OISRateHelper>(
        static_cast<ql::Natural>(settlement_days), tenor, make_quote(rate), index,
        ql::Handle<ql::YieldTermStructure>(), // Discount on the curve being built
        false,                                // Telescopic value dates
        0,                                    // Payment lag
        ql::Following, ql::Annual,
        calendar,                                 // Payment calendar
        0 * ql::Days,                             // Forward start
        0.0,                                      // Overnight spread
        ql::Pillar::LastRelevantDate, ql::Date(), // Pillar
        ql::RateAveraging::Compound,
        ql::ext::nullopt, // End of month: QuantLib default
        ql::ext::nullopt, // Fixed payment frequency: as floating
        calendar,         // Fixed leg calendar
        ql::Null<ql::Natural>(), 0, false, ql::ext::shared_ptr<ql::FloatingRateCouponPricer>(),
        ql::DateGeneration::Backward,
        calendar); // Overnight calendar
}

/// Bootstrap, then rebuild the curve from its solved nodes.
///
/// A PiecewiseYieldCurve is lazy and its helpers derive their dates from the global
/// evaluation date, so returning one would let it re-bootstrap on the wrong dates as
/// soon as that global changes. The rebuilt curve depends only on its nodes.
template <class Traits, class Interpolator>
[[nodiscard]] auto
solve_curve(const ql::Date& reference_date, const RateHelpers& helpers,
            const ql::DayCounter& day_count, const ql::Calendar& calendar,
            const Interpolator& interpolator,
            std::vector<ql::Date>& pillars) -> ql::ext::shared_ptr<ql::YieldTermStructure> {
    using PiecewiseCurve = ql::PiecewiseYieldCurve<Traits, Interpolator>;

    // QuantLib's default search range for zero rates includes negative values, which
    // cannot be interpolated in log space
    constexpr bool log_zero_rates =
        std::is_same_v<Traits, ql::ZeroYield> && std::is_same_v<Interpolator, ql::LogLinear>;
    const double min_value = log_zero_rates ? 1e-10 : ql::Null<ql::Real>();
    PiecewiseCurve piecewise(
        reference_date, helpers, day_count, interpolator,
        typename PiecewiseCurve::bootstrap_type(ql::Null<ql::Real>(), min_value));
    // SR1 averages daily forwards, and the last one can end past a weekend month-end
    piecewise.enableExtrapolation();
    pillars = piecewise.dates();

    using FrozenCurve = typename Traits::template curve<Interpolator>::type;
    return ql::ext::make_shared<FrozenCurve>(pillars, piecewise.data(), day_count, calendar,
                                             interpolator);
}

template <class Traits>
[[nodiscard]] auto
solve_curve(const ql::Date& reference_date, const RateHelpers& helpers,
            const ql::DayCounter& day_count, const ql::Calendar& calendar,
            CurveConfig::Interpolation interpolation,
            std::vector<ql::Date>& pillars) -> ql::ext::shared_ptr<ql::YieldTermStructure> {
    switch (interpolation) {
    case CurveConfig::Interpolation::Linear:
        return solve_curve<Traits>(reference_date, helpers, day_count, calendar, ql::Linear(),
                                   pillars);
    case CurveConfig::Interpolation::LogLinear:
        if constexpr (std::is_same_v<Traits, ql::ForwardRate>) {
            // Needs an integral of the forward that QuantLib does not implement
            throw std::invalid_argument("Log-linear interpolation of forward rates is not "
                                        "supported; choose another interpolation");
        } else {
            return solve_curve<Traits>(reference_date, helpers, day_count, calendar,
                                       ql::LogLinear(), pillars);
        }
    case CurveConfig::Interpolation::Cubic:
        return solve_curve<Traits>(reference_date, helpers, day_count, calendar, ql::Cubic(),
                                   pillars);
    case CurveConfig::Interpolation::MonotonicCubic:
        return solve_curve<Traits>(reference_date, helpers, day_count, calendar,
                                   ql::Cubic(ql::CubicInterpolation::Kruger, true), pillars);
    }
    throw std::invalid_argument("Unknown curve interpolation");
}

/// Bootstrap the helpers as configured and report the curve at its pillars.
/// Zero rates use `config.compounding` (annual frequency where that applies);
/// forwards are instantaneous.
[[nodiscard]] auto build_curve(const ql::Date& reference_date, const RateHelpers& helpers,
                               const ql::DayCounter& day_count, const ql::Calendar& calendar,
                               const CurveConfig& config) -> BootstrapResult {
    BootstrapResult result;
    const auto solve = [&]<class Traits>() {
        return solve_curve<Traits>(reference_date, helpers, day_count, calendar,
                                   config.interpolation, result.pillar_dates);
    };
    switch (config.variable) {
    case CurveConfig::InterpolationVariable::DiscountFactors:
        result.curve = solve.template operator()<ql::Discount>();
        break;
    case CurveConfig::InterpolationVariable::ZeroRates:
        result.curve = solve.template operator()<ql::ZeroYield>();
        break;
    case CurveConfig::InterpolationVariable::ForwardRates:
        result.curve = solve.template operator()<ql::ForwardRate>();
        break;
    }
    if (!result.curve) {
        throw std::invalid_argument("Unknown curve interpolation variable");
    }

    for (const auto& date : result.pillar_dates) {
        result.discount_factors.push_back(result.curve->discount(date));
        result.zero_rates.push_back(
            result.curve->zeroRate(date, day_count, config.compounding, ql::Annual).rate());
        result.forward_rates.push_back(
            result.curve->forwardRate(date, date, day_count, ql::Continuous).rate());
    }
    result.success = true;
    return result;
}

} // namespace finkit::bootstrap::detail

export namespace finkit::bootstrap {

using std::optional;
using std::string;
using std::vector;

namespace ql = QuantLib;

// Re-export types for convenience
using finkit::types::BootstrapResult;
using finkit::types::Currency;
using finkit::types::CurveConfig;
using finkit::types::FOMCMeeting;
using finkit::types::OISQuote;
using finkit::types::OvernightIndex;
using finkit::types::SOFRFixing;
using finkit::types::SOFRFuture;
using finkit::types::SOFRFuturesType;

using finkit::types::get_convention;

// ============================================================================
// Utility: Parse tenor string to QuantLib Period
// ============================================================================

/// Parse tenor string like "1M", "3M", "1Y", "5Y" to QuantLib Period
/// Requires a positive count followed by exactly one unit (D, W, M or Y, any case)
[[nodiscard]] auto parse_tenor(const string& tenor) -> ql::Period {
    const char* const end = tenor.data() + tenor.size();
    int n = 0;
    const auto [unit, error] = std::from_chars(tenor.data(), end, n);
    if (error != std::errc{} || n <= 0 || end - unit != 1) {
        throw std::invalid_argument(fmt::format("Invalid tenor: '{}'", tenor));
    }

    switch (std::toupper(static_cast<unsigned char>(*unit))) {
    case 'D':
        return ql::Period(n, ql::Days);
    case 'W':
        return ql::Period(n, ql::Weeks);
    case 'M':
        return ql::Period(n, ql::Months);
    case 'Y':
        return ql::Period(n, ql::Years);
    default:
        throw std::invalid_argument(fmt::format("Unknown tenor unit: '{}'", tenor));
    }
}

// ============================================================================
// Curve Accessors
// ============================================================================

/// Forward rate between two dates
auto forward_rate(const ql::YieldTermStructure& curve, const ql::Date& start, const ql::Date& end,
                  ql::DayCounter day_count = ql::Actual360()) -> double {
    return curve.forwardRate(start, end, day_count, ql::Simple).rate();
}

/// Zero rate at a given date
auto zero_rate(const ql::YieldTermStructure& curve, const ql::Date& date,
               ql::DayCounter day_count = ql::Actual360()) -> double {
    return curve.zeroRate(date, day_count, ql::Continuous).rate();
}

/// Discount factor at a given date
auto discount_factor(const ql::YieldTermStructure& curve, const ql::Date& date) -> double {
    return curve.discount(date);
}

// ============================================================================
// SOFR Curve Bootstrapping
// Reference: QuantLib OvernightIndexedSwap documentation
// ============================================================================

/// Build SOFR curve from market instruments
/// Instrument priority: SOFR fixing -> SR1/SR3 futures -> OIS swaps
///
/// Futures are quoted by `price`; `convexity_adj` is the decimal futures-minus-forward
/// rate. SR1 settles to the simple average of daily rates, SR3 to the compounded rate.
[[nodiscard]] auto
bootstrap_sofr_curve(const vector<SOFRFixing>& fixings, const vector<SOFRFuture>& futures,
                     const vector<OISQuote>& swaps, const ql::Date& settle_date,
                     const CurveConfig& config = CurveConfig{}) -> BootstrapResult {
    BootstrapResult result;

    try {
        const finkit::types::ScopedEvaluationDate evaluation_date(settle_date);
        const auto& convention = get_convention(Currency::USD);
        const auto sofr = finkit::types::make_overnight_index(convention.ois_index);

        // Fixings are stored globally in QuantLib, so allow them to be re-supplied
        for (const auto& fixing : fixings) {
            if (fixing.fixing_date < settle_date) {
                sofr->addFixing(fixing.fixing_date, fixing.rate, true);
            }
        }

        detail::RateHelpers helpers;
        helpers.reserve(futures.size() + swaps.size());

        // Futures (short end)
        for (const auto& fut : futures) {
            const auto averaging = fut.type == SOFRFuturesType::SR1 ? ql::RateAveraging::Simple
                                                                    : ql::RateAveraging::Compound;
            helpers.push_back(ql::ext::make_shared<ql::OvernightIndexFutureRateHelper>(
                detail::make_quote(fut.price), fut.reference_start, fut.reference_end, sofr,
                detail::make_quote(fut.convexity_adj.value_or(0.0)), averaging));
        }

        // OIS swaps (long end)
        for (const auto& swap : swaps) {
            helpers.push_back(detail::make_ois_helper(swap.rate, parse_tenor(swap.tenor),
                                                      convention.ois_settlement_days,
                                                      convention.calendar, sofr));
        }

        if (helpers.empty()) {
            result.error_message = "No rate helpers provided";
            return result;
        }

        result = detail::build_curve(settle_date, helpers, config.day_count, convention.calendar,
                                     config);
        spdlog::info("SOFR curve bootstrapped with {} pillars", result.pillar_dates.size());

    } catch (const std::exception& e) {
        result = BootstrapResult{};
        result.error_message = fmt::format("Bootstrap failed: {}", e.what());
        spdlog::error("{}", result.error_message);
    }

    return result;
}

// ============================================================================
// Generic OIS Curve Bootstrapping
// Supports any currency with overnight index
// ============================================================================

/// Bootstrap OIS curve for any G10 currency
///
/// `day_count` is the curve's day count and takes precedence over `config.day_count`.
/// `calendar` drives swap settlement, fixing and payment dates; pass an empty
/// `ql::Calendar()` for the currency's standard one. The overnight index and settlement
/// lag come from the currency's convention.
[[nodiscard]] auto
bootstrap_ois_curve(const vector<OISQuote>& quotes, Currency currency,
                    const ql::DayCounter& day_count, const ql::Calendar& calendar,
                    const ql::Date& settle_date,
                    const CurveConfig& config = CurveConfig{}) -> BootstrapResult {
    BootstrapResult result;

    try {
        const finkit::types::ScopedEvaluationDate evaluation_date(settle_date);
        const auto& convention = get_convention(currency);
        const auto index = finkit::types::make_overnight_index(convention.ois_index);
        const ql::Calendar swap_calendar = calendar.empty() ? convention.calendar : calendar;

        if (quotes.empty()) {
            result.error_message = "No rate helpers provided";
            return result;
        }

        detail::RateHelpers helpers;
        helpers.reserve(quotes.size());
        for (const auto& quote : quotes) {
            helpers.push_back(detail::make_ois_helper(quote.rate, parse_tenor(quote.tenor),
                                                      convention.ois_settlement_days, swap_calendar,
                                                      index));
        }

        result = detail::build_curve(settle_date, helpers, day_count, swap_calendar, config);
        spdlog::info("OIS curve for {} bootstrapped with {} pillars",
                     finkit::types::currency_to_string(currency), result.pillar_dates.size());

    } catch (const std::exception& e) {
        result = BootstrapResult{};
        result.error_message = fmt::format("Bootstrap failed: {}", e.what());
        spdlog::error("{}", result.error_message);
    }

    return result;
}

// ============================================================================
// Central Bank Probability Calculations
// Reference: ZQ futures and Fed Funds futures pricing
// ============================================================================

/// Result of Fed probability calculation from futures
struct FedProbabilityResult {
    ql::Date meeting_date;
    double current_target_rate{0.0}; // Current Fed target rate
    double implied_rate_pre{0.0};    // Implied rate before meeting
    double implied_rate_post{0.0};   // Implied rate after meeting
    double expected_move_bps{0.0};   // Expected move in bps
    int days_to_meeting{0};
    int lower_move_bps{0};  // Lower 25bp bracket (floor)
    double prob_lower{0.0}; // Probability of lower bracket outcome
    int upper_move_bps{0};  // Upper 25bp bracket (lower + 25)
    double prob_upper{0.0}; // Probability of upper bracket outcome

    // False when the supplied futures carry no information about the meeting. The
    // post-meeting rate is then the current rate and both probabilities are 0.
    bool success{true};
    string error_message;
};

/// Calculate implied Fed rate from Fed Funds futures price
/// Price = 100 - average_rate_for_month
auto implied_rate_from_ff_futures(double futures_price) -> double {
    return (100.0 - futures_price) / 100.0;
}

/// Calculate Fed probabilities using the meeting month vs prior month approach
/// Requires:
/// - Fed Funds future for the meeting month
/// - Number of days until FOMC meeting in that month
/// - Current target rate
///
/// A new target takes effect the day after the meeting, so when the meeting falls on
/// the last day of the month its own contract settles entirely at the old rate. The
/// move is then read from `next_month_futures_price` (assuming no meeting in that
/// month); without it the result has `success == false`.
[[nodiscard]] auto calculate_fed_probability(
    double ff_futures_price, const ql::Date& meeting_date, double current_target_rate,
    const ql::Date& valuation_date,
    optional<double> next_month_futures_price = std::nullopt) -> FedProbabilityResult {
    FedProbabilityResult result;
    result.meeting_date = meeting_date;
    result.current_target_rate = current_target_rate;
    result.days_to_meeting = static_cast<int>(meeting_date - valuation_date);
    result.implied_rate_pre = current_target_rate;

    // Days up to and including the meeting (current rate) vs after it (new rate)
    const int days_in_month = ql::Date::endOfMonth(meeting_date).dayOfMonth();
    const int days_before = meeting_date.dayOfMonth();
    const int days_after = days_in_month - days_before;

    if (days_after > 0) {
        // implied_avg = (days_before * current_rate + days_after * post_rate) / days_in_month
        const double implied_avg = implied_rate_from_ff_futures(ff_futures_price);
        result.implied_rate_post =
            (implied_avg * days_in_month - days_before * current_target_rate) / days_after;
    } else if (next_month_futures_price) {
        result.implied_rate_post = implied_rate_from_ff_futures(*next_month_futures_price);
    } else {
        result.implied_rate_post = current_target_rate;
        result.success = false;
        result.error_message = "Month-end meeting: the next month's futures price is required";
        spdlog::warn("Fed probability: {}", result.error_message);
        return result;
    }

    // Calculate expected move
    result.expected_move_bps = (result.implied_rate_post - current_target_rate) * 10000.0;

    // Bracket the expected move between two adjacent 25bp outcomes
    const int lower = static_cast<int>(std::floor(result.expected_move_bps / 25.0)) * 25;
    const double p_upper = (result.expected_move_bps - lower) / 25.0;

    result.lower_move_bps = lower;
    result.upper_move_bps = lower + 25;
    result.prob_upper = p_upper;
    result.prob_lower = 1.0 - p_upper;

    return result;
}

/// Calculate cumulative Fed probabilities across multiple meetings
/// Uses the step-wise approach: each meeting probability depends on prior
struct CumulativeFedProbabilities {
    vector<FedProbabilityResult> by_meeting;
    // In 25bp increments, for meetings in the valuation date's calendar year only
    double total_expected_cuts_by_year_end{0.0};
    double total_expected_hikes_by_year_end{0.0};
    double implied_terminal_rate{0.0}; // After the last supplied meeting, any year
};

/// `next_month_futures_prices` is either empty or parallel to `meetings`, and is only
/// used for month-end meetings (see `calculate_fed_probability`). A meeting that cannot
/// be resolved is reported with `success == false` and leaves the rate path unchanged.
[[nodiscard]] auto calculate_cumulative_fed_probabilities(
    const vector<double>& ff_futures_prices, const vector<FOMCMeeting>& meetings,
    double current_target_rate, const ql::Date& valuation_date,
    const vector<optional<double>>& next_month_futures_prices = {}) -> CumulativeFedProbabilities {
    CumulativeFedProbabilities result;
    result.implied_terminal_rate = current_target_rate;

    if (ff_futures_prices.size() != meetings.size() ||
        (!next_month_futures_prices.empty() &&
         next_month_futures_prices.size() != meetings.size())) {
        spdlog::warn("Mismatch between futures prices and meetings count");
        return result;
    }

    for (std::size_t i = 0; i < meetings.size(); ++i) {
        const auto next_month_price =
            next_month_futures_prices.empty() ? std::nullopt : next_month_futures_prices[i];
        const auto prob = calculate_fed_probability(ff_futures_prices[i], meetings[i].meeting_date,
                                                    result.implied_terminal_rate, valuation_date,
                                                    next_month_price);
        result.by_meeting.push_back(prob);

        // Each meeting starts from the rate implied after the previous one
        result.implied_terminal_rate = prob.implied_rate_post;

        if (meetings[i].meeting_date.year() != valuation_date.year()) {
            continue;
        }
        if (prob.expected_move_bps < 0) {
            result.total_expected_cuts_by_year_end += std::abs(prob.expected_move_bps) / 25.0;
        } else {
            result.total_expected_hikes_by_year_end += prob.expected_move_bps / 25.0;
        }
    }

    return result;
}

// ============================================================================
// Inflation Curve Bootstrapping (Stub)
// ============================================================================

struct InflationCurveResult {
    bool success{false};
    string error_message;
    vector<ql::Date> pillar_dates;
    vector<double> zero_inflation_rates;
    vector<double> real_zero_rates;
    vector<double> breakeven_rates;
};

/// Bootstrap inflation curve from TIPS and nominals
/// TODO: Implement using QuantLib ZeroCouponInflationSwapHelper
auto bootstrap_inflation_curve(const ql::Date& /* settle_date */) -> InflationCurveResult {
    spdlog::warn("bootstrap_inflation_curve: Not yet implemented");
    InflationCurveResult result;
    result.success = false;
    result.error_message = "Not implemented";
    return result;
}

} // namespace finkit::bootstrap
