#include <cmath>
#include <gtest/gtest.h>
#include <ql/quantlib.hpp>

import finkit.curves;

namespace {

using namespace finkit::curves;
namespace ql = QuantLib;

TEST(CurvesTest, G10PairsReturnsNinePairs) {
    auto pairs = g10_pairs();
    EXPECT_EQ(pairs.size(), 9);
}

TEST(CurvesTest, CurrencyToString) {
    EXPECT_EQ(currency_to_string(Currency::USD), "USD");
    EXPECT_EQ(currency_to_string(Currency::EUR), "EUR");
    EXPECT_EQ(currency_to_string(Currency::JPY), "JPY");
}

TEST(CurvesTest, StringToCurrency) {
    EXPECT_EQ(string_to_currency("CHF"), Currency::CHF);
    EXPECT_FALSE(string_to_currency("XXX").has_value());
}

TEST(CurvesTest, ReexportsCIPBasis) {
    FXSwap swap;
    swap.base = Currency::EUR;
    swap.quote = Currency::USD;
    swap.spot_rate = 1.08;
    swap.near_date = ql::Date(3, ql::March, 2025);
    swap.far_date = ql::Date(3, ql::March, 2026); // 365 days on ACT/360

    InterestRate eur;
    eur.currency = Currency::EUR;
    eur.rate_mid = eur.rate_bid = eur.rate_ask = 0.02;
    InterestRate usd;
    usd.currency = Currency::USD;
    usd.rate_mid = usd.rate_bid = usd.rate_ask = 0.03;

    // A flat forward earns the EUR rate in USD, 1% below the actual USD rate
    const auto result = calculate_cip_basis(swap, eur, usd);
    EXPECT_NEAR(result.cip_basis_bps, -100.0, 1e-9);
    EXPECT_EQ(result.arb_direction, "borrow_base_lend_quote");
    EXPECT_NEAR(result.arb_pnl_per_million, 10000.0 * 365.0 / 360.0, 1e-6);

    XCCYBasisSwap xccy;
    xccy.basis_spread = -10.0;
    xccy.spread_on_base_leg = true;
    EXPECT_NEAR(implied_funding_rate(xccy, 0.03), 0.031, 1e-15);
    EXPECT_TRUE(analyze_g10_basis(swap.near_date, "1Y", {}, {}, {}, usd).basis_by_pair.empty());
}

TEST(CurvesTest, CurveAccessors) {
    const ql::Date today(3, ql::March, 2025);
    const ql::Date end = today + 360;
    const ql::FlatForward curve(today, 0.04, ql::Actual360());
    EXPECT_NEAR(discount_factor(curve, end), std::exp(-0.04), 1e-14);
    EXPECT_NEAR(zero_rate(curve, end), 0.04, 1e-12);
    EXPECT_NEAR(forward_rate(curve, today, end), std::exp(0.04) - 1.0, 1e-12);
}

} // namespace
