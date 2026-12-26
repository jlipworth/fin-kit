#include <cmath>
#include <functional>
#include <gtest/gtest.h>
#include <limits>
#include <ql/quantlib.hpp>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

import finkit.basis;
import finkit.types;

namespace {

using namespace finkit::basis;
namespace ql = QuantLib;

// ============================================================================
// Conversion factors
// ============================================================================

const ql::Date delivery_month(1, ql::March, 2025);

// Independent reference: discount every cash flow at 6% semiannual, less accrued
auto brute_force_cf(double coupon, int rounded_months) -> double {
    const int to_coupon = rounded_months % 6;
    double price = 0.0;
    for (int month = to_coupon; month <= rounded_months; month += 6) {
        price += coupon / 2.0 * std::pow(1.03, -month / 6.0);
    }
    price += std::pow(1.03, -rounded_months / 6.0);
    return price - coupon / 2.0 * (6.0 - to_coupon) / 6.0;
}

TEST(ConversionFactorTest, SixPercentCouponIsOne) {
    for (const int years : {2, 5, 10, 30}) {
        const ql::Date maturity(1, ql::March, 2025 + years);
        EXPECT_NEAR(conversion_factor(0.06, maturity, delivery_month), 1.0, 1e-12) << years;
    }
}

TEST(ConversionFactorTest, KnownValues) {
    // 4% 10Y: 1.03^-20 + (2/3) x (1 - 1.03^-20)
    EXPECT_NEAR(conversion_factor(0.04, ql::Date(15, ql::March, 2035), delivery_month), 0.851225,
                1e-6);
    // 4.5% 10Y9M (z = 9, v = 3, 21 coupons after the first)
    EXPECT_NEAR(conversion_factor(0.045, ql::Date(15, ql::December, 2035), delivery_month),
                0.882333, 2e-6);
}

// Factors published by CME for the December 2008 contracts, as quoted in the test suite of
// rateslib (test_conversion_factors_cme_treasury)
TEST(ConversionFactorTest, MatchesPublishedFactors) {
    struct Published {
        double coupon;
        ql::Date maturity;
        TreasuryFuturesProduct product;
        double factor;
    };
    const ql::Date december(1, ql::December, 2008);
    for (const auto& [coupon, maturity, product, factor] : std::vector<Published>{
             {0.0150, ql::Date(31, ql::October, 2010), TreasuryFuturesProduct::TU, 0.9229},
             {0.0275, ql::Date(31, ql::October, 2013), TreasuryFuturesProduct::FV, 0.8653},
             {0.0375, ql::Date(15, ql::November, 2018), TreasuryFuturesProduct::TY, 0.8357},
             {0.0450, ql::Date(15, ql::May, 2038), TreasuryFuturesProduct::US, 0.7943}}) {
        EXPECT_NEAR(conversion_factor(coupon, maturity, december, product), factor, 5e-5);

        // The basket invoices on the published four-decimal factor
        Bond bond;
        bond.cusip = "PUBLISHED";
        bond.coupon = coupon;
        bond.maturity = maturity;
        bond.clean_price = 100.0;
        FuturesContract futures;
        futures.product = product;
        futures.price = 115.0;
        futures.first_delivery = december;
        const auto basket = analyze_basket(futures, {bond}, ql::Date(3, ql::November, 2008), 0.01);
        ASSERT_EQ(basket.bonds.size(), 1U);
        EXPECT_DOUBLE_EQ(basket.bonds[0].conversion_factor, factor);
    }
}

TEST(ConversionFactorTest, RequiresDates) {
    EXPECT_THROW((void)conversion_factor(0.04, ql::Date(), delivery_month), std::invalid_argument);
    EXPECT_THROW((void)conversion_factor(0.04, ql::Date(15, ql::May, 2034), ql::Date()),
                 std::invalid_argument);
}

TEST(ConversionFactorTest, MatchesDiscountedCashFlowsForEveryRemainder) {
    for (int months = 12; months < 372; ++months) {
        const ql::Date maturity = ql::Date(15, ql::March, 2025) + months * ql::Months;
        for (const double coupon : {0.0, 0.0125, 0.045, 0.06, 0.08}) {
            EXPECT_NEAR(
                conversion_factor(coupon, maturity, delivery_month, TreasuryFuturesProduct::FV),
                brute_force_cf(coupon, months), 1e-12)
                << months << " months, coupon " << coupon;
            EXPECT_NEAR(
                conversion_factor(coupon, maturity, delivery_month, TreasuryFuturesProduct::US),
                brute_force_cf(coupon, months / 3 * 3), 1e-12)
                << months << " months, coupon " << coupon;
        }
    }
}

TEST(ConversionFactorTest, RoundingDependsOnProduct) {
    // 4Y11M: monthly rounding keeps 59 months, quarterly rounds down to 57
    const ql::Date maturity(28, ql::February, 2030);
    for (const auto product : {TreasuryFuturesProduct::TU, TreasuryFuturesProduct::FV}) {
        EXPECT_NEAR(conversion_factor(0.04, maturity, delivery_month, product),
                    brute_force_cf(0.04, 59), 1e-12);
    }
    for (const auto product : {TreasuryFuturesProduct::TY, TreasuryFuturesProduct::TN,
                               TreasuryFuturesProduct::US, TreasuryFuturesProduct::WN}) {
        EXPECT_NEAR(conversion_factor(0.04, maturity, delivery_month, product),
                    brute_force_cf(0.04, 57), 1e-12);
    }
}

TEST(ConversionFactorTest, CountsFromFirstOfDeliveryMonth) {
    const ql::Date maturity(15, ql::March, 2055);
    EXPECT_DOUBLE_EQ(conversion_factor(0.045, maturity, ql::Date(1, ql::March, 2025)),
                     conversion_factor(0.045, maturity, ql::Date(31, ql::March, 2025)));
}

TEST(ConversionFactorTest, MaturedBondIsNotDeliverable) {
    EXPECT_EQ(conversion_factor(0.06, delivery_month, delivery_month), 0.0);
    EXPECT_EQ(conversion_factor(0.06, delivery_month - 1, delivery_month), 0.0);
}

// ============================================================================
// Treasury basis
// ============================================================================

constexpr double nan = std::numeric_limits<double>::quiet_NaN();
constexpr double infinity = std::numeric_limits<double>::infinity();

const ql::Date settle(1, ql::August, 2025);
const ql::Date delivery(1, ql::September, 2025);
constexpr double repo = 0.045;

// 4% due 15 Aug 2034: pays a coupon on 15 Aug 2025, between settle and delivery
auto make_bond(const std::string& cusip = "A", double clean_price = 98.0) -> Bond {
    Bond bond;
    bond.cusip = cusip;
    bond.coupon = 0.04;
    bond.maturity = ql::Date(15, ql::August, 2034);
    bond.issue_date = ql::Date(15, ql::August, 2024);
    bond.clean_price = clean_price;
    bond.accrued_interest = 2.0 * 167.0 / 181.0; // 15 Feb to 1 Aug
    return bond;
}

auto make_futures(double price = 112.0) -> FuturesContract {
    FuturesContract futures;
    futures.code = "TYU5";
    futures.product = TreasuryFuturesProduct::TY;
    futures.price = price;
    futures.first_delivery = delivery;
    return futures;
}

TEST(TreasuryBasisTest, GrossBasisUsesCleanPrice) {
    const auto bond = make_bond();
    EXPECT_NEAR(gross_basis(bond, make_futures(), 0.87), 98.0 - 112.0 * 0.87, 1e-12);
    EXPECT_DOUBLE_EQ(to_32nds(0.5), 16.0);
}

TEST(TreasuryBasisTest, AccruedFollowsSchedule) {
    const auto bond = make_bond();
    EXPECT_NEAR(accrued_interest_at(bond, settle), bond.accrued_interest, 1e-12);
    EXPECT_NEAR(accrued_interest_at(bond, delivery), 2.0 * 17.0 / 184.0, 1e-12);
    EXPECT_NEAR(accrued_interest_at(bond, ql::Date(15, ql::August, 2025)), 0.0, 1e-12);
}

TEST(TreasuryBasisTest, InterimCouponIncome) {
    const auto bond = make_bond();
    const ql::Date coupon_date(15, ql::August, 2025);
    EXPECT_NEAR(interim_coupon_income(bond, settle, delivery), 2.0, 1e-12);
    EXPECT_NEAR(interim_coupon_income(bond, settle, delivery, repo),
                2.0 * (1.0 + repo * 17.0 / 360.0), 1e-12);
    // The buyer settling on the coupon date does not receive it; the deliverer that day does
    EXPECT_EQ(interim_coupon_income(bond, coupon_date, delivery), 0.0);
    EXPECT_NEAR(interim_coupon_income(bond, settle, coupon_date), 2.0, 1e-12);
    EXPECT_EQ(interim_coupon_income(bond, delivery, settle), 0.0);
    // Two coupons over a longer hold, and never the redemption
    EXPECT_NEAR(interim_coupon_income(bond, settle, ql::Date(1, ql::March, 2026)), 4.0, 1e-12);
    EXPECT_NEAR(interim_coupon_income(bond, ql::Date(1, ql::August, 2034), bond.maturity), 2.0,
                1e-12);
}

TEST(TreasuryBasisTest, CarryIsCouponMinusFinancing) {
    const auto bond = make_bond();
    const double financing = bond.full_price() * repo * 31.0 / 360.0;
    const double coupon =
        2.0 * 17.0 / 184.0 - bond.accrued_interest + 2.0 * (1.0 + repo * 17.0 / 360.0);
    EXPECT_NEAR(carry_cost(bond, repo, settle, delivery), coupon - financing, 1e-12);

    // Free financing leaves pure coupon income; expensive financing turns carry negative
    EXPECT_GT(carry_cost(bond, 0.0, settle, delivery), 0.0);
    EXPECT_LT(carry_cost(bond, 0.10, settle, delivery), 0.0);
    EXPECT_EQ(carry_cost(bond, repo, delivery, delivery), 0.0);
}

TEST(TreasuryBasisTest, ImpliedRepoMatchesCashAndCarryLedger) {
    const auto bond = make_bond();
    const auto futures = make_futures();
    const double cf = 0.87;
    const double paid = bond.clean_price + bond.accrued_interest;
    const double invoice = futures.price * cf + 2.0 * 17.0 / 184.0;

    // Finance the purchase for 31 days and invest the 15 Aug coupon for 17, both at the
    // implied repo rate: the trade must break even exactly
    const double r = implied_repo_rate(bond, futures, cf, settle, delivery);
    EXPECT_NEAR(paid * (1.0 + r * 31.0 / 360.0), invoice + 2.0 * (1.0 + r * 17.0 / 360.0), 1e-12);
    EXPECT_NEAR(r, (invoice + 2.0 - paid) / (paid * 31.0 / 360.0 - 2.0 * 17.0 / 360.0), 1e-12);
}

TEST(TreasuryBasisTest, ImpliedRepoBreaksEvenWithSeveralCoupons) {
    const auto bond = make_bond();
    const auto futures = make_futures();
    const double cf = 0.87;
    const ql::Date far_delivery(1, ql::March, 2026); // After the Aug 2025 and Feb 2026 coupons
    const double r = implied_repo_rate(bond, futures, cf, settle, far_delivery);
    const auto grow = [&](const ql::Date& from) {
        return 1.0 + r * (far_delivery - from) / 360.0;
    };
    EXPECT_NEAR(bond.full_price() * grow(settle),
                futures.price * cf + accrued_interest_at(bond, far_delivery) +
                    2.0 * grow(ql::Date(15, ql::August, 2025)) +
                    2.0 * grow(ql::Date(15, ql::February, 2026)),
                1e-12);
}

TEST(TreasuryBasisTest, BasketImpliedRepoIgnoresTheFinancingRate) {
    const auto bond = make_bond();
    const auto futures = make_futures();
    const auto reference = analyze_basket(futures, {bond}, settle, 0.0);
    ASSERT_EQ(reference.bonds.size(), 1U);
    EXPECT_DOUBLE_EQ(
        reference.bonds[0].implied_repo,
        implied_repo_rate(bond, futures, reference.bonds[0].conversion_factor, settle, delivery));
    for (const double rate : {-0.01, 0.045, 0.25}) {
        const auto basket = analyze_basket(futures, {bond}, settle, rate);
        ASSERT_EQ(basket.bonds.size(), 1U);
        EXPECT_DOUBLE_EQ(basket.bonds[0].implied_repo, reference.bonds[0].implied_repo) << rate;
        EXPECT_DOUBLE_EQ(basket.ctd_implied_repo, reference.ctd_implied_repo) << rate;
    }
}

TEST(TreasuryBasisTest, ImpliedRepoGuards) {
    auto bond = make_bond();
    const auto futures = make_futures();
    EXPECT_EQ(implied_repo_rate(bond, futures, 0.87, delivery, delivery), 0.0);
    EXPECT_EQ(implied_repo_rate(bond, futures, 0.87, delivery, settle), 0.0);
    bond.clean_price = 0.0;
    bond.accrued_interest = 0.0;
    EXPECT_EQ(implied_repo_rate(bond, futures, 0.87, settle, delivery), 0.0);
    for (const double price : {-5.0, nan, infinity}) {
        bond.clean_price = price;
        EXPECT_EQ(implied_repo_rate(bond, futures, 0.87, settle, delivery), 0.0) << price;
    }
    // Neither a missing futures price nor a missing factor defines an invoice
    for (const double bad : {nan, infinity, 0.0, -1.0}) {
        EXPECT_EQ(implied_repo_rate(make_bond(), make_futures(bad), 0.87, settle, delivery), 0.0);
        EXPECT_EQ(implied_repo_rate(make_bond(), make_futures(), bad, settle, delivery), 0.0);
    }
}

TEST(TreasuryBasisTest, RejectsUnsetDates) {
    const auto bond = make_bond();
    const ql::Date unset;
    EXPECT_THROW((void)accrued_interest_at(bond, unset), std::invalid_argument);
    EXPECT_THROW((void)interim_coupon_income(bond, unset, delivery), std::invalid_argument);
    EXPECT_THROW((void)interim_coupon_income(bond, settle, unset), std::invalid_argument);
    EXPECT_THROW((void)implied_repo_rate(bond, make_futures(), 0.87, unset, delivery),
                 std::invalid_argument);
    EXPECT_THROW((void)implied_repo_rate(bond, make_futures(), 0.87, settle, unset),
                 std::invalid_argument);
    EXPECT_THROW((void)carry_cost(bond, repo, unset, delivery), std::invalid_argument);
    EXPECT_THROW((void)carry_cost(bond, repo, settle, unset), std::invalid_argument);
}

TEST(TreasuryBasisTest, RejectsMissingPrices) {
    for (const double bad : {0.0, -1.0, nan, infinity}) {
        EXPECT_THROW((void)carry_cost(make_bond("A", bad), repo, settle, delivery),
                     std::invalid_argument);
        EXPECT_THROW((void)gross_basis(make_bond("A", bad), make_futures(), 0.87),
                     std::invalid_argument);
        EXPECT_THROW((void)gross_basis(make_bond(), make_futures(bad), 0.87),
                     std::invalid_argument);
        EXPECT_THROW((void)gross_basis(make_bond(), make_futures(), bad), std::invalid_argument);
    }
}

// Constants from a separate street-convention calculation: 167/181 of the 2.0 coupon accrued at
// settlement, 17/184 at delivery, factor 0.8653, 31 days of financing at 4.5% and the 15 August
// coupon reinvested for 17 days
TEST(TreasuryBasisTest, SettlementAccruedComesFromTheSchedule) {
    auto missing = make_bond("MISSING");
    missing.accrued_interest = 0.0;
    auto stale = make_bond("STALE");
    stale.dirty_price = 98.5;
    auto bad_cache = make_bond("BADCACHE");
    bad_cache.dirty_price = 0.0;
    const auto basket = analyze_basket(
        make_futures(), {missing, stale, bad_cache, make_bond("CHEAP", 97.0)}, settle, repo);
    ASSERT_EQ(basket.bonds.size(), 4U);
    EXPECT_EQ(basket.ctd_cusip, "CHEAP");
    EXPECT_NEAR(basket.bonds[0].carry, -0.0392968112, 1e-9);
    EXPECT_NEAR(basket.bonds[0].net_basis, 0.1256968112, 1e-9);
    EXPECT_NEAR(basket.bonds[0].implied_repo, 0.0300667329, 1e-9);
    for (std::size_t i = 1; i < 4; ++i) {
        EXPECT_NEAR(basket.bonds[i].carry, -0.0431718112, 1e-9) << basket.bonds[i].cusip;
        EXPECT_NEAR(basket.bonds[i].net_basis, 1.1295718112, 1e-9) << basket.bonds[i].cusip;
        EXPECT_NEAR(basket.bonds[i].implied_repo, -0.0878385159, 1e-9) << basket.bonds[i].cusip;
        EXPECT_NEAR(basket.bonds[i].invoice_price, 97.0983826087, 1e-9);
    }
    // The single-bond functions follow the same rule
    EXPECT_NEAR(carry_cost(missing, repo, settle, delivery), -0.0431718112, 1e-9);
    EXPECT_NEAR(implied_repo_rate(missing, make_futures(), 0.8653, settle, delivery), -0.0878385159,
                1e-9);
}

TEST(TreasuryBasisTest, UnsetDatesSkipTheWholeBasket) {
    auto undated = make_futures();
    undated.first_delivery = ql::Date();
    for (const auto& basket :
         {analyze_basket(make_futures(), {make_bond("A"), make_bond("B")}, ql::Date(), repo),
          analyze_basket(undated, {make_bond("A"), make_bond("B")}, settle, repo)}) {
        EXPECT_TRUE(basket.bonds.empty());
        EXPECT_FALSE(basket.ctd_cusip.has_value());
        EXPECT_EQ(basket.skipped_cusips, (std::vector<std::string>{"A", "B"}));
    }
}

// Zero net basis and implied repo equal to actual repo are the same no-arbitrage condition
TEST(TreasuryBasisTest, ZeroNetBasisMeansImpliedRepoEqualsRepo) {
    const auto bond = make_bond();
    const double cf = 0.8653; // Published factor: 0.865306 to four decimals
    const double fair_futures = (bond.clean_price - carry_cost(bond, repo, settle, delivery)) / cf;

    const auto fair = analyze_basket(make_futures(fair_futures), {bond}, settle, repo);
    ASSERT_EQ(fair.bonds.size(), 1U);
    EXPECT_NEAR(fair.bonds[0].net_basis, 0.0, 1e-10);
    EXPECT_NEAR(fair.bonds[0].implied_repo, repo, 1e-10);

    // Richer futures: negative BNOC and a cash-and-carry return above repo
    const auto rich = analyze_basket(make_futures(fair_futures + 0.5), {bond}, settle, repo);
    EXPECT_LT(rich.bonds[0].net_basis, 0.0);
    EXPECT_GT(rich.bonds[0].implied_repo, repo);
}

TEST(TreasuryBasisTest, BasketReportsConsistentComponents) {
    const auto bond = make_bond();
    const auto basket = analyze_basket(make_futures(), {bond}, settle, repo);
    ASSERT_EQ(basket.bonds.size(), 1U);
    const auto& r = basket.bonds[0];
    const double financing = bond.full_price() * repo * 31.0 / 360.0;
    const double coupon_carry = 2.0 * 17.0 / 184.0 - bond.accrued_interest + r.coupon_income;
    EXPECT_NEAR(r.gross_basis, 98.0 - 112.0 * r.conversion_factor, 1e-12);
    EXPECT_NEAR(r.net_basis, r.gross_basis + financing - coupon_carry, 1e-12);
    EXPECT_NEAR(r.net_basis_32nds, 32.0 * r.net_basis, 1e-12);
    EXPECT_NEAR(r.invoice_price, 112.0 * r.conversion_factor + 2.0 * 17.0 / 184.0, 1e-12);
}

TEST(TreasuryBasisTest, BasketRanksCheapestFirst) {
    const auto basket = analyze_basket(
        make_futures(), {make_bond("RICH", 99.0), make_bond("CHEAP", 97.0), make_bond("MID", 98.0)},
        settle, repo);
    ASSERT_EQ(basket.bonds.size(), 3U);
    EXPECT_EQ(basket.ctd_cusip, "CHEAP");
    EXPECT_TRUE(basket.bonds[0].is_ctd);
    EXPECT_EQ(basket.bonds[0].ctd_rank, 1);
    EXPECT_EQ(basket.bonds[2].cusip, "RICH");
    EXPECT_FALSE(basket.bonds[2].is_ctd);
    EXPECT_DOUBLE_EQ(basket.min_net_basis, basket.bonds[0].net_basis);
    EXPECT_DOUBLE_EQ(basket.max_net_basis, basket.bonds[2].net_basis);
    EXPECT_NEAR(
        basket.avg_net_basis,
        (basket.bonds[0].net_basis + basket.bonds[1].net_basis + basket.bonds[2].net_basis) / 3.0,
        1e-12);
    EXPECT_GT(basket.ctd_implied_repo, basket.bonds[1].implied_repo);
}

TEST(TreasuryBasisTest, EmptyBasketHasZeroSummary) {
    const auto basket = analyze_basket(make_futures(), {}, settle, repo);
    EXPECT_EQ(basket.min_net_basis, 0.0);
    EXPECT_EQ(basket.max_net_basis, 0.0);
    EXPECT_EQ(basket.avg_net_basis, 0.0);
    EXPECT_FALSE(basket.ctd_cusip.has_value());
}

TEST(TreasuryBasisTest, BasketSkipsUnusableBonds) {
    auto matured = make_bond("MATURED");
    matured.maturity = delivery;
    auto bad_price = make_bond("NAN");
    bad_price.clean_price = std::numeric_limits<double>::quiet_NaN();

    const auto basket =
        analyze_basket(make_futures(), {matured, make_bond("GOOD"), bad_price}, settle, repo);
    ASSERT_EQ(basket.bonds.size(), 1U);
    EXPECT_EQ(basket.ctd_cusip, "GOOD");
    EXPECT_EQ(basket.skipped_cusips, (std::vector<std::string>{"MATURED", "NAN"}));
    EXPECT_DOUBLE_EQ(basket.avg_net_basis, basket.bonds[0].net_basis);
}

TEST(TreasuryBasisTest, UnpricedBondsCannotBeCheapestToDeliver) {
    std::vector<Bond> bonds = {make_bond("GOOD")};
    std::vector<std::string> expected_skips;
    for (const double price : {0.0, -1.0, nan, infinity}) {
        bonds.push_back(make_bond("CLEAN" + std::to_string(bonds.size()), price));
        expected_skips.push_back(bonds.back().cusip);
    }

    const auto basket = analyze_basket(make_futures(), bonds, settle, repo);
    ASSERT_EQ(basket.bonds.size(), 1U);
    EXPECT_EQ(basket.ctd_cusip, "GOOD");
    EXPECT_EQ(basket.bonds[0].ctd_rank, 1);
    EXPECT_EQ(basket.skipped_cusips, expected_skips);
}

TEST(TreasuryBasisTest, BasketHonoursTheContractMaturityRange) {
    const auto maturing = [](const std::string& cusip, const ql::Date& maturity) {
        auto bond = make_bond();
        bond.cusip = cusip;
        bond.maturity = maturity;
        return bond;
    };
    auto futures = make_futures(); // September 2025
    const std::vector<Bond> bonds = {maturing("2Y", ql::Date(15, ql::September, 2027)),
                                     maturing("6Y5M", ql::Date(15, ql::February, 2032)),
                                     maturing("6Y6M", ql::Date(15, ql::March, 2032)),
                                     maturing("7Y11M", ql::Date(15, ql::August, 2033)),
                                     maturing("8Y", ql::Date(15, ql::September, 2033))};
    // Unset: the caller has filtered
    EXPECT_EQ(analyze_basket(futures, bonds, settle, repo).bonds.size(), bonds.size());

    futures.min_maturity_years = 6.5;
    futures.max_maturity_years = 8.0;
    const auto basket = analyze_basket(futures, bonds, settle, repo);
    EXPECT_EQ(basket.skipped_cusips, (std::vector<std::string>{"2Y", "6Y5M", "8Y"}));
    EXPECT_EQ(basket.bonds.size(), 2U);

    for (const double unlimited : {200.0, std::numeric_limits<double>::infinity()}) {
        futures.max_maturity_years = unlimited;
        EXPECT_EQ(analyze_basket(futures, bonds, settle, repo).bonds.size(), 3U);
    }

    // TU counts its maximum from the last day of the delivery month, so the 2-year note
    // issued at the end of it is deliverable
    futures.product = TreasuryFuturesProduct::TU;
    futures.min_maturity_years = 1.75;
    futures.max_maturity_years = 2.0;
    const auto notes = analyze_basket(futures,
                                      {maturing("1Y8M", ql::Date(31, ql::May, 2027)),
                                       maturing("1Y9M", ql::Date(30, ql::June, 2027)),
                                       maturing("2Y", ql::Date(30, ql::September, 2027)),
                                       maturing("2Y1M", ql::Date(31, ql::October, 2027))},
                                      settle, repo);
    EXPECT_EQ(notes.skipped_cusips, (std::vector<std::string>{"1Y8M", "2Y1M"}));
}

TEST(TreasuryBasisTest, UnpricedFuturesSkipTheWholeBasket) {
    for (const double price : {0.0, -112.0, nan, infinity}) {
        const auto basket =
            analyze_basket(make_futures(price), {make_bond("A"), make_bond("B")}, settle, repo);
        EXPECT_TRUE(basket.bonds.empty()) << price;
        EXPECT_FALSE(basket.ctd_cusip.has_value()) << price;
        EXPECT_EQ(basket.skipped_cusips, (std::vector<std::string>{"A", "B"})) << price;
        EXPECT_EQ(basket.avg_net_basis, 0.0) << price;
        EXPECT_EQ(basket.ctd_implied_repo, 0.0) << price;
    }
}

TEST(TreasuryBasisTest, HedgeRatioIsContractsPerMillionFace) {
    const auto hedge_ratio = [](TreasuryFuturesProduct product, double notional) {
        auto futures = make_futures();
        futures.product = product;
        futures.notional = notional;
        const auto basket = analyze_basket(futures, {make_bond()}, settle, repo);
        EXPECT_EQ(basket.bonds.size(), 1U);
        return basket.bonds.at(0).hedge_ratio.value() / basket.bonds.at(0).conversion_factor;
    };
    EXPECT_NEAR(hedge_ratio(TreasuryFuturesProduct::TY, 100'000.0), 10.0, 1e-12);
    // An unset contract size falls back to the product's: $200k for TU, $100k otherwise
    EXPECT_NEAR(hedge_ratio(TreasuryFuturesProduct::TY, 0.0), 10.0, 1e-12);
    EXPECT_NEAR(hedge_ratio(TreasuryFuturesProduct::TU, 0.0), 5.0, 1e-12);
    EXPECT_NEAR(hedge_ratio(TreasuryFuturesProduct::TY, 50'000.0), 20.0, 1e-12);
}

TEST(TreasuryBasisTest, BasketUsesProductRounding) {
    auto bond = make_bond();
    bond.maturity = ql::Date(31, ql::July, 2030); // 58 months from 1 Sep 2025
    bond.issue_date = ql::Date(31, ql::July, 2025);
    auto futures = make_futures();
    futures.product = TreasuryFuturesProduct::FV;
    const auto basket = analyze_basket(futures, {bond}, settle, repo);
    ASSERT_EQ(basket.bonds.size(), 1U);
    EXPECT_NEAR(basket.bonds[0].conversion_factor, brute_force_cf(0.04, 58), 5e-5);
    EXPECT_GT(std::abs(brute_force_cf(0.04, 58) - brute_force_cf(0.04, 57)), 1e-3);
}

// ============================================================================
// CIP basis
// ============================================================================

const ql::Date spot_date(3, ql::March, 2025);
const ql::Date forward_date(3, ql::June, 2025); // 92 days

auto make_spot(Currency base, double mid, double half_spread = 0.0) -> FXSpot {
    FXSpot spot;
    spot.base = base;
    spot.quote = Currency::USD;
    spot.mid = mid;
    spot.bid = mid - half_spread;
    spot.ask = mid + half_spread;
    spot.spot_date = spot_date;
    return spot;
}

auto make_forward(Currency base, double mid, double half_spread = 0.0) -> FXForward {
    FXForward forward;
    forward.base = base;
    forward.quote = Currency::USD;
    forward.tenor = "3M";
    forward.outright_mid = mid;
    forward.outright_bid = mid - half_spread;
    forward.outright_ask = mid + half_spread;
    forward.value_date = forward_date;
    return forward;
}

auto make_rate(Currency ccy, double mid, double half_spread = 0.0) -> InterestRate {
    InterestRate rate;
    rate.currency = ccy;
    rate.tenor = "3M";
    rate.rate_mid = mid;
    rate.rate_bid = mid - half_spread;
    rate.rate_ask = mid + half_spread;
    return rate;
}

// GBP accrues on ACT/365, USD on ACT/360
constexpr double t_gbp = 92.0 / 365.0;
constexpr double t_usd = 92.0 / 360.0;
constexpr double r_gbp = 0.045;
constexpr double r_usd = 0.043;
const double gbp_parity = 1.25 * (1.0 + r_usd * t_usd) / (1.0 + r_gbp * t_gbp);

TEST(CIPBasisTest, ParityForwardHasZeroBasis) {
    const auto r =
        calculate_cip_basis(make_spot(Currency::GBP, 1.25), make_forward(Currency::GBP, gbp_parity),
                            make_rate(Currency::GBP, r_gbp), make_rate(Currency::USD, r_usd));
    EXPECT_TRUE(r.is_valid);
    EXPECT_NEAR(r.year_fraction, t_usd, 1e-15);
    EXPECT_NEAR(r.theoretical_forward, gbp_parity, 1e-12);
    EXPECT_NEAR(r.cip_basis_bps, 0.0, 1e-8);
    EXPECT_NEAR(r.round_trip_cost_bps, 0.0, 1e-8);
}

TEST(CIPBasisTest, SpreadsCostMoneyAtParity) {
    // Rate spreads alone: the version with swapped base bid/ask reported a negative cost
    for (const double fx_half_spread : {0.0, 0.0001}) {
        const auto r = calculate_cip_basis(make_spot(Currency::GBP, 1.25, fx_half_spread),
                                           make_forward(Currency::GBP, gbp_parity, fx_half_spread),
                                           make_rate(Currency::GBP, r_gbp, 0.0005),
                                           make_rate(Currency::USD, r_usd, 0.0001));
        EXPECT_LT(r.basis_bid, 0.0);
        EXPECT_GT(r.basis_ask, 0.0);
        EXPECT_GT(r.round_trip_cost_bps, 11.0);
        EXPECT_FALSE(r.is_exploitable);
        EXPECT_EQ(r.arb_direction, "none");
        EXPECT_EQ(r.arb_pnl_per_million, 0.0);
    }
}

TEST(CIPBasisTest, HighForwardArbitrageLedger) {
    const auto spot = make_spot(Currency::GBP, 1.25, 0.0001);
    const auto forward = make_forward(Currency::GBP, gbp_parity + 0.005, 0.0001);
    const auto gbp = make_rate(Currency::GBP, r_gbp, 0.0005);
    const auto usd = make_rate(Currency::USD, r_usd, 0.0005);
    const auto r = calculate_cip_basis(spot, forward, gbp, usd);

    // Borrow 1M USD, buy GBP spot, lend GBP, sell the proceeds forward, repay USD
    const double gbp_proceeds = 1e6 / spot.ask * (1.0 + gbp.rate_bid * t_gbp);
    const double pnl = gbp_proceeds * forward.outright_bid - 1e6 * (1.0 + usd.rate_ask * t_usd);
    EXPECT_GT(pnl, 0.0);
    EXPECT_GT(r.cip_basis_bps, 0.0);
    EXPECT_TRUE(r.is_exploitable);
    EXPECT_EQ(r.arb_direction, "borrow_quote_lend_base");
    EXPECT_NEAR(r.arb_pnl_per_million, pnl, 1e-6);
}

TEST(CIPBasisTest, LowForwardArbitrageLedger) {
    const auto spot = make_spot(Currency::GBP, 1.25, 0.0001);
    const auto forward = make_forward(Currency::GBP, gbp_parity - 0.005, 0.0001);
    const auto gbp = make_rate(Currency::GBP, r_gbp, 0.0005);
    const auto usd = make_rate(Currency::USD, r_usd, 0.0005);
    const auto r = calculate_cip_basis(spot, forward, gbp, usd);

    // Borrow GBP worth 1M USD, sell it spot, lend USD, buy the GBP repayment forward
    const double gbp_owed = 1e6 / spot.bid * (1.0 + gbp.rate_ask * t_gbp);
    const double pnl = 1e6 * (1.0 + usd.rate_bid * t_usd) - gbp_owed * forward.outright_ask;
    EXPECT_GT(pnl, 0.0);
    EXPECT_LT(r.cip_basis_bps, 0.0);
    EXPECT_TRUE(r.is_exploitable);
    EXPECT_EQ(r.arb_direction, "borrow_base_lend_quote");
    EXPECT_NEAR(r.arb_pnl_per_million, pnl, 1e-6);
}

TEST(CIPBasisTest, UnusableInputsAreFlagged) {
    const auto spot = make_spot(Currency::GBP, 1.25);
    const auto forward = make_forward(Currency::GBP, gbp_parity);
    const auto gbp = make_rate(Currency::GBP, r_gbp);
    const auto usd = make_rate(Currency::USD, r_usd);
    const auto expect_invalid = [&](const FXSpot& s, const FXForward& f, const InterestRate& b) {
        const auto r = calculate_cip_basis(s, f, b, usd);
        EXPECT_FALSE(r.is_valid);
        EXPECT_FALSE(r.is_exploitable);
        EXPECT_EQ(r.cip_basis_bps, 0.0);
        EXPECT_EQ(r.arb_direction, "none");
        EXPECT_TRUE(std::isfinite(r.theoretical_forward));
    };

    auto same_day = forward;
    same_day.value_date = spot_date;
    expect_invalid(spot, same_day, gbp);
    auto backwards = forward;
    backwards.value_date = spot_date - 30;
    expect_invalid(spot, backwards, gbp);

    for (double FXSpot::*field : {&FXSpot::mid, &FXSpot::bid, &FXSpot::ask}) {
        auto bad = spot;
        bad.*field = 0.0;
        expect_invalid(bad, forward, gbp);
        bad.*field = -1.0;
        expect_invalid(bad, forward, gbp);
    }
    auto no_forward_bid = forward;
    no_forward_bid.outright_bid = 0.0;
    expect_invalid(spot, no_forward_bid, gbp);
    expect_invalid(spot, forward, make_rate(Currency::GBP, -5.0)); // 1 + r x t < 0
}

struct CIPInputs {
    FXSpot spot = make_spot(Currency::GBP, 1.25, 0.0001);
    FXForward forward = make_forward(Currency::GBP, gbp_parity, 0.0001);
    InterestRate gbp = make_rate(Currency::GBP, r_gbp, 0.0005);
    InterestRate usd = make_rate(Currency::USD, r_usd, 0.0005);

    [[nodiscard]] auto basis() const { return calculate_cip_basis(spot, forward, gbp, usd); }
};

void expect_rejected(const std::string& what, const std::function<void(CIPInputs&)>& corrupt) {
    CIPInputs inputs;
    ASSERT_TRUE(inputs.basis().is_valid);
    corrupt(inputs);
    const auto r = inputs.basis();
    EXPECT_FALSE(r.is_valid) << what;
    EXPECT_FALSE(r.is_exploitable) << what;
    EXPECT_EQ(r.arb_direction, "none") << what;
    for (const double measure :
         {r.theoretical_forward, r.cip_basis_bps, r.annualized_basis, r.basis_bid, r.basis_ask,
          r.round_trip_cost_bps, r.arb_pnl_per_million}) {
        EXPECT_EQ(measure, 0.0) << what;
    }
}

TEST(CIPBasisTest, RejectsNonFiniteQuotes) {
    for (const double bad : {nan, infinity, -infinity}) {
        for (double FXSpot::*field : {&FXSpot::mid, &FXSpot::bid, &FXSpot::ask}) {
            expect_rejected("spot", [&](CIPInputs& in) { in.spot.*field = bad; });
        }
        for (double FXForward::*field :
             {&FXForward::outright_mid, &FXForward::outright_bid, &FXForward::outright_ask}) {
            expect_rejected("forward", [&](CIPInputs& in) { in.forward.*field = bad; });
        }
        for (double InterestRate::*field :
             {&InterestRate::rate_mid, &InterestRate::rate_bid, &InterestRate::rate_ask}) {
            expect_rejected("base rate", [&](CIPInputs& in) { in.gbp.*field = bad; });
            expect_rejected("quote rate", [&](CIPInputs& in) { in.usd.*field = bad; });
        }
    }
}

TEST(CIPBasisTest, RejectsCrossedQuotes) {
    // Crossed markets would otherwise report a phantom arbitrage
    expect_rejected("spot", [](CIPInputs& in) { std::swap(in.spot.bid, in.spot.ask); });
    expect_rejected("forward", [](CIPInputs& in) {
        std::swap(in.forward.outright_bid, in.forward.outright_ask);
    });
    expect_rejected("base rate",
                    [](CIPInputs& in) { std::swap(in.gbp.rate_bid, in.gbp.rate_ask); });
    expect_rejected("quote rate",
                    [](CIPInputs& in) { std::swap(in.usd.rate_bid, in.usd.rate_ask); });
}

TEST(CIPBasisTest, RejectsMidOnlyQuotes) {
    // Unset bid and ask (0.0) are ordered with each other, and free money against the mid
    expect_rejected("base rate", [](CIPInputs& in) { in.gbp.rate_bid = in.gbp.rate_ask = 0.0; });
    expect_rejected("quote rate", [](CIPInputs& in) { in.usd.rate_bid = in.usd.rate_ask = 0.0; });
}

TEST(CIPBasisTest, RejectsMidsOutsideTheBidAskRange) {
    for (const double shift : {-0.05, 0.05}) {
        expect_rejected("spot", [&](CIPInputs& in) { in.spot.mid += shift; });
        expect_rejected("forward", [&](CIPInputs& in) { in.forward.outright_mid += shift; });
        expect_rejected("base rate", [&](CIPInputs& in) { in.gbp.rate_mid += shift; });
        expect_rejected("quote rate", [&](CIPInputs& in) { in.usd.rate_mid += shift; });
    }
}

TEST(CIPBasisTest, AcceptsMidsOnTheEdgeAndNegativeRates) {
    CIPInputs inputs;
    inputs.spot.mid = inputs.spot.bid;
    inputs.forward.outright_mid = inputs.forward.outright_ask;
    inputs.gbp = make_rate(Currency::GBP, -0.0075, 0.0005);
    inputs.usd = make_rate(Currency::USD, 0.0);
    EXPECT_TRUE(inputs.basis().is_valid);
}

TEST(CIPBasisTest, RejectsUnsetDates) {
    expect_rejected("spot date", [](CIPInputs& in) { in.spot.spot_date = ql::Date(); });
    expect_rejected("value date", [](CIPInputs& in) { in.forward.value_date = ql::Date(); });
    CIPInputs inputs;
    inputs.spot.spot_date = ql::Date();
    EXPECT_EQ(inputs.basis().year_fraction, 0.0); // Not the 127 years since the null date
}

TEST(CIPBasisTest, RejectsNonPositiveBaseGrowthOnAnySide) {
    // 1 + r x t < 0 on the bid alone; the mid and ask stay usable
    expect_rejected("bid", [](CIPInputs& in) { in.gbp.rate_bid = -5.0; });
}

TEST(CIPBasisTest, RejectsMismatchedCurrencies) {
    expect_rejected("forward base", [](CIPInputs& in) { in.forward.base = Currency::EUR; });
    expect_rejected("forward quote", [](CIPInputs& in) { in.forward.quote = Currency::JPY; });
    expect_rejected("base rate", [](CIPInputs& in) { in.gbp.currency = Currency::EUR; });
    expect_rejected("quote rate", [](CIPInputs& in) { in.usd.currency = Currency::EUR; });
    expect_rejected("rates the wrong way round", [](CIPInputs& in) { std::swap(in.gbp, in.usd); });
}

TEST(CIPBasisTest, HonorsExplicitDayCounts) {
    // Quote both rates on the other currency's usual basis
    CIPInputs inputs;
    inputs.gbp.day_count = ql::Actual360();
    inputs.usd.day_count = ql::Actual365Fixed();
    const auto r = inputs.basis();
    ASSERT_TRUE(r.is_valid);
    EXPECT_NEAR(r.year_fraction, 92.0 / 365.0, 1e-15);
    EXPECT_NEAR(r.theoretical_forward,
                1.25 * (1.0 + r_usd * 92.0 / 365.0) / (1.0 + r_gbp * 92.0 / 360.0), 1e-12);

    // Stating the convention explicitly changes nothing
    CIPInputs stated;
    stated.gbp.day_count = ql::Actual365Fixed();
    stated.usd.day_count = ql::Actual360();
    EXPECT_DOUBLE_EQ(stated.basis().cip_basis_bps, CIPInputs{}.basis().cip_basis_bps);
}

TEST(CIPBasisTest, FXSwapMatchesOutright) {
    FXSwap swap;
    swap.base = Currency::GBP;
    swap.quote = Currency::USD;
    swap.spot_rate = 1.25;
    swap.forward_points = (gbp_parity - 1.25) * 10'000.0; // Pips
    swap.near_date = spot_date;
    swap.far_date = forward_date;
    swap.tenor = "3M";
    const auto r =
        calculate_cip_basis(swap, make_rate(Currency::GBP, r_gbp), make_rate(Currency::USD, r_usd));
    EXPECT_TRUE(r.is_valid);
    EXPECT_NEAR(r.cip_basis_bps, 0.0, 1e-8);
    EXPECT_EQ(r.tenor, "3M");
}

TEST(CIPBasisTest, FXSwapPointsArePips) {
    FXSwap swap;
    swap.quote = Currency::USD;
    swap.near_date = spot_date;
    swap.far_date = forward_date;

    // EURUSD 1.0850 with 41 pips is 1.0891 outright
    swap.base = Currency::EUR;
    swap.spot_rate = 1.0850;
    swap.forward_points = 41.0;
    const auto eur =
        calculate_cip_basis(swap, make_rate(Currency::EUR, 0.025), make_rate(Currency::USD, r_usd));
    ASSERT_TRUE(eur.is_valid);
    EXPECT_NEAR(eur.fx_forward, 1.0891, 1e-12);

    // JPY is quoted as USD per yen here. At 150 yen, 4.3% USD against 0.5% JPY for 92 days is
    // worth 0.0000648 USD per yen: 64.8 pips of 0.000001. The CME yen future (6J), quoted the
    // same way, ticks in halves of that pip.
    swap.base = Currency::JPY;
    swap.spot_rate = 1.0 / 150.0;
    swap.forward_points = 64.7757975236;
    const auto jpy =
        calculate_cip_basis(swap, make_rate(Currency::JPY, 0.005), make_rate(Currency::USD, r_usd));
    ASSERT_TRUE(jpy.is_valid);
    EXPECT_NEAR(jpy.fx_forward, 0.00673144246419, 1e-14);
    EXPECT_NEAR(jpy.cip_basis_bps, 0.0, 1e-6);
}

TEST(XCCYFundingTest, SpreadSignFollowsTheSwapCashflows) {
    XCCYBasisSwap swap;
    swap.base = Currency::EUR;
    swap.quote = Currency::USD;
    swap.basis_spread = -20.0;

    // Receive ESTR - 20bp against EUR borrowed at ESTR: synthetic USD costs SOFR + 20bp
    swap.spread_on_base_leg = true;
    EXPECT_NEAR(implied_funding_rate(swap, 0.043), 0.045, 1e-15);
    // Pay SOFR - 20bp
    swap.spread_on_base_leg = false;
    EXPECT_NEAR(implied_funding_rate(swap, 0.043), 0.041, 1e-15);
}

TEST(XCCYFundingTest, AgreesWithForwardImpliedDollarRate) {
    // An FX forward pricing EUR at ESTR - 20bp should imply the same USD funding cost
    XCCYBasisSwap swap;
    swap.base = Currency::EUR;
    swap.quote = Currency::USD;
    swap.basis_spread = -20.0;
    swap.spread_on_base_leg = true;

    const double r_eur = 0.025;
    const double forward = 1.08 * (1.0 + r_usd * t_usd) / (1.0 + (r_eur - 0.0020) * t_usd);
    const auto cip =
        calculate_cip_basis(make_spot(Currency::EUR, 1.08), make_forward(Currency::EUR, forward),
                            make_rate(Currency::EUR, r_eur), make_rate(Currency::USD, r_usd));
    // The 20bp is paid in EUR; converting it to USD terms adds a cross term of about 0.1bp
    EXPECT_NEAR(r_usd + cip.annualized_basis, implied_funding_rate(swap, r_usd), 2e-5);
}

TEST(G10BasisTest, SummaryStatistics) {
    // EUR and CHF share the USD day count, so shifting the parity forward sets the basis exactly
    const auto forward_for = [](double spot, double r_base, double basis) {
        return spot * (1.0 + (r_usd + basis) * t_usd) / (1.0 + r_base * t_usd);
    };
    const std::vector<FXSpot> spots = {make_spot(Currency::EUR, 1.08),
                                       make_spot(Currency::CHF, 1.12),
                                       make_spot(Currency::SEK, 0.0)};
    const std::vector<FXForward> forwards = {
        make_forward(Currency::EUR, forward_for(1.08, 0.025, 0.0010)),
        make_forward(Currency::CHF, forward_for(1.12, 0.005, 0.0030)),
        make_forward(Currency::SEK, 0.1)};
    const std::vector<InterestRate> rates = {make_rate(Currency::EUR, 0.025),
                                             make_rate(Currency::CHF, 0.005),
                                             make_rate(Currency::SEK, 0.02)};

    const auto snapshot =
        analyze_g10_basis(spot_date, "3M", spots, forwards, rates, make_rate(Currency::USD, r_usd));
    ASSERT_EQ(snapshot.basis_by_pair.size(), 2U); // SEK spot is unusable
    EXPECT_NEAR(snapshot.avg_basis_bps, 20.0, 1e-8);
    EXPECT_NEAR(snapshot.basis_dispersion, 10.0, 1e-8);
    EXPECT_EQ(snapshot.richest_pair, "CHFUSD");
    EXPECT_EQ(snapshot.cheapest_pair, "EURUSD");
}

TEST(G10BasisTest, BadQuotesDoNotReachTheSummary) {
    auto crossed = make_spot(Currency::EUR, 1.08, 0.001);
    std::swap(crossed.bid, crossed.ask);
    auto nan_rate = make_rate(Currency::CHF, 0.005);
    nan_rate.rate_ask = nan;
    const std::vector<FXSpot> spots = {crossed, make_spot(Currency::CHF, 1.12),
                                       make_spot(Currency::GBP, 1.25)};
    const std::vector<FXForward> forwards = {make_forward(Currency::EUR, 1.09),
                                             make_forward(Currency::CHF, 1.13),
                                             make_forward(Currency::GBP, gbp_parity)};
    const std::vector<InterestRate> rates = {make_rate(Currency::EUR, 0.025), nan_rate,
                                             make_rate(Currency::GBP, r_gbp)};

    const auto snapshot =
        analyze_g10_basis(spot_date, "3M", spots, forwards, rates, make_rate(Currency::USD, r_usd));
    ASSERT_EQ(snapshot.basis_by_pair.size(), 1U);
    EXPECT_EQ(snapshot.richest_pair, "GBPUSD");
    EXPECT_NEAR(snapshot.avg_basis_bps, 0.0, 1e-8);

    // A non-USD "USD" rate invalidates every pair
    EXPECT_TRUE(
        analyze_g10_basis(spot_date, "3M", spots, forwards, rates, make_rate(Currency::EUR, r_usd))
            .basis_by_pair.empty());
}

TEST(G10BasisTest, ChecksTheUsdTenor) {
    const std::vector<FXSpot> spots = {make_spot(Currency::GBP, 1.25)};
    const std::vector<FXForward> forwards = {make_forward(Currency::GBP, gbp_parity)};
    const std::vector<InterestRate> rates = {make_rate(Currency::GBP, r_gbp)};
    auto usd = make_rate(Currency::USD, r_usd);
    const auto pairs = [&] {
        return analyze_g10_basis(spot_date, "3M", spots, forwards, rates, usd).basis_by_pair.size();
    };
    EXPECT_EQ(pairs(), 1U);
    for (const std::string tenor : {"1Y", ""}) {
        usd.tenor = tenor;
        EXPECT_EQ(pairs(), 0U) << "'" << tenor << "'";
    }
}

TEST(G10BasisTest, EmptySnapshotIsDefined) {
    const auto snapshot =
        analyze_g10_basis(spot_date, "3M", {}, {}, {}, make_rate(Currency::USD, r_usd));
    EXPECT_TRUE(snapshot.basis_by_pair.empty());
    EXPECT_EQ(snapshot.avg_basis_bps, 0.0);
    EXPECT_EQ(snapshot.basis_dispersion, 0.0);
    EXPECT_FALSE(snapshot.richest_pair.has_value());
}

} // namespace
