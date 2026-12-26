#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <ql/quantlib.hpp>
#include <stdexcept>

import finkit.analysis;

namespace {

using namespace finkit::analysis;
namespace ql = QuantLib;

const ql::Date maturity(15, ql::November, 2034);
const ql::Date settle(15, ql::January, 2025); // 61 days into 15 Nov - 15 May (181 days)
constexpr double coupon = 0.04;
constexpr double accrued = 2.0 * 61.0 / 181.0;

// Street-convention dirty price: 20 semiannual coupons, the first after 120/181 of a period
auto street_dirty_price(double yield) -> double {
    double price = 0.0;
    for (int k = 0; k < 20; ++k) {
        const double periods = 120.0 / 181.0 + k;
        price += (2.0 + (k == 19 ? 100.0 : 0.0)) * std::pow(1.0 + yield / 2.0, -periods);
    }
    return price;
}

TEST(AnalysisTest, YieldFromPriceMidPeriod) {
    for (const double yield : {0.02, 0.0425, 0.07}) {
        const double clean = street_dirty_price(yield) - accrued;
        EXPECT_NEAR(yield_from_price(coupon, maturity, settle, clean), yield, 1e-8);
    }
}

TEST(AnalysisTest, ModifiedDurationMidPeriod) {
    const double yield = 0.0425;
    const double bump = 1e-5;
    const double expected = -(street_dirty_price(yield + bump) - street_dirty_price(yield - bump)) /
                            (2.0 * bump) / street_dirty_price(yield);
    EXPECT_NEAR(modified_duration(coupon, maturity, settle, yield), expected, 1e-6);
}

TEST(AnalysisTest, PriceBondDiscountsRegularCoupons) {
    const double rate = 0.043;
    const ql::Handle<ql::YieldTermStructure> curve(
        ql::ext::make_shared<ql::FlatForward>(settle, rate, ql::Actual365Fixed()));

    double dirty = 0.0;
    for (int k = 0; k < 20; ++k) {
        const ql::Date date = maturity - 6 * k * ql::Months;
        const double t = static_cast<double>(date - settle) / 365.0;
        dirty += (2.0 + (k == 0 ? 100.0 : 0.0)) * std::exp(-rate * t);
    }
    EXPECT_NEAR(price_bond(coupon, maturity, settle, curve), dirty - accrued, 1e-10);
}

TEST(AnalysisTest, IssueDateLimitsAccrual) {
    // Issued 16 Dec 2024 into a short first coupon: only 30 days accrued by settlement
    const ql::Date issue(16, ql::December, 2024);
    const ql::Handle<ql::YieldTermStructure> curve(
        ql::ext::make_shared<ql::FlatForward>(settle, 0.0, ql::Actual365Fixed()));
    // At zero rates clean price = remaining cash flows - accrued
    const double first_coupon = 2.0 * 150.0 / 181.0;
    EXPECT_NEAR(price_bond(coupon, maturity, settle, curve, issue),
                100.0 + first_coupon + 19 * 2.0 - 2.0 * 30.0 / 181.0, 1e-10);
}

TEST(AnalysisTest, RestoresEvaluationDate) {
    const ql::Date original(2, ql::June, 2025);
    ql::Settings::instance().evaluationDate() = original;
    const ql::Handle<ql::YieldTermStructure> curve(
        ql::ext::make_shared<ql::FlatForward>(settle, 0.04, ql::Actual365Fixed()));

    (void)price_bond(coupon, maturity, settle, curve);
    (void)yield_from_price(coupon, maturity, settle, 98.0);
    (void)modified_duration(coupon, maturity, settle, 0.04);
    EXPECT_ANY_THROW((void)yield_from_price(coupon, settle, settle, 98.0)); // Matured
    EXPECT_EQ(ql::Settings::instance().evaluationDate().value(), original);
    ql::Settings::instance().resetEvaluationDate();
}

TEST(AnalysisTest, RejectsMissingInputs) {
    const ql::Date unset;
    const ql::Date issue(15, ql::November, 2024); // Lets the bond itself be built without a date
    const ql::Handle<ql::YieldTermStructure> curve(
        ql::ext::make_shared<ql::FlatForward>(settle, 0.04, ql::Actual365Fixed()));
    EXPECT_THROW((void)price_bond(coupon, maturity, unset, curve, issue), std::invalid_argument);
    EXPECT_THROW((void)yield_from_price(coupon, maturity, unset, 98.0, issue),
                 std::invalid_argument);
    EXPECT_THROW((void)modified_duration(coupon, maturity, unset, 0.04, issue),
                 std::invalid_argument);
    for (const double price : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()}) {
        EXPECT_THROW((void)yield_from_price(coupon, maturity, settle, price),
                     std::invalid_argument);
    }
}

TEST(AnalysisTest, ReexportsBasisFunctions) {
    EXPECT_NEAR(conversion_factor(0.06, ql::Date(1, ql::March, 2035), ql::Date(1, ql::March, 2025)),
                1.0, 1e-12);
    EXPECT_DOUBLE_EQ(to_32nds(1.0), 32.0);
    EXPECT_TRUE(analyze_basket(FuturesContract{}, {}, settle, 0.04).bonds.empty());
}

} // namespace
