module;

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <exception>
#include <map>
#include <optional>
#include <ql/quantlib.hpp>
#include <set>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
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
    finkit::types::require_rate(rate, "OIS rate");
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

/// Throws unless the contract has a usable price and something left to solve for
void check_future(const finkit::types::SOFRFuture& future, const ql::Date& settle_date,
                  const ql::Calendar& calendar) {
    const auto label = fmt::format("SOFR future {}", future.contract_code);
    finkit::types::require_date(future.reference_start, label + " reference start");
    finkit::types::require_date(future.reference_end, label + " reference end");
    if (future.reference_end <= future.reference_start) {
        throw std::invalid_argument(label + " reference period ends before it starts");
    }
    const double futures_rate = (100.0 - future.price) / 100.0;
    finkit::types::require_rate(futures_rate, label + " price-implied rate");
    finkit::types::require_rate(futures_rate - future.convexity_adj.value_or(0.0),
                                label + " convexity-adjusted rate");
    // The fixing of the last business day before settlement runs until the next one. If that
    // reaches the end of the period, every rate is known and the price constrains nothing.
    if (calendar.adjust(settle_date, ql::Following) >= future.reference_end) {
        throw std::invalid_argument(label + " has no unknown fixings left at settlement");
    }
}

/// Whether any of the meetings falls in the calendar month after `meeting`
[[nodiscard]] auto has_meeting_next_month(const std::vector<finkit::types::FOMCMeeting>& meetings,
                                          const finkit::types::FOMCMeeting& meeting) -> bool {
    const ql::Date unset;
    if (meeting.meeting_date == unset) {
        return false;
    }
    const ql::Date next_month = ql::Date::endOfMonth(meeting.meeting_date) + 1;
    return std::any_of(meetings.begin(), meetings.end(), [&](const auto& other) {
        return other.meeting_date != unset && other.meeting_date.year() == next_month.year() &&
               other.meeting_date.month() == next_month.month();
    });
}

/// A curve usable up to `max_date`, which may lie past its last node. The stretch beyond
/// the node uses the curve's own flat-forward extrapolation.
template <class Curve> class ExtendedCurve : public Curve {
public:
    template <class... Args>
    explicit ExtendedCurve(const ql::Date& max_date, Args&&... args)
        : Curve(std::forward<Args>(args)...) {
        this->maxDate_ = std::max(max_date, Curve::maxDate());
    }
};

/// Bootstrap, then rebuild the curve from its solved nodes.
///
/// A PiecewiseYieldCurve is lazy and its helpers derive their dates from the global
/// evaluation date, so returning one would let it re-bootstrap on the wrong dates as
/// soon as that global changes. The rebuilt curve depends only on its nodes. It ends at
/// its last node, or at `max_date` if an instrument needs rates beyond that.
template <class Traits, class Interpolator>
[[nodiscard]] auto
solve_curve(const ql::Date& reference_date, const RateHelpers& helpers,
            const ql::DayCounter& day_count, const ql::Calendar& calendar,
            const Interpolator& interpolator, const ql::Date& max_date,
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
    // An instrument can need rates past the last pillar (see `max_date`)
    piecewise.enableExtrapolation();
    pillars = piecewise.dates();

    using FrozenCurve = ExtendedCurve<typename Traits::template curve<Interpolator>::type>;
    return ql::ext::make_shared<FrozenCurve>(max_date, pillars, piecewise.data(), day_count,
                                             calendar, interpolator);
}

template <class Traits>
[[nodiscard]] auto
solve_curve(const ql::Date& reference_date, const RateHelpers& helpers,
            const ql::DayCounter& day_count, const ql::Calendar& calendar,
            CurveConfig::Interpolation interpolation, const ql::Date& max_date,
            std::vector<ql::Date>& pillars) -> ql::ext::shared_ptr<ql::YieldTermStructure> {
    switch (interpolation) {
    case CurveConfig::Interpolation::Linear:
        return solve_curve<Traits>(reference_date, helpers, day_count, calendar, ql::Linear(),
                                   max_date, pillars);
    case CurveConfig::Interpolation::LogLinear:
        if constexpr (std::is_same_v<Traits, ql::ForwardRate>) {
            // Needs an integral of the forward that QuantLib does not implement
            throw std::invalid_argument("Log-linear interpolation of forward rates is not "
                                        "supported; choose another interpolation");
        } else {
            return solve_curve<Traits>(reference_date, helpers, day_count, calendar,
                                       ql::LogLinear(), max_date, pillars);
        }
    case CurveConfig::Interpolation::Cubic:
        return solve_curve<Traits>(reference_date, helpers, day_count, calendar, ql::Cubic(),
                                   max_date, pillars);
    case CurveConfig::Interpolation::MonotonicCubic:
        return solve_curve<Traits>(reference_date, helpers, day_count, calendar,
                                   ql::Cubic(ql::CubicInterpolation::Kruger, true), max_date,
                                   pillars);
    }
    throw std::invalid_argument("Unknown curve interpolation");
}

/// Bootstrap the helpers as configured and report the curve at its pillars.
/// Zero rates use `config.compounding` (annual frequency where that applies);
/// forwards are instantaneous. `max_date` extends the curve past its last pillar if later.
/// Throws if a solved zero rate is implausible: a contract with little of its period left
/// magnifies any inconsistency between its price and the fixings.
[[nodiscard]] auto build_curve(const ql::Date& reference_date, const RateHelpers& helpers,
                               const ql::DayCounter& day_count, const ql::Calendar& calendar,
                               const CurveConfig& config,
                               const ql::Date& max_date = ql::Date()) -> BootstrapResult {
    BootstrapResult result;
    const auto solve = [&]<class Traits>() {
        return solve_curve<Traits>(reference_date, helpers, day_count, calendar,
                                   config.interpolation, max_date, result.pillar_dates);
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
        if (date > reference_date) {
            // Independent of the configured day count and compounding
            const double years = static_cast<double>(date - reference_date) / 365.0;
            finkit::types::require_rate(-std::log(result.curve->discount(date)) / years,
                                        "Solved zero rate");
        }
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
/// Instrument priority: SOFR fixing -> SR1/SR3 futures -> OIS swaps. A swap ending on the same
/// date as a future is dropped.
///
/// Futures are quoted by `price`; `convexity_adj` is the decimal futures-minus-forward
/// rate. SR1 settles to the simple average of daily rates, SR3 to the compounded rate.
///
/// Futures and swap rates must be plausible (see `types::is_plausible_rate`), and a future
/// needs at least one fixing still unknown at settlement.
///
/// `fixings` before `settle_date` override QuantLib's stored SOFR history for this call
/// only. Later ones, supplied or stored, are ignored: SOFR for the settlement date is only
/// published the next business day. The curve ends at its last pillar, or at the next business day
/// after an SR1 month that ends on a non-business day, whose last overnight rate runs until then.
/// If a later instrument follows such a month, that one rate comes from the next segment, and
/// the contract reprices only approximately: within about 1bp if a future follows, but
/// several bp off if a swap ends within days of it.
[[nodiscard]] auto
bootstrap_sofr_curve(const vector<SOFRFixing>& fixings, const vector<SOFRFuture>& futures,
                     const vector<OISQuote>& swaps, const ql::Date& settle_date,
                     const CurveConfig& config = CurveConfig{}) -> BootstrapResult {
    BootstrapResult result;

    try {
        const finkit::types::ScopedEvaluationDate evaluation_date(settle_date);
        const auto& convention = get_convention(Currency::USD);
        const auto sofr = finkit::types::make_overnight_index(convention.ois_index);

        std::map<ql::Date, double> supplied_fixings;
        for (const auto& fixing : fixings) {
            finkit::types::require_date(fixing.fixing_date, "SOFR fixing date");
            if (fixing.fixing_date < settle_date) {
                finkit::types::require_rate(fixing.rate, "SOFR fixing");
                supplied_fixings[fixing.fixing_date] = fixing.rate;
            }
        }
        const finkit::types::ScopedIndexFixings known_fixings(*sofr, settle_date, supplied_fixings);

        detail::RateHelpers helpers;
        helpers.reserve(futures.size() + swaps.size());

        // Futures (short end)
        ql::Date max_date;
        for (const auto& fut : futures) {
            detail::check_future(fut, settle_date, convention.calendar);
            if (fut.type == SOFRFuturesType::SR1) {
                max_date = std::max(max_date,
                                    convention.calendar.adjust(fut.reference_end, ql::Following));
            }
            const auto averaging = fut.type == SOFRFuturesType::SR1 ? ql::RateAveraging::Simple
                                                                    : ql::RateAveraging::Compound;
            helpers.push_back(ql::ext::make_shared<ql::OvernightIndexFutureRateHelper>(
                detail::make_quote(fut.price), fut.reference_start, fut.reference_end, sofr,
                detail::make_quote(fut.convexity_adj.value_or(0.0)), averaging));
        }

        // OIS swaps (long end)
        std::set<ql::Date> futures_pillars;
        for (const auto& helper : helpers) {
            futures_pillars.insert(helper->pillarDate());
        }
        for (const auto& swap : swaps) {
            auto helper =
                detail::make_ois_helper(swap.rate, parse_tenor(swap.tenor),
                                        convention.ois_settlement_days, convention.calendar, sofr);
            if (futures_pillars.contains(helper->pillarDate())) {
                spdlog::info("Dropping the {} swap: a future has the same pillar", swap.tenor);
                continue;
            }
            helpers.push_back(std::move(helper));
        }

        if (helpers.empty()) {
            result.error_message = "No rate helpers provided";
            return result;
        }

        result = detail::build_curve(settle_date, helpers, config.day_count, convention.calendar,
                                     config, max_date);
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
/// lag come from the currency's convention. Rates must be plausible (see
/// `types::is_plausible_rate`). Stored fixings from `settle_date` on are ignored.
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
        // Matters where swaps start on the settlement date, as for SONIA
        const finkit::types::ScopedIndexFixings known_fixings(*index, settle_date);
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
    double current_target_rate{0.0}; // The EFFR passed in
    double implied_rate_pre{0.0};    // Implied rate before meeting
    double implied_rate_post{0.0};   // Implied rate after meeting
    double expected_move_bps{0.0};   // Expected move in bps
    int days_to_meeting{0};
    int lower_move_bps{0};  // Lower 25bp bracket (floor)
    double prob_lower{0.0}; // Probability of lower bracket outcome
    int upper_move_bps{0};  // Upper 25bp bracket (lower + 25)
    double prob_upper{0.0}; // Probability of upper bracket outcome

    // False when the inputs are unusable or carry no information about the meeting. The
    // post-meeting rate is then the current rate and both probabilities are 0.
    bool success{true};
    string error_message;
};

/// Calculate implied Fed rate from Fed Funds futures price
/// Price = 100 - average_rate_for_month
/// Throws if the rate is implausible (see `types::is_plausible_rate`), as for a missing price
auto implied_rate_from_ff_futures(double futures_price) -> double {
    const double rate = (100.0 - futures_price) / 100.0;
    finkit::types::require_rate(rate, "Rate implied by the futures price");
    return rate;
}

/// Calculate Fed probabilities from Fed Funds futures and the current rate
///
/// `current_target_rate` must be the current effective fed funds rate (EFFR), which is what the
/// futures settle on. The midpoint or a bound of the FOMC's target range is not: with EFFR at
/// 4.33%, passing the 4.375% midpoint can read as a 45% chance of a cut when none is
/// priced (the figure depends on the meeting date).
///
/// A new target takes effect the day after the meeting. The post-meeting rate comes from:
/// - `next_month_futures_price` when supplied and at most 10 days of the month are left after
///   the meeting: with no meeting in the next month, its whole contract settles at the new
///   rate.
/// - otherwise the meeting month's own contract, `ff_futures_price`, after removing the days
///   up to the meeting at `current_target_rate`. This divides by the days left in the month,
///   so noise in the price grows by days_in_month / days_left: 31 times for a meeting on the
///   30th. On the last day of the month nothing is left and the result has
///   `success == false`.
///
/// With the 10-day limit it is normally safe to pass the next month's price every time.
/// Meetings are usually six weeks apart or more, so a next month with its own meeting, whose
/// average mixes two decisions, only follows a meeting with more days left (18 June and 30 July
/// 2025, say). The meeting month's contract is well conditioned there. Meetings five weeks apart
/// can break this (20 September and 25 October 2006): leave the price out then, or use
/// `calculate_cumulative_fed_probabilities` with both meetings.
///
/// The result also has `success == false` if:
/// - a date is unset, or the meeting is before `valuation_date` (the day itself is allowed:
///   the decision comes in the afternoon),
/// - `current_target_rate`, the rate implied by the futures price used, or the post-meeting
///   rate is not a decimal between -10% and 50%. That catches missing (0.0) prices, rates
///   passed as prices and percentages passed as decimals,
/// - the implied move exceeds 5 percentage points, far beyond any single FOMC decision: the
///   price is then inconsistent with the current rate.
[[nodiscard]] auto calculate_fed_probability(
    double ff_futures_price, const ql::Date& meeting_date, double current_target_rate,
    const ql::Date& valuation_date,
    optional<double> next_month_futures_price = std::nullopt) -> FedProbabilityResult {
    constexpr double max_move = 0.05;
    constexpr int late_meeting_days = 10;

    FedProbabilityResult result;
    result.meeting_date = meeting_date;
    result.current_target_rate = current_target_rate;
    result.implied_rate_pre = current_target_rate;

    try {
        finkit::types::require_date(meeting_date, "Meeting date");
        finkit::types::require_date(valuation_date, "Valuation date");
        result.days_to_meeting = static_cast<int>(meeting_date - valuation_date);
        if (result.days_to_meeting < 0) {
            throw std::invalid_argument("The meeting is before the valuation date");
        }
        finkit::types::require_rate(current_target_rate, "Current target rate");

        // Days up to and including the meeting (current rate) vs after it (new rate)
        const int days_in_month = ql::Date::endOfMonth(meeting_date).dayOfMonth();
        const int days_before = meeting_date.dayOfMonth();
        const int days_after = days_in_month - days_before;

        double post_rate = 0.0;
        if (next_month_futures_price && days_after <= late_meeting_days) {
            post_rate = implied_rate_from_ff_futures(*next_month_futures_price);
        } else {
            if (days_after == 0) {
                throw std::invalid_argument(
                    "Month-end meeting: the next month's futures price is required");
            }
            // implied_avg = (days_before * current_rate + days_after * post_rate) / days_in_month
            const double implied_avg = implied_rate_from_ff_futures(ff_futures_price);
            post_rate =
                (implied_avg * days_in_month - days_before * current_target_rate) / days_after;
        }
        finkit::types::require_rate(post_rate, "Post-meeting rate");
        if (std::abs(post_rate - current_target_rate) > max_move) {
            throw std::invalid_argument(
                "The futures price implies a move of more than 5 percentage points");
        }
        result.implied_rate_post = post_rate;
    } catch (const std::invalid_argument& e) {
        result.implied_rate_post = current_target_rate;
        result.success = false;
        result.error_message = e.what();
        spdlog::warn("Fed probability: {}", result.error_message);
        return result;
    }

    // Calculate expected move
    result.expected_move_bps = (result.implied_rate_post - current_target_rate) * 10000.0;

    // Bracket the expected move between two adjacent 25bp outcomes. Snap rounding noise
    // first: an exact multiple one ULP too low would floor into the bracket below.
    double steps = result.expected_move_bps / 25.0;
    if (const double nearest = std::round(steps); std::abs(steps - nearest) < 1e-9) {
        steps = nearest;
    }
    const double lower_steps = std::floor(steps);
    const double p_upper = std::clamp(steps - lower_steps, 0.0, 1.0);

    result.lower_move_bps = static_cast<int>(lower_steps) * 25;
    result.upper_move_bps = result.lower_move_bps + 25;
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

/// `next_month_futures_prices` is either empty or parallel to `meetings`: the contract for the
/// month after each meeting, preferred over the meeting month's own for late-month meetings
/// (see `calculate_fed_probability`). One for a month in which another of the `meetings`
/// falls is never used.
///
/// A meeting that cannot be resolved, including one before `valuation_date`, is reported with
/// `success == false` and leaves the rate path and the totals unchanged. `current_target_rate`
/// must therefore already reflect past meetings.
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
        auto next_month_price =
            next_month_futures_prices.empty() ? std::nullopt : next_month_futures_prices[i];
        if (next_month_price && detail::has_meeting_next_month(meetings, meetings[i])) {
            next_month_price = std::nullopt;
        }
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
