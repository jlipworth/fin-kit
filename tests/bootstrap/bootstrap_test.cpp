#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <ql/quantlib.hpp>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

import finkit.bootstrap;
import finkit.types;

namespace {

using namespace finkit::bootstrap;
using finkit::types::BootstrapResult;
using finkit::types::Currency;
using finkit::types::CurveConfig;
using finkit::types::FOMCMeeting;
using finkit::types::OISQuote;
using finkit::types::SOFRFixing;
using finkit::types::SOFRFuture;
using finkit::types::SOFRFuturesType;
namespace ql = QuantLib;

auto settle_january() -> ql::Date {
    return {2, ql::January, 2025};
}

TEST(FedProbabilityTest, NegativeMoveBrackets) {
    // meeting Jan 29, current rate 4.50%, futures price gives -62bp move
    // implied_avg = (100 - 95.54) / 100 = 0.0446
    // post_rate = (0.0446 * 31 - 29 * 0.045) / 2 = 0.0388
    // expected_move = (0.0388 - 0.045) * 10000 = -62bp
    ql::Date meeting(29, ql::January, 2025);
    ql::Date valuation(2, ql::January, 2025);
    double current_rate = 0.045;
    double futures_price = 95.54;

    auto result = calculate_fed_probability(futures_price, meeting, current_rate, valuation);

    EXPECT_NEAR(result.expected_move_bps, -62.0, 0.5);
    EXPECT_EQ(result.lower_move_bps, -75);
    EXPECT_EQ(result.upper_move_bps, -50);
    EXPECT_NEAR(result.prob_upper, 0.52, 0.02);
    EXPECT_NEAR(result.prob_lower, 0.48, 0.02);
}

TEST(FedProbabilityTest, PositiveMoveBrackets) {
    ql::Date meeting(15, ql::January, 2025);
    ql::Date valuation(2, ql::January, 2025);
    double current_rate = 0.045;
    double futures_price = 95.303871;

    auto result = calculate_fed_probability(futures_price, meeting, current_rate, valuation);

    EXPECT_NEAR(result.expected_move_bps, 38.0, 0.5);
    EXPECT_EQ(result.lower_move_bps, 25);
    EXPECT_EQ(result.upper_move_bps, 50);
    EXPECT_NEAR(result.prob_upper, 0.52, 0.02);
    EXPECT_NEAR(result.prob_lower, 0.48, 0.02);
}

TEST(FedProbabilityTest, ExactBoundaryMove) {
    ql::Date meeting(15, ql::January, 2025);
    ql::Date valuation(2, ql::January, 2025);
    double current_rate = 0.045;
    double futures_price = 95.629032;

    auto result = calculate_fed_probability(futures_price, meeting, current_rate, valuation);

    EXPECT_NEAR(result.expected_move_bps, -25.0, 0.5);
    EXPECT_EQ(result.lower_move_bps, -25);
    EXPECT_EQ(result.upper_move_bps, 0);
    EXPECT_NEAR(result.prob_lower, 1.0, 0.02);
    EXPECT_NEAR(result.prob_upper, 0.0, 0.02);
}

// Futures price for a meeting-month contract that moves the rate from `pre` to `post`
auto fed_funds_price(double pre, double post, int days_before, int days_in_month) -> double {
    return 100.0 *
           (1.0 - (days_before * pre + (days_in_month - days_before) * post) / days_in_month);
}

TEST(FedProbabilityTest, ExactMultiplesDoNotSlipABracket) {
    // Rounding can leave an exact 25bp multiple one ULP below it, which floors into the
    // bracket underneath
    const ql::Date valuation(1, ql::January, 2025);
    for (int day = 2; day <= 30; ++day) {
        for (int steps = -4; steps <= 4; ++steps) {
            for (const double current : {0.0433, 0.045, 0.0533}) {
                const double price = fed_funds_price(current, current + 0.0025 * steps, day, 31);
                const auto result = calculate_fed_probability(
                    price, ql::Date(day, ql::January, 2025), current, valuation);
                ASSERT_TRUE(result.success);
                ASSERT_EQ(result.lower_move_bps, 25 * steps) << day << " " << current;
                ASSERT_EQ(result.upper_move_bps, 25 * steps + 25);
                ASSERT_EQ(result.prob_lower, 1.0) << day << " " << current;
                ASSERT_EQ(result.prob_upper, 0.0);
            }
        }
    }
}

TEST(FedProbabilityTest, NearMultiplesAreNotSnapped) {
    // 0.01bp short of a 25bp cut is a real market signal, not rounding noise
    const auto result =
        calculate_fed_probability(fed_funds_price(0.045, 0.042501, 15, 31),
                                  ql::Date(15, ql::January, 2025), 0.045, settle_january());
    EXPECT_EQ(result.lower_move_bps, -25);
    EXPECT_NEAR(result.prob_upper, 0.0004, 1e-8);
    EXPECT_NEAR(result.prob_lower + result.prob_upper, 1.0, 1e-15);
}

TEST(FedProbabilityTest, UnusableInputsFailInsteadOfOverflowing) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double infinity = std::numeric_limits<double>::infinity();
    const ql::Date mid_month(15, ql::January, 2025);
    const auto expect_failure = [](const FedProbabilityResult& result) {
        EXPECT_FALSE(result.success);
        EXPECT_FALSE(result.error_message.empty());
        EXPECT_EQ(result.expected_move_bps, 0.0);
        EXPECT_EQ(result.lower_move_bps, 0);
        EXPECT_EQ(result.upper_move_bps, 0);
        EXPECT_EQ(result.prob_lower, 0.0);
        EXPECT_EQ(result.prob_upper, 0.0);
    };
    // 0.0 is a missing quote and 4.33 a rate passed as a price
    for (const double price : {nan, infinity, -infinity, 1e300, 0.0, 4.33, -95.0}) {
        const auto result = calculate_fed_probability(price, mid_month, 0.045, settle_january());
        expect_failure(result);
        EXPECT_DOUBLE_EQ(result.implied_rate_post, 0.045);
    }
    // 4.5 is a percentage passed as a decimal
    for (const double rate : {nan, infinity, 1e300, 4.5}) {
        expect_failure(calculate_fed_probability(95.5, mid_month, rate, settle_january()));
    }
    // A month-end meeting reads only the next month's contract
    const ql::Date month_end(31, ql::January, 2025);
    expect_failure(calculate_fed_probability(95.5, month_end, 0.045, settle_january(), nan));
    EXPECT_TRUE(calculate_fed_probability(nan, month_end, 0.045, settle_january(), 95.5).success);
}

TEST(FedProbabilityTest, CumulativePathSkipsUnusablePrices) {
    const std::vector<FOMCMeeting> meetings = {
        {ql::Date(15, ql::January, 2025), true, std::nullopt},
        {ql::Date(19, ql::March, 2025), true, std::nullopt}};
    const auto result = calculate_cumulative_fed_probabilities(
        {std::numeric_limits<double>::quiet_NaN(), fed_funds_price(0.045, 0.0425, 19, 31)},
        meetings, 0.045, settle_january());
    ASSERT_EQ(result.by_meeting.size(), 2U);
    EXPECT_FALSE(result.by_meeting[0].success);
    EXPECT_TRUE(result.by_meeting[1].success);
    EXPECT_NEAR(result.implied_terminal_rate, 0.0425, 1e-10);
    EXPECT_NEAR(result.total_expected_cuts_by_year_end, 1.0, 1e-8);
}

TEST(FedProbabilityTest, ZeroMoveNoChange) {
    ql::Date meeting(15, ql::January, 2025);
    ql::Date valuation(2, ql::January, 2025);
    double current_rate = 0.045;
    double futures_price = 95.50;

    auto result = calculate_fed_probability(futures_price, meeting, current_rate, valuation);

    EXPECT_NEAR(result.expected_move_bps, 0.0, 0.5);
    EXPECT_EQ(result.lower_move_bps, 0);
    EXPECT_EQ(result.upper_move_bps, 25);
    EXPECT_NEAR(result.prob_lower, 1.0, 0.02);
    EXPECT_NEAR(result.prob_upper, 0.0, 0.02);
}

TEST(FedProbabilityTest, CumulativeChainingPreservesTerminalRate) {
    // Two meetings: Jan 15 and Mar 19
    // The key invariant: running_rate chains through implied_rate_post
    ql::Date meeting1(15, ql::January, 2025);
    ql::Date meeting2(19, ql::March, 2025);
    ql::Date valuation(2, ql::January, 2025);
    double current_rate = 0.045;

    // Futures prices implying ~-12bp for each meeting
    double futures_price1 = 95.5609;
    double futures_price2 = 95.60;

    FOMCMeeting m1{meeting1, false, std::nullopt};
    FOMCMeeting m2{meeting2, false, std::nullopt};

    auto result = calculate_cumulative_fed_probabilities({futures_price1, futures_price2}, {m1, m2},
                                                         current_rate, valuation);

    EXPECT_EQ(result.by_meeting.size(), 2);
    // Second meeting should use first meeting's implied_rate_post as its current rate
    EXPECT_NEAR(result.by_meeting[1].current_target_rate, result.by_meeting[0].implied_rate_post,
                1e-10);
    // Terminal rate should equal second meeting's implied_rate_post
    EXPECT_NEAR(result.implied_terminal_rate, result.by_meeting[1].implied_rate_post, 1e-10);
}

TEST(FedProbabilityTest, MonthEndMeetingNeedsNextMonthContract) {
    // 31 Jul 2024: the July contract settles before the new target takes effect
    const ql::Date meeting(31, ql::July, 2024);
    const ql::Date valuation(1, ql::July, 2024);

    const auto unknown = calculate_fed_probability(94.67, meeting, 0.0533, valuation);
    EXPECT_FALSE(unknown.success);
    EXPECT_FALSE(unknown.error_message.empty());
    EXPECT_DOUBLE_EQ(unknown.implied_rate_post, 0.0533);
    EXPECT_EQ(unknown.prob_lower + unknown.prob_upper, 0.0);

    // August contract at 94.77 implies 5.23%: a 10bp cut, 40% odds of 25bp
    const auto known = calculate_fed_probability(94.67, meeting, 0.0533, valuation, 94.77);
    EXPECT_TRUE(known.success);
    EXPECT_NEAR(known.implied_rate_post, 0.0523, 1e-12);
    EXPECT_NEAR(known.expected_move_bps, -10.0, 1e-8);
    EXPECT_EQ(known.lower_move_bps, -25);
    EXPECT_NEAR(known.prob_lower, 0.4, 1e-8);
    EXPECT_NEAR(known.prob_upper, 0.6, 1e-8);
}

TEST(FedProbabilityTest, CumulativeHandlesMonthEndMeeting) {
    const std::vector<FOMCMeeting> meetings = {
        {ql::Date(31, ql::July, 2024), true, std::nullopt},
        {ql::Date(18, ql::September, 2024), true, std::nullopt}};
    const ql::Date valuation(1, ql::July, 2024);
    const std::vector<double> prices = {94.67, 94.77}; // September: no further move

    const auto resolved = calculate_cumulative_fed_probabilities(prices, meetings, 0.0533,
                                                                 valuation, {94.77, std::nullopt});
    EXPECT_NEAR(resolved.total_expected_cuts_by_year_end, 0.4, 1e-8);
    EXPECT_NEAR(resolved.implied_terminal_rate, 0.0523, 1e-10);

    const auto unresolved =
        calculate_cumulative_fed_probabilities(prices, meetings, 0.0533, valuation);
    ASSERT_EQ(unresolved.by_meeting.size(), 2U);
    EXPECT_FALSE(unresolved.by_meeting[0].success);
    EXPECT_DOUBLE_EQ(unresolved.by_meeting[1].current_target_rate, 0.0533);
}

TEST(FedProbabilityTest, YearEndTotalsExcludeLaterYears) {
    // Mid-month meetings; prices chosen for a 25bp cut at each
    const auto price_for = [](double pre, double post, int before, int days) {
        return 100.0 * (1.0 - (before * pre + (days - before) * post) / days);
    };
    const std::vector<FOMCMeeting> meetings = {
        {ql::Date(10, ql::December, 2025), true, std::nullopt},
        {ql::Date(15, ql::January, 2026), true, std::nullopt}};
    const auto result = calculate_cumulative_fed_probabilities(
        {price_for(0.04, 0.0375, 10, 31), price_for(0.0375, 0.035, 15, 31)}, meetings, 0.04,
        ql::Date(3, ql::November, 2025));
    EXPECT_NEAR(result.total_expected_cuts_by_year_end, 1.0, 1e-8);
    EXPECT_NEAR(result.total_expected_hikes_by_year_end, 0.0, 1e-8);
    EXPECT_NEAR(result.implied_terminal_rate, 0.035, 1e-10); // Not limited to the year
}

TEST(FedProbabilityTest, MismatchedInputsReturnCurrentRate) {
    const auto result = calculate_cumulative_fed_probabilities(
        {95.0, 95.0}, {{ql::Date(15, ql::January, 2025), false, std::nullopt}}, 0.045,
        ql::Date(2, ql::January, 2025));
    EXPECT_TRUE(result.by_meeting.empty());
    EXPECT_DOUBLE_EQ(result.implied_terminal_rate, 0.045);
    EXPECT_EQ(result.total_expected_cuts_by_year_end, 0.0);
}

TEST(FedProbabilityTest, LateMeetingReadsTheNextMonthContract) {
    // 30 July 2025: one day of July settles at the new rate, all of August does. July is quoted
    // flat at 4.33% and August at 4.08%: a full 25bp cut.
    const ql::Date meeting(30, ql::July, 2025);
    const ql::Date valuation(1, ql::July, 2025);
    const auto result = calculate_fed_probability(95.67, meeting, 0.0433, valuation, 95.92);
    ASSERT_TRUE(result.success) << result.error_message;
    EXPECT_NEAR(result.implied_rate_post, 0.0408, 1e-12);
    EXPECT_NEAR(result.expected_move_bps, -25.0, 1e-8);
    EXPECT_EQ(result.lower_move_bps, -25);
    EXPECT_NEAR(result.prob_lower, 1.0, 1e-8);

    // Half a basis point in the July price is no longer multiplied by 31
    const auto bumped = calculate_fed_probability(95.675, meeting, 0.0433, valuation, 95.92);
    EXPECT_DOUBLE_EQ(bumped.implied_rate_post, result.implied_rate_post);
    // The meeting month's own price is not needed
    const double nan = std::numeric_limits<double>::quiet_NaN();
    EXPECT_TRUE(calculate_fed_probability(nan, meeting, 0.0433, valuation, 95.92).success);
    // A supplied but unusable price is an error, not a reason to fall back silently
    EXPECT_FALSE(calculate_fed_probability(95.67, meeting, 0.0433, valuation, 0.0).success);
}

TEST(FedProbabilityTest, ImplausiblePostMeetingRatesFail) {
    const auto expect_failure = [](const FedProbabilityResult& result, double current) {
        EXPECT_FALSE(result.success);
        EXPECT_FALSE(result.error_message.empty());
        EXPECT_DOUBLE_EQ(result.implied_rate_post, current);
        EXPECT_EQ(result.expected_move_bps, 0.0);
        EXPECT_EQ(result.prob_lower + result.prob_upper, 0.0);
    };
    const ql::Date late(30, ql::January, 2025);
    // January at 5.00% with 30 of 31 days at 4.33% leaves 25.1% for the last day
    expect_failure(calculate_fed_probability(95.0, late, 0.0433, settle_january()), 0.0433);
    // 4.00% leaves -5.9%
    expect_failure(calculate_fed_probability(96.0, late, 0.0433, settle_january()), 0.0433);
    // Outside the plausible range for any rate: 20% to 65%
    expect_failure(calculate_fed_probability(78.5, late, 0.20, settle_january()), 0.20);
    // High-rate regimes and large moves still work: 14% to 15%
    const auto high =
        calculate_fed_probability(fed_funds_price(0.14, 0.15, 15, 31),
                                  ql::Date(15, ql::January, 2025), 0.14, settle_january());
    EXPECT_TRUE(high.success) << high.error_message;
    EXPECT_NEAR(high.expected_move_bps, 100.0, 1e-8);
}

TEST(FedProbabilityTest, PastAndUndatedMeetingsFail) {
    const ql::Date meeting(29, ql::January, 2025);
    const auto past =
        calculate_fed_probability(95.6, meeting, 0.0433, ql::Date(30, ql::January, 2025));
    EXPECT_FALSE(past.success);
    EXPECT_EQ(past.expected_move_bps, 0.0);
    EXPECT_DOUBLE_EQ(past.implied_rate_post, 0.0433);
    // The decision comes in the afternoon: a meeting ending today is still ahead
    EXPECT_TRUE(calculate_fed_probability(95.67, meeting, 0.0433, meeting).success);

    EXPECT_FALSE(calculate_fed_probability(95.67, ql::Date(), 0.0433, settle_january()).success);
    EXPECT_FALSE(calculate_fed_probability(95.67, meeting, 0.0433, ql::Date()).success);
    const auto undated = calculate_cumulative_fed_probabilities(
        {95.67, 95.67}, {{meeting, true, std::nullopt}, {ql::Date(), true, std::nullopt}}, 0.0433,
        ql::Date(), {95.92, 95.92});
    ASSERT_EQ(undated.by_meeting.size(), 2U);
    EXPECT_FALSE(undated.by_meeting[0].success || undated.by_meeting[1].success);
    EXPECT_EQ(undated.total_expected_cuts_by_year_end, 0.0);
}

TEST(FedProbabilityTest, CumulativeIgnoresPastMeetings) {
    const std::vector<FOMCMeeting> meetings = {
        {ql::Date(29, ql::January, 2025), true, std::nullopt},
        {ql::Date(19, ql::March, 2025), true, std::nullopt}};
    const auto result =
        calculate_cumulative_fed_probabilities({95.70, fed_funds_price(0.045, 0.0425, 19, 31)},
                                               meetings, 0.045, ql::Date(3, ql::February, 2025));
    ASSERT_EQ(result.by_meeting.size(), 2U);
    EXPECT_FALSE(result.by_meeting[0].success);
    EXPECT_TRUE(result.by_meeting[1].success);
    EXPECT_NEAR(result.total_expected_cuts_by_year_end, 1.0, 1e-8);
    EXPECT_NEAR(result.implied_terminal_rate, 0.0425, 1e-10);
}

TEST(FedProbabilityTest, CumulativeSkipsNextMonthContractsThatSpanAMeeting) {
    // May holds, June cuts 25bp. June's contract averages both sides of its own meeting, so it
    // would show a 10bp cut in May. August has no meeting, so it settles July cleanly.
    const std::vector<FOMCMeeting> meetings = {{ql::Date(7, ql::May, 2025), true, std::nullopt},
                                               {ql::Date(18, ql::June, 2025), true, std::nullopt},
                                               {ql::Date(30, ql::July, 2025), true, std::nullopt}};
    const double may = fed_funds_price(0.0433, 0.0433, 7, 31);
    const double june = fed_funds_price(0.0433, 0.0408, 18, 30);
    const double july = fed_funds_price(0.0408, 0.0383, 30, 31);
    const double august = 100.0 - 3.83;
    const auto result =
        calculate_cumulative_fed_probabilities({may, june, july + 0.005}, meetings, 0.0433,
                                               ql::Date(1, ql::May, 2025), {june, july, august});
    ASSERT_EQ(result.by_meeting.size(), 3U);
    EXPECT_NEAR(result.by_meeting[0].expected_move_bps, 0.0, 1e-8);
    EXPECT_NEAR(result.by_meeting[1].expected_move_bps, -25.0, 1e-8);
    EXPECT_NEAR(result.by_meeting[2].expected_move_bps, -25.0, 1e-8);
    EXPECT_NEAR(result.total_expected_cuts_by_year_end, 2.0, 1e-8);
}

TEST(FedProbabilityTest, EarlyMeetingKeepsItsOwnContract) {
    // May holds and June cuts 25bp, but only the May meeting is listed. June's contract
    // averages both sides of its own meeting, so reading it would show a 10bp cut in May.
    const ql::Date meeting(7, ql::May, 2025);
    const ql::Date valuation(1, ql::May, 2025);
    const double may = fed_funds_price(0.0433, 0.0433, 7, 31);
    const double june = fed_funds_price(0.0433, 0.0408, 18, 30);
    const auto single = calculate_fed_probability(may, meeting, 0.0433, valuation, june);
    ASSERT_TRUE(single.success) << single.error_message;
    EXPECT_NEAR(single.expected_move_bps, 0.0, 1e-8);

    // The last listed meeting is exposed the same way: 10 December 2025, then January 28
    const double december = fed_funds_price(0.0383, 0.0358, 10, 31);
    const double january = fed_funds_price(0.0358, 0.0333, 28, 31);
    const auto last = calculate_cumulative_fed_probabilities(
        {december}, {{ql::Date(10, ql::December, 2025), true, std::nullopt}}, 0.0383,
        ql::Date(1, ql::December, 2025), {january});
    EXPECT_NEAR(last.implied_terminal_rate, 0.0358, 1e-10);
}

TEST(FedProbabilityTest, FuturesPriceConversionRejectsMissingPrices) {
    EXPECT_NEAR(implied_rate_from_ff_futures(95.67), 0.0433, 1e-15);
    EXPECT_NEAR(implied_rate_from_ff_futures(100.25), -0.0025, 1e-15);
    for (const double price : {0.0, 4.33, std::numeric_limits<double>::quiet_NaN()}) {
        EXPECT_THROW((void)implied_rate_from_ff_futures(price), std::invalid_argument) << price;
    }
}

TEST(ParseTenorTest, AcceptsSingleUnitTenors) {
    EXPECT_EQ(parse_tenor("7D"), ql::Period(7, ql::Days));
    EXPECT_EQ(parse_tenor("2w"), ql::Period(2, ql::Weeks));
    EXPECT_EQ(parse_tenor("18M"), ql::Period(18, ql::Months));
    EXPECT_EQ(parse_tenor("10y"), ql::Period(10, ql::Years));
}

TEST(ParseTenorTest, RejectsMalformedTenors) {
    for (const std::string tenor : {"", "M", "1", "1Mfoo", "1Y6M", "0M", "-3M", "+3M", " 3M", "3 M",
                                    "3M ", "1Q", "1\xff", "99999999999Y"}) {
        EXPECT_THROW((void)parse_tenor(tenor), std::invalid_argument) << "'" << tenor << "'";
    }
}

// ============================================================================
// Curve bootstrapping
// ============================================================================

const ql::Date settle(3, ql::March, 2025);

auto make_future(SOFRFuturesType type, double price, const ql::Date& start, const ql::Date& end,
                 std::optional<double> convexity = std::nullopt) -> SOFRFuture {
    SOFRFuture future;
    future.type = type;
    future.price = price;
    future.implied_rate = 100.0 - price;
    future.reference_start = start;
    future.reference_end = end;
    future.convexity_adj = convexity;
    return future;
}

auto make_quotes(const std::vector<std::pair<std::string, double>>& rates)
    -> std::vector<OISQuote> {
    std::vector<OISQuote> quotes;
    for (const auto& [tenor, rate] : rates) {
        OISQuote quote;
        quote.tenor = tenor;
        quote.rate = rate;
        quotes.push_back(quote);
    }
    return quotes;
}

TEST(SOFRBootstrapTest, SR3CompoundsAndAppliesConvexity) {
    const ql::Date start(19, ql::March, 2025);
    const ql::Date end(18, ql::June, 2025);
    for (const double convexity : {0.0, 0.0005}) {
        const auto result = bootstrap_sofr_curve(
            {}, {make_future(SOFRFuturesType::SR3, 95.75, start, end, convexity)}, {}, settle);
        ASSERT_TRUE(result.success) << result.error_message;
        const double compounded =
            (result.curve->discount(start) / result.curve->discount(end) - 1.0) * 360.0 / 91.0;
        EXPECT_NEAR(compounded, 0.0425 - convexity, 1e-9);
    }
}

TEST(SOFRBootstrapTest, SR1AveragesDailyRates) {
    const ql::Date start(1, ql::April, 2025);
    const ql::Date end(1, ql::May, 2025);
    const auto result =
        bootstrap_sofr_curve({}, {make_future(SOFRFuturesType::SR1, 95.0, start, end)}, {}, settle);
    ASSERT_TRUE(result.success) << result.error_message;

    // Average the forward for each business day, weighted by the days it applies
    const ql::Calendar calendar = ql::UnitedStates(ql::UnitedStates::SOFR);
    double weighted = 0.0;
    for (ql::Date d = start; d < end;) {
        const ql::Date next = calendar.advance(d, 1, ql::Days);
        weighted += (result.curve->discount(d) / result.curve->discount(next) - 1.0) * 360.0;
        d = next;
    }
    EXPECT_NEAR(weighted / 30.0, 0.05, 1e-9);

    // Compounding the same days earns more than the 5% simple average
    const double compounded =
        (result.curve->discount(start) / result.curve->discount(end) - 1.0) * 360.0 / 30.0;
    EXPECT_GT(compounded, 0.05 + 5e-5);
}

TEST(SOFRBootstrapTest, SR1MonthEndingOnWeekend) {
    // Ends Sunday 1 June, so the last daily rate runs past the curve's final pillar
    const auto future = make_future(SOFRFuturesType::SR1, 95.7, ql::Date(1, ql::May, 2025),
                                    ql::Date(1, ql::June, 2025));
    const auto result = bootstrap_sofr_curve({}, {future}, {}, settle);
    ASSERT_TRUE(result.success) << result.error_message;
    EXPECT_NEAR(result.zero_rates.back(), 0.043, 2e-4);
    EXPECT_EQ(result.pillar_dates.back(), ql::Date(1, ql::June, 2025));

    // The curve reaches the end of Friday's overnight period, and no further
    EXPECT_EQ(result.curve->maxDate(), ql::Date(2, ql::June, 2025));
    EXPECT_NO_THROW((void)result.curve->discount(ql::Date(2, ql::June, 2025)));
    EXPECT_ANY_THROW((void)result.curve->discount(ql::Date(3, ql::June, 2025)));
}

TEST(SOFRBootstrapTest, SR1MonthEndingOnWeekendReprices) {
    using Interpolation = CurveConfig::Interpolation;
    using Variable = CurveConfig::InterpolationVariable;
    const auto april = make_future(SOFRFuturesType::SR1, 95.65, ql::Date(1, ql::April, 2025),
                                   ql::Date(1, ql::May, 2025));
    const auto may = make_future(SOFRFuturesType::SR1, 95.7, ql::Date(1, ql::May, 2025),
                                 ql::Date(1, ql::June, 2025));
    const finkit::types::ScopedEvaluationDate evaluation_date(settle);
    for (const auto variable :
         {Variable::DiscountFactors, Variable::ZeroRates, Variable::ForwardRates}) {
        for (const auto interpolation : {Interpolation::Linear, Interpolation::LogLinear,
                                         Interpolation::Cubic, Interpolation::MonotonicCubic}) {
            if (variable == Variable::ForwardRates && interpolation == Interpolation::LogLinear) {
                continue; // Unsupported
            }
            CurveConfig config;
            config.variable = variable;
            config.interpolation = interpolation;
            const auto result = bootstrap_sofr_curve({}, {april, may}, {}, settle, config);
            ASSERT_TRUE(result.success) << result.error_message;

            const auto sofr =
                ql::ext::make_shared<ql::Sofr>(ql::Handle<ql::YieldTermStructure>(result.curve));
            ql::OvernightIndexFuture contract(sofr, may.reference_start, may.reference_end, {},
                                              ql::RateAveraging::Simple);
            EXPECT_NEAR(contract.NPV(), may.price, 1e-7)
                << static_cast<int>(variable) << "/" << static_cast<int>(interpolation);
        }
    }
}

TEST(SOFRBootstrapTest, CombinesFuturesAndSwaps) {
    const auto result =
        bootstrap_sofr_curve({},
                             {make_future(SOFRFuturesType::SR1, 95.70, ql::Date(1, ql::April, 2025),
                                          ql::Date(1, ql::May, 2025)),
                              make_future(SOFRFuturesType::SR3, 95.80, ql::Date(18, ql::June, 2025),
                                          ql::Date(17, ql::September, 2025))},
                             make_quotes({{"2Y", 0.039}, {"5Y", 0.038}, {"10Y", 0.0385}}), settle);
    ASSERT_TRUE(result.success) << result.error_message;
    ASSERT_EQ(result.pillar_dates.size(), 6U);
    EXPECT_EQ(result.pillar_dates.front(), settle);
    EXPECT_DOUBLE_EQ(result.discount_factors.front(), 1.0);
    for (std::size_t i = 1; i < result.pillar_dates.size(); ++i) {
        EXPECT_LT(result.discount_factors[i], result.discount_factors[i - 1]);
        EXPECT_NEAR(result.zero_rates[i], 0.04, 0.005);
    }
}

TEST(SOFRBootstrapTest, FuturesTakePriorityOverSwapsAtTheSamePillar) {
    // Settling on 14 March 2025, the 1Y swap ends on the March 2026 IMM date, like the
    // December 2025 SR3
    const ql::Date today(14, ql::March, 2025);
    const auto december = make_future(SOFRFuturesType::SR3, 96.2, ql::Date(17, ql::December, 2025),
                                      ql::Date(18, ql::March, 2026));
    const auto result =
        bootstrap_sofr_curve({}, {december}, make_quotes({{"1Y", 0.0400}, {"2Y", 0.0385}}), today);
    ASSERT_TRUE(result.success) << result.error_message;
    ASSERT_EQ(result.pillar_dates.size(), 3U); // Settlement, the future and the 2Y swap
    EXPECT_NEAR(forward_rate(*result.curve, december.reference_start, december.reference_end),
                0.038, 1e-9);

    // Two swaps with the same tenor are still a mistake
    EXPECT_FALSE(
        bootstrap_sofr_curve({}, {}, make_quotes({{"1Y", 0.0400}, {"1Y", 0.0385}}), today).success);
}

TEST(SOFRBootstrapTest, FixingsCanBeResupplied) {
    // A contract already accruing: needs history from 19 Feb, and the history can be revised
    const auto run = [](double fixing_rate) {
        std::vector<SOFRFixing> fixings;
        const ql::Calendar calendar = ql::UnitedStates(ql::UnitedStates::SOFR);
        for (ql::Date d(19, ql::February, 2025); d < settle; d = calendar.advance(d, 1, ql::Days)) {
            fixings.push_back({d, fixing_rate});
        }
        return bootstrap_sofr_curve(
            fixings,
            {make_future(SOFRFuturesType::SR3, 95.70, ql::Date(19, ql::February, 2025),
                         ql::Date(21, ql::May, 2025))},
            {}, settle);
    };
    const auto first = run(0.0430);
    const auto second = run(0.0450);
    ASSERT_TRUE(first.success) << first.error_message;
    ASSERT_TRUE(second.success) << second.error_message;
    // Higher realized rates leave less for the rest of the period
    EXPECT_LT(second.zero_rates.back(), first.zero_rates.back() - 1e-4);
    EXPECT_TRUE(ql::Sofr().timeSeries().empty());
}

TEST(SOFRBootstrapTest, LeavesGlobalFixingsUntouched) {
    ql::Sofr sofr;
    const ql::Date shared(20, ql::February, 2025);
    const ql::Date untouched(3, ql::January, 2025);
    sofr.addFixing(shared, 0.0999);
    sofr.addFixing(untouched, 0.0888);
    const auto expect_original = [&] {
        EXPECT_EQ(sofr.timeSeries().size(), 2U);
        EXPECT_DOUBLE_EQ(sofr.timeSeries()[shared], 0.0999);
        EXPECT_DOUBLE_EQ(sofr.timeSeries()[untouched], 0.0888);
    };
    const std::vector<SOFRFixing> fixings = {{ql::Date(19, ql::February, 2025), 0.043},
                                             {shared, 0.043}};

    EXPECT_TRUE(bootstrap_sofr_curve(fixings, {}, make_quotes({{"1Y", 0.04}}), settle).success);
    expect_original();
    EXPECT_FALSE(bootstrap_sofr_curve(fixings, {}, make_quotes({{"bad", 0.04}}), settle).success);
    expect_original();
    // SOFR is not published on a Saturday: fails part-way through loading
    auto weekend = fixings;
    weekend.push_back({ql::Date(22, ql::February, 2025), 0.043});
    EXPECT_FALSE(bootstrap_sofr_curve(weekend, {}, make_quotes({{"1Y", 0.04}}), settle).success);
    expect_original();

    // QuantLib notifies before it writes when replacing a history, so an observer that
    // throws must not prevent the restore
    struct Rejecting : ql::Observer {
        void update() override { throw std::runtime_error("cannot update"); }
    };
    {
        const auto index = ql::ext::make_shared<ql::Sofr>();
        Rejecting observer;
        observer.registerWith(index);
        EXPECT_FALSE(
            bootstrap_sofr_curve(fixings, {}, make_quotes({{"1Y", 0.04}}), settle).success);
        expect_original();
    }
    EXPECT_TRUE(ql::ObservableSettings::instance().updatesEnabled());
    ql::IndexManager::instance().clearHistories();
}

// SR3 from 19 Feb to 21 May 2025, seen from 3 March, with its realized fixings at 4.30%
auto accruing_sr3() -> SOFRFuture {
    return make_future(SOFRFuturesType::SR3, 95.70, ql::Date(19, ql::February, 2025),
                       ql::Date(21, ql::May, 2025));
}

auto fixings_between(const ql::Date& start, const ql::Date& end) -> std::vector<SOFRFixing> {
    std::vector<SOFRFixing> fixings;
    const ql::Calendar calendar = ql::UnitedStates(ql::UnitedStates::SOFR);
    for (ql::Date d = start; d < end; d = calendar.advance(d, 1, ql::Days)) {
        fixings.push_back({d, 0.0430});
    }
    return fixings;
}

TEST(SOFRBootstrapTest, FixingsFromSettlementOnAreNotUsed) {
    // SOFR for 3 March is published on 4 March, so a curve settling on the 3rd cannot know it
    const auto known = fixings_between(ql::Date(19, ql::February, 2025), settle);
    const auto reference = bootstrap_sofr_curve(known, {accruing_sr3()}, {}, settle);
    ASSERT_TRUE(reference.success) << reference.error_message;

    ql::Sofr sofr;
    for (const auto& fixing : known) {
        sofr.addFixing(fixing.fixing_date, fixing.rate);
    }
    sofr.addFixing(settle, 0.06);
    sofr.addFixing(settle + 1, 0.07);
    const auto stored = sofr.timeSeries().size();
    const auto expect_untouched = [&] {
        EXPECT_EQ(sofr.timeSeries().size(), stored);
        EXPECT_DOUBLE_EQ(sofr.timeSeries()[settle], 0.06);
        EXPECT_DOUBLE_EQ(sofr.timeSeries()[settle + 1], 0.07);
    };
    // With and without the caller supplying fixings of its own
    for (const auto& fixings : {std::vector<SOFRFixing>{}, known}) {
        const auto result = bootstrap_sofr_curve(fixings, {accruing_sr3()}, {}, settle);
        EXPECT_TRUE(result.success) << result.error_message;
        ASSERT_EQ(result.zero_rates.size(), reference.zero_rates.size());
        EXPECT_DOUBLE_EQ(result.zero_rates.back(), reference.zero_rates.back());
        expect_untouched();
    }
    // Restored when the bootstrap fails too
    EXPECT_FALSE(
        bootstrap_sofr_curve({}, {accruing_sr3()}, make_quotes({{"bad", 0.04}}), settle).success);
    expect_untouched();
    ql::IndexManager::instance().clearHistories();
}

TEST(SOFRBootstrapTest, FullyRealizedContractsAreRejected) {
    // On Saturday 31 May the last May fixing (Friday's) is already in: nothing left to solve for
    const ql::Date saturday(31, ql::May, 2025);
    const auto may = make_future(SOFRFuturesType::SR1, 95.70, ql::Date(1, ql::May, 2025),
                                 ql::Date(1, ql::June, 2025));
    const auto result = bootstrap_sofr_curve(fixings_between(ql::Date(1, ql::May, 2025), saturday),
                                             {may}, {}, saturday);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.curve, nullptr);
    // One unknown day is enough
    const ql::Date friday(30, ql::May, 2025);
    const auto last_day = bootstrap_sofr_curve(fixings_between(ql::Date(1, ql::May, 2025), friday),
                                               {may}, {}, friday);
    EXPECT_TRUE(last_day.success) << last_day.error_message;
}

TEST(SOFRBootstrapTest, ImplausibleSolutionsAreRejected) {
    // 8% is a plausible average, but with 29 of 31 days fixed at 4.3% the last fixing would
    // have to be 61.7%
    const ql::Date friday(30, ql::May, 2025);
    const auto may = make_future(SOFRFuturesType::SR1, 92.0, ql::Date(1, ql::May, 2025),
                                 ql::Date(1, ql::June, 2025));
    const auto result = bootstrap_sofr_curve(fixings_between(ql::Date(1, ql::May, 2025), friday),
                                             {may}, {}, friday);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.zero_rates.empty());
}

TEST(SOFRBootstrapTest, RejectsMissingAndImplausibleQuotes) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const ql::Date start(19, ql::March, 2025);
    const ql::Date end(18, ql::June, 2025);
    const auto future = make_future(SOFRFuturesType::SR3, 95.75, start, end);
    const auto expect_rejected = [&](const SOFRFuture& bad, const std::string& what) {
        const auto result = bootstrap_sofr_curve({}, {bad}, {}, settle);
        EXPECT_FALSE(result.success) << what;
        EXPECT_FALSE(result.error_message.empty()) << what;
        EXPECT_EQ(result.curve, nullptr) << what;
    };
    ASSERT_TRUE(bootstrap_sofr_curve({}, {future}, {}, settle).success);
    // 0.0 is a missing price and 4.3 a rate passed as one
    for (const double price : {0.0, 4.3, -95.0, nan}) {
        auto bad = future;
        bad.price = price;
        expect_rejected(bad, "price " + std::to_string(price));
    }
    auto bad = future;
    bad.convexity_adj = 5.0; // Basis points instead of a decimal
    expect_rejected(bad, "convexity");
    bad = future;
    bad.reference_start = ql::Date();
    expect_rejected(bad, "start");
    bad = future;
    bad.reference_end = ql::Date();
    expect_rejected(bad, "end");
    bad = future;
    std::swap(bad.reference_start, bad.reference_end);
    expect_rejected(bad, "reversed");

    EXPECT_FALSE(bootstrap_sofr_curve({}, {future}, {}, ql::Date()).success);
    EXPECT_FALSE(bootstrap_sofr_curve({{ql::Date(), 0.043}}, {future}, {}, settle).success);
    // 4.3 is a percentage passed as a decimal
    EXPECT_FALSE(
        bootstrap_sofr_curve({{ql::Date(28, ql::February, 2025), 4.3}}, {future}, {}, settle)
            .success);
    EXPECT_FALSE(bootstrap_sofr_curve({}, {}, make_quotes({{"1Y", 4.3}}), settle).success);
    EXPECT_FALSE(bootstrap_ois_curve(make_quotes({{"1Y", 4.3}}), Currency::EUR, ql::Actual360(),
                                     ql::Calendar(), settle)
                     .success);
    EXPECT_FALSE(bootstrap_ois_curve(make_quotes({{"1Y", 0.03}}), Currency::EUR, ql::Actual360(),
                                     ql::Calendar(), ql::Date())
                     .success);
}

TEST(SOFRBootstrapTest, AcceptsNegativeAndHighRates) {
    const ql::Date start(19, ql::March, 2025);
    const ql::Date end(18, ql::June, 2025);
    for (const double rate : {-0.0075, 0.0, 0.20}) {
        const auto futures = bootstrap_sofr_curve(
            {}, {make_future(SOFRFuturesType::SR3, 100.0 * (1.0 - rate), start, end)}, {}, settle);
        EXPECT_TRUE(futures.success) << rate << ": " << futures.error_message;
        const auto swaps =
            bootstrap_ois_curve(make_quotes({{"1Y", rate}, {"5Y", rate}, {"30Y", rate}}),
                                Currency::EUR, ql::Actual360(), ql::Calendar(), settle);
        EXPECT_TRUE(swaps.success) << rate << ": " << swaps.error_message;
    }
}

TEST(SOFRBootstrapTest, ReportsErrors) {
    const auto empty = bootstrap_sofr_curve({}, {}, {}, settle);
    EXPECT_FALSE(empty.success);
    EXPECT_FALSE(empty.error_message.empty());

    const auto bad_tenor = bootstrap_sofr_curve({}, {}, make_quotes({{"1Mfoo", 0.04}}), settle);
    EXPECT_FALSE(bad_tenor.success);
    EXPECT_EQ(bad_tenor.curve, nullptr);
    EXPECT_NE(bad_tenor.error_message.find("1Mfoo"), std::string::npos);
}

TEST(OISBootstrapTest, SwapStartFollowsCurrencySettlement) {
    // The 1Y pillar is one year after T+0 for SONIA, T+1 for CORRA and T+2 for ESTR
    const auto pillar = [](Currency ccy) {
        const auto result = bootstrap_ois_curve(make_quotes({{"1Y", 0.03}}), ccy,
                                                ql::Actual365Fixed(), ql::Calendar(), settle);
        EXPECT_TRUE(result.success) << result.error_message;
        return result.pillar_dates.back();
    };
    EXPECT_EQ(pillar(Currency::GBP), ql::Date(3, ql::March, 2026));
    EXPECT_EQ(pillar(Currency::CAD), ql::Date(4, ql::March, 2026));
    EXPECT_EQ(pillar(Currency::EUR), ql::Date(5, ql::March, 2026));
}

TEST(OISBootstrapTest, OneYearSwapRepricesInClosedForm) {
    const auto result = bootstrap_ois_curve(make_quotes({{"1Y", 0.045}}), Currency::GBP,
                                            ql::Actual365Fixed(), ql::Calendar(), settle);
    ASSERT_TRUE(result.success) << result.error_message;
    EXPECT_NEAR(result.discount_factors.back(), 1.0 / 1.045, 1e-10);
}

TEST(OISBootstrapTest, SettleDateFixingIsNotUsed) {
    // SONIA swaps start on the settlement date, whose fixing is published a day later
    ql::Sonia sonia;
    sonia.addFixing(settle, 0.20);
    const auto result = bootstrap_ois_curve(make_quotes({{"1Y", 0.045}}), Currency::GBP,
                                            ql::Actual365Fixed(), ql::Calendar(), settle);
    ASSERT_TRUE(result.success) << result.error_message;
    EXPECT_NEAR(result.discount_factors.back(), 1.0 / 1.045, 1e-10);
    EXPECT_DOUBLE_EQ(sonia.timeSeries()[settle], 0.20);
    ql::IndexManager::instance().clearHistories();
}

TEST(OISBootstrapTest, SupportsAllG10Currencies) {
    for (const auto ccy :
         {Currency::USD, Currency::EUR, Currency::GBP, Currency::JPY, Currency::CHF, Currency::AUD,
          Currency::CAD, Currency::NZD, Currency::NOK, Currency::SEK}) {
        const auto result = bootstrap_ois_curve(make_quotes({{"1Y", 0.03}, {"5Y", 0.032}}), ccy,
                                                ql::Actual365Fixed(), ql::Calendar(), settle);
        EXPECT_TRUE(result.success)
            << finkit::types::currency_to_string(ccy) << ": " << result.error_message;
    }
}

TEST(OISBootstrapTest, UsesSuppliedCalendar) {
    // Close the T+1 day: T+2 settlement slips from 5 to 6 March
    ql::BespokeCalendar calendar("one-holiday");
    calendar.addWeekend(ql::Saturday);
    calendar.addWeekend(ql::Sunday);
    calendar.addHoliday(ql::Date(4, ql::March, 2025));
    const auto result = bootstrap_ois_curve(make_quotes({{"1Y", 0.03}}), Currency::EUR,
                                            ql::Actual360(), calendar, settle);
    ASSERT_TRUE(result.success) << result.error_message;
    EXPECT_EQ(result.pillar_dates.back(), ql::Date(6, ql::March, 2026));
    EXPECT_EQ(result.curve->calendar(), calendar);
}

TEST(CurveConfigTest, EveryVariableAndInterpolationRepricesInputs) {
    using Interpolation = CurveConfig::Interpolation;
    using Variable = CurveConfig::InterpolationVariable;
    for (const auto variable :
         {Variable::DiscountFactors, Variable::ZeroRates, Variable::ForwardRates}) {
        for (const auto interpolation : {Interpolation::Linear, Interpolation::LogLinear,
                                         Interpolation::Cubic, Interpolation::MonotonicCubic}) {
            CurveConfig config;
            config.variable = variable;
            config.interpolation = interpolation;
            if (variable == Variable::ForwardRates && interpolation == Interpolation::LogLinear) {
                continue; // Unsupported, see below
            }
            const auto result = bootstrap_ois_curve(
                make_quotes({{"1Y", 0.040}, {"2Y", 0.042}, {"5Y", 0.045}}), Currency::GBP,
                ql::Actual365Fixed(), ql::Calendar(), settle, config);
            ASSERT_TRUE(result.success)
                << static_cast<int>(variable) << "/" << static_cast<int>(interpolation) << ": "
                << result.error_message;
            // 1Y and 2Y annual par swaps in closed form
            const auto& df = result.discount_factors;
            const double t1 = (result.pillar_dates[1] - settle) / 365.0;
            const double t2 = (result.pillar_dates[2] - result.pillar_dates[1]) / 365.0;
            EXPECT_NEAR(0.040 * t1 * df[1] + df[1], 1.0, 1e-9);
            EXPECT_NEAR(0.042 * (t1 * df[1] + t2 * df[2]) + df[2], 1.0, 1e-9);
        }
    }
}

TEST(CurveConfigTest, LogLinearForwardsAreRejectedClearly) {
    CurveConfig config; // Log-linear by default
    config.variable = CurveConfig::InterpolationVariable::ForwardRates;
    const auto result = bootstrap_sofr_curve({}, {}, make_quotes({{"1Y", 0.04}}), settle, config);
    EXPECT_FALSE(result.success);
    EXPECT_NE(result.error_message.find("not supported"), std::string::npos);
}

TEST(CurveConfigTest, VariableChangesInterpolatedValues) {
    const auto mid_discount = [](CurveConfig::InterpolationVariable variable) {
        CurveConfig config;
        config.interpolation = CurveConfig::Interpolation::Linear;
        config.variable = variable;
        const auto result = bootstrap_sofr_curve({}, {}, make_quotes({{"1Y", 0.03}, {"10Y", 0.05}}),
                                                 settle, config);
        EXPECT_TRUE(result.success) << result.error_message;
        return result.curve->discount(settle + 5 * ql::Years);
    };
    const double discount = mid_discount(CurveConfig::InterpolationVariable::DiscountFactors);
    const double zero = mid_discount(CurveConfig::InterpolationVariable::ZeroRates);
    const double forward = mid_discount(CurveConfig::InterpolationVariable::ForwardRates);
    EXPECT_GT(std::abs(discount - zero), 1e-4);
    EXPECT_GT(std::abs(zero - forward), 1e-4);
}

TEST(CurveConfigTest, CompoundingSetsReportedZeroRates) {
    const auto zero_rate_for = [](ql::Compounding compounding) {
        CurveConfig config;
        config.day_count = ql::Actual365Fixed();
        config.compounding = compounding;
        const auto result =
            bootstrap_sofr_curve({}, {}, make_quotes({{"5Y", 0.04}}), settle, config);
        EXPECT_TRUE(result.success) << result.error_message;
        const double t = (result.pillar_dates.back() - settle) / 365.0;
        return std::pair{result.zero_rates.back(), std::pair{result.discount_factors.back(), t}};
    };
    const auto [continuous, c] = zero_rate_for(ql::Continuous);
    EXPECT_NEAR(continuous, -std::log(c.first) / c.second, 1e-10);
    const auto [annual, a] = zero_rate_for(ql::Compounded);
    EXPECT_NEAR(annual, std::pow(a.first, -1.0 / a.second) - 1.0, 1e-10);
    EXPECT_GT(annual, continuous + 5e-4);
}

TEST(EvaluationDateTest, RestoredAndCurveUnaffectedByLaterChanges) {
    const ql::Date original(2, ql::June, 2025);
    ql::Settings::instance().evaluationDate() = original;

    const auto sofr =
        bootstrap_sofr_curve({}, {}, make_quotes({{"1Y", 0.04}, {"5Y", 0.038}}), settle);
    const auto ois = bootstrap_ois_curve(make_quotes({{"1Y", 0.04}}), Currency::GBP,
                                         ql::Actual365Fixed(), ql::Calendar(), settle);
    (void)bootstrap_sofr_curve({}, {}, make_quotes({{"bad", 0.04}}), settle);
    EXPECT_EQ(ql::Settings::instance().evaluationDate().value(), original);

    ASSERT_TRUE(sofr.success);
    ASSERT_TRUE(ois.success);
    ql::Settings::instance().evaluationDate() = ql::Date(1, ql::December, 2025);
    EXPECT_EQ(sofr.curve->referenceDate(), settle);
    for (std::size_t i = 0; i < sofr.pillar_dates.size(); ++i) {
        EXPECT_DOUBLE_EQ(sofr.curve->discount(sofr.pillar_dates[i]), sofr.discount_factors[i]);
    }
    EXPECT_DOUBLE_EQ(ois.curve->discount(ois.pillar_dates.back()), ois.discount_factors.back());
    ql::Settings::instance().resetEvaluationDate();
}

} // namespace
