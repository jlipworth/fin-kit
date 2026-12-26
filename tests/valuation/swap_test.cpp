#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <ql/quantlib.hpp>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

import finkit.bootstrap;
import finkit.types;
import finkit.valuation;

namespace {

using namespace finkit::valuation;
using finkit::types::currency_to_string;
using finkit::types::get_convention;
using finkit::types::OISQuote;
namespace ql = QuantLib;

using CurveHandle = ql::Handle<ql::YieldTermStructure>;

const ql::Date today(3, ql::March, 2025);

const std::vector<Currency> all_currencies = {
    Currency::USD, Currency::EUR, Currency::GBP, Currency::JPY, Currency::CHF,
    Currency::AUD, Currency::CAD, Currency::NZD, Currency::NOK, Currency::SEK};

auto flat_curve(double rate) -> CurveHandle {
    return CurveHandle(
        ql::ext::make_shared<ql::FlatForward>(today, rate, ql::Actual365Fixed(), ql::Continuous));
}

auto make_spec(bool pay_fixed, double fixed_rate = 0.04, int tenor_years = 5) -> OISSwapSpec {
    return {.currency = Currency::USD,
            .index = OvernightIndex::SOFR,
            .notional = 1e6,
            .fixed_rate = fixed_rate,
            .tenor_years = tenor_years,
            .pay_fixed = pay_fixed};
}

TEST(OISSwapTest, ParSwapHasZeroValue) {
    const auto curve = flat_curve(0.04);
    const double par = par_swap_rate(5, curve, curve, Currency::USD, OvernightIndex::SOFR, today);
    const auto result = value_ois_swap(make_spec(true, par), curve, curve, today);
    ASSERT_TRUE(result.success) << result.error_message;
    EXPECT_NEAR(result.npv, 0.0, 1e-6);
    EXPECT_NEAR(result.par_rate, par, 1e-12);
    EXPECT_NEAR(result.fixed_leg_npv + result.floating_leg_npv, result.npv, 1e-8);
    EXPECT_EQ(result.effective_date, ql::Date(5, ql::March, 2025));
    EXPECT_EQ(result.maturity_date, ql::Date(5, ql::March, 2030));
}

TEST(OISSwapTest, DV01IsParallelCurveShift) {
    // Off-market, so shifting the curve differs clearly from bumping the fixed rate
    for (const double fixed_rate : {0.0, 0.04, 0.08}) {
        const auto spec = make_spec(true, fixed_rate, 10);
        const auto result = value_ois_swap(spec, flat_curve(0.04), flat_curve(0.04), today);
        const auto shifted = value_ois_swap(spec, flat_curve(0.0401), flat_curve(0.0401), today);
        ASSERT_TRUE(result.success) << result.error_message;
        EXPECT_NEAR(result.dv01, shifted.npv - result.npv, 1e-6);
        EXPECT_GT(result.dv01, 0.0);
    }
    const auto low =
        value_ois_swap(make_spec(true, 0.0, 10), flat_curve(0.04), flat_curve(0.04), today);
    const auto high =
        value_ois_swap(make_spec(true, 0.08, 10), flat_curve(0.04), flat_curve(0.04), today);
    EXPECT_GT(high.dv01, low.dv01 * 1.2);
}

TEST(OISSwapTest, LegBpvs) {
    const auto curve = flat_curve(0.04);
    const auto payer = value_ois_swap(make_spec(true), curve, curve, today);
    const auto bumped = value_ois_swap(make_spec(true, 0.0401), curve, curve, today);
    EXPECT_NEAR(payer.fixed_leg_bpv, bumped.fixed_leg_npv - payer.fixed_leg_npv, 1e-6);
    EXPECT_LT(payer.fixed_leg_bpv, 0.0);
    EXPECT_GT(payer.floating_leg_bpv, 0.0);
    // Same dates and day count on both legs
    EXPECT_NEAR(payer.floating_leg_bpv, -payer.fixed_leg_bpv, 1e-6);

    const auto receiver = value_ois_swap(make_spec(false), curve, curve, today);
    EXPECT_NEAR(receiver.dv01, -payer.dv01, 1e-8);
    EXPECT_NEAR(receiver.npv, -payer.npv, 1e-8);
    EXPECT_NEAR(receiver.fixed_leg_bpv, -payer.fixed_leg_bpv, 1e-8);
}

TEST(OISSwapTest, EveryCurrencyStartsOnItsPublishedDate) {
    // Traded Monday 3 March 2025, a week without holidays in any of these centers. Sources for
    // the start lags are with ConventionTest.MatchesPublishedConventions in types_test.cpp; CAD
    // is not confirmed.
    const ql::Date monday(3, ql::March, 2025);
    const ql::Date tuesday(4, ql::March, 2025);
    const ql::Date wednesday(5, ql::March, 2025);
    const std::vector<std::pair<Currency, ql::Date>> starts = {
        {Currency::USD, wednesday}, {Currency::EUR, wednesday}, {Currency::GBP, monday},
        {Currency::JPY, wednesday}, {Currency::CHF, wednesday}, {Currency::AUD, tuesday},
        {Currency::CAD, tuesday},   {Currency::NZD, wednesday}, {Currency::NOK, wednesday},
        {Currency::SEK, wednesday}};
    ASSERT_EQ(starts.size(), all_currencies.size());
    const auto curve = flat_curve(0.03);
    for (const auto& [ccy, start] : starts) {
        const auto& convention = get_convention(ccy);
        OISSwapSpec spec;
        spec.currency = ccy;
        spec.index = convention.ois_index;
        spec.tenor_years = 2;
        spec.fixed_rate = 0.03;
        const auto result = value_ois_swap(spec, curve, curve, today);
        ASSERT_TRUE(result.success) << currency_to_string(ccy) << ": " << result.error_message;
        EXPECT_EQ(result.effective_date, start) << currency_to_string(ccy);
        EXPECT_EQ(result.maturity_date, start + 2 * ql::Years) << currency_to_string(ccy);
    }
}

TEST(OISSwapTest, NordicAndSwissIndicesAreNotSofr) {
    const auto curve = flat_curve(0.03);
    EXPECT_EQ(get_ql_overnight_index(OvernightIndex::SARON, curve)->currency(), ql::CHFCurrency());
    EXPECT_EQ(get_ql_overnight_index(OvernightIndex::NOWA, curve)->currency(), ql::NOKCurrency());
    EXPECT_EQ(get_ql_overnight_index(OvernightIndex::SWESTR, curve)->currency(), ql::SEKCurrency());
    EXPECT_EQ(get_ois_day_counter(Currency::NOK), ql::Actual365Fixed());
    EXPECT_EQ(get_calendar(Currency::CHF), ql::Switzerland());
}

TEST(OISSwapTest, FailuresAreExplicit) {
    const auto curve = flat_curve(0.04);
    auto mismatched = make_spec(true);
    mismatched.currency = Currency::GBP; // Index left at SOFR
    const auto result = value_ois_swap(mismatched, curve, curve, today);
    EXPECT_FALSE(result.success);
    EXPECT_NE(result.error_message.find("GBP"), std::string::npos);
    EXPECT_EQ(result.npv, 0.0);

    EXPECT_FALSE(value_ois_swap(make_spec(true, 0.04, 0), curve, curve, today).success);
    EXPECT_FALSE(value_ois_swap(make_spec(true), CurveHandle(), curve, today).success);

    EXPECT_THROW((void)par_swap_rate(5, curve, curve, Currency::GBP, OvernightIndex::SOFR, today),
                 std::invalid_argument);
    EXPECT_THROW((void)par_swap_curve({1, 0}, curve, Currency::USD, OvernightIndex::SOFR, today),
                 std::invalid_argument);
    EXPECT_THROW((void)portfolio_dv01({make_spec(true), mismatched}, curve, today),
                 std::invalid_argument);
}

TEST(ParSwapCurveTest, RepricesBootstrapInputs) {
    const std::vector<std::pair<int, double>> market = {
        {1, 0.031}, {2, 0.032}, {5, 0.034}, {10, 0.036}};
    std::vector<OISQuote> quotes;
    std::vector<int> tenors;
    for (const auto& [years, rate] : market) {
        OISQuote quote;
        quote.tenor = std::to_string(years) + "Y";
        quote.rate = rate;
        quotes.push_back(quote);
        tenors.push_back(years);
    }

    for (const auto ccy : all_currencies) {
        const auto& convention = get_convention(ccy);
        const auto built = finkit::bootstrap::bootstrap_ois_curve(quotes, ccy, convention.day_count,
                                                                  convention.calendar, today);
        ASSERT_TRUE(built.success) << currency_to_string(ccy) << ": " << built.error_message;

        const auto rates =
            par_swap_curve(tenors, CurveHandle(built.curve), ccy, convention.ois_index, today);
        ASSERT_EQ(rates.size(), market.size());
        for (std::size_t i = 0; i < rates.size(); ++i) {
            EXPECT_NEAR(rates[i], market[i].second, 1e-9)
                << currency_to_string(ccy) << " " << market[i].first << "Y";
        }
    }
}

TEST(OISSwapTest, RejectsUnusableNotionalsAndRates) {
    const auto curve = flat_curve(0.04);
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double infinity = std::numeric_limits<double>::infinity();
    const auto expect_rejected = [&](const OISSwapSpec& spec, const std::string& field) {
        const auto result = value_ois_swap(spec, curve, curve, today);
        EXPECT_FALSE(result.success);
        EXPECT_NE(result.error_message.find(field), std::string::npos) << result.error_message;
        EXPECT_EQ(result.npv, 0.0);
        EXPECT_THROW((void)portfolio_dv01({make_spec(true), spec}, curve, today),
                     std::invalid_argument);
    };
    for (const double notional : {0.0, -1e6, nan, infinity}) {
        auto spec = make_spec(true);
        spec.notional = notional;
        expect_rejected(spec, "notional");
    }
    for (const double rate : {nan, infinity, -infinity}) {
        expect_rejected(make_spec(true, rate), "fixed rate");
    }
    EXPECT_TRUE(value_ois_swap(make_spec(true, -0.005), curve, curve, today).success);
}

TEST(OISSwapTest, ValuationDateFixingIsNotUsed) {
    // SONIA swaps accrue from the valuation date, whose fixing is published a day later
    const auto curve = flat_curve(0.04);
    OISSwapSpec spec = make_spec(true, 0.04, 1);
    spec.currency = Currency::GBP;
    spec.index = OvernightIndex::SONIA;
    const auto par = [&] {
        return par_swap_rate(1, curve, curve, Currency::GBP, OvernightIndex::SONIA, today);
    };
    const auto clean = value_ois_swap(spec, curve, curve, today);
    const double clean_par = par();
    ASSERT_TRUE(clean.success) << clean.error_message;
    // One annual payment: the par rate is the simple rate over the year
    EXPECT_NEAR(clean_par, std::exp(0.04) - 1.0, 1e-12);

    ql::Sonia sonia;
    sonia.addFixing(today, 0.20);
    EXPECT_DOUBLE_EQ(value_ois_swap(spec, curve, curve, today).npv, clean.npv);
    EXPECT_DOUBLE_EQ(par(), clean_par);
    EXPECT_DOUBLE_EQ(portfolio_dv01({spec}, curve, today), clean.dv01);
    EXPECT_DOUBLE_EQ(sonia.timeSeries()[today], 0.20);
    EXPECT_EQ(sonia.timeSeries().size(), 1U);
    ql::IndexManager::instance().clearHistories();
}

TEST(OISSwapTest, RequiresAValuationDate) {
    const auto curve = flat_curve(0.04);
    const ql::Date unset;
    EXPECT_FALSE(value_ois_swap(make_spec(true), curve, curve, unset).success);
    EXPECT_THROW((void)par_swap_rate(5, curve, curve, Currency::USD, OvernightIndex::SOFR, unset),
                 std::invalid_argument);
    EXPECT_THROW((void)portfolio_dv01({make_spec(true)}, curve, unset), std::invalid_argument);
}

TEST(PortfolioDV01Test, RejectsMixedCurrencies) {
    // One curve cannot price both, and USD and GBP risk do not add
    const auto curve = flat_curve(0.035);
    OISSwapSpec sonia = make_spec(false, 0.03, 7);
    sonia.currency = Currency::GBP;
    sonia.index = OvernightIndex::SONIA;
    EXPECT_THROW((void)portfolio_dv01({make_spec(true), sonia}, curve, today),
                 std::invalid_argument);
    EXPECT_NEAR(portfolio_dv01({sonia}, curve, today),
                value_ois_swap(sonia, curve, curve, today).dv01, 1e-8);
}

TEST(PortfolioDV01Test, RejectsAMismatchedIndexAnywhere) {
    auto mismatched = make_spec(true);
    mismatched.index = OvernightIndex::SONIA;
    const auto curve = flat_curve(0.035);
    EXPECT_THROW((void)portfolio_dv01({make_spec(true), mismatched}, curve, today),
                 std::invalid_argument);
}

TEST(PortfolioDV01Test, SumsSignedRisk) {
    const auto curve = flat_curve(0.035);
    const std::vector<OISSwapSpec> swaps = {make_spec(true), make_spec(false, 0.03, 7),
                                            make_spec(true, 0.02, 10)};

    double expected = 0.0;
    for (const auto& spec : swaps) {
        expected += value_ois_swap(spec, curve, curve, today).dv01;
    }
    EXPECT_NEAR(portfolio_dv01(swaps, curve, today), expected, 1e-8);
    EXPECT_NEAR(portfolio_dv01({make_spec(true), make_spec(false)}, curve, today), 0.0, 1e-8);
    EXPECT_EQ(portfolio_dv01({}, curve, today), 0.0);
}

TEST(SwapEvaluationDateTest, AlwaysRestored) {
    const ql::Date original(2, ql::June, 2025);
    ql::Settings::instance().evaluationDate() = original;
    const auto curve = flat_curve(0.04);

    (void)value_ois_swap(make_spec(true), curve, curve, today);
    (void)value_ois_swap(make_spec(true, 0.04, -1), curve, curve, today);
    (void)par_swap_rate(5, curve, curve, Currency::USD, OvernightIndex::SOFR, today);
    (void)portfolio_dv01({make_spec(true)}, curve, today);
    EXPECT_THROW((void)par_swap_rate(0, curve, curve, Currency::USD, OvernightIndex::SOFR, today),
                 std::invalid_argument);
    EXPECT_EQ(ql::Settings::instance().evaluationDate().value(), original);
    ql::Settings::instance().resetEvaluationDate();
}

} // namespace
