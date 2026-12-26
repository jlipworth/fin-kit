#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <ql/quantlib.hpp>
#include <stdexcept>
#include <string>
#include <vector>

import finkit.types;
import finkit.valuation;

namespace {

using namespace finkit::valuation;
namespace ql = QuantLib;

using CurveHandle = ql::Handle<ql::YieldTermStructure>;

const ql::Date settle(15, ql::January, 2025);

auto make_bond(const std::string& cusip = "A", double coupon = 0.04,
               const ql::Date& maturity = ql::Date(15, ql::November, 2034)) -> Bond {
    Bond bond;
    bond.cusip = cusip;
    bond.coupon = coupon;
    bond.maturity = maturity;
    bond.issue_date = ql::Date(15, ql::November, 2024);
    return bond;
}

auto flat_curve(double rate) -> CurveHandle {
    return CurveHandle(ql::ext::make_shared<ql::FlatForward>(settle, rate, ql::Actual365Fixed(),
                                                             ql::Compounded, ql::Semiannual));
}

// Continuously compounded zero rate rising linearly with maturity
auto sloped_curve(double short_rate, double slope_per_year) -> CurveHandle {
    const std::vector<ql::Date> dates = {settle, settle + 40 * 365};
    const std::vector<double> zeros = {short_rate, short_rate + 40.0 * slope_per_year};
    return CurveHandle(ql::ext::make_shared<ql::ZeroCurve>(dates, zeros, ql::Actual365Fixed()));
}

// Give the bond the market price that corresponds to a z-spread over the curve
void set_market(Bond& bond, const CurveHandle& curve, double spread_points = 0.0) {
    const auto valuation = value_bond(bond, curve, settle);
    ASSERT_TRUE(valuation.success) << valuation.error_message;
    bond.clean_price = valuation.clean_price - spread_points;
    bond.accrued_interest = valuation.accrued_interest;
}

TEST(BondValuationTest, FlatCurveMetrics) {
    const auto result = value_bond(make_bond(), flat_curve(0.0425), settle);
    ASSERT_TRUE(result.success) << result.error_message;
    EXPECT_NEAR(result.accrued_interest, 2.0 * 61.0 / 181.0, 1e-10);
    EXPECT_NEAR(result.dirty_price, result.clean_price + result.accrued_interest, 1e-10);
    // Within half a bp: the curve is ACT/365, the street yield ACT/ACT
    EXPECT_NEAR(result.yield_to_maturity, 0.0425, 5e-5);
    EXPECT_NEAR(result.macaulay_duration, result.modified_duration * (1.0 + 0.0425 / 2.0), 1e-3);

    // DV01 against a full reprice
    const double up = value_bond(make_bond(), flat_curve(0.0426), settle).dirty_price;
    const double down = value_bond(make_bond(), flat_curve(0.0424), settle).dirty_price;
    EXPECT_NEAR(result.dv01, (down - up) / 2.0, 1e-4);
}

TEST(BondValuationTest, PriceYieldRoundTrip) {
    const auto from_curve = value_bond(make_bond(), flat_curve(0.05), settle);
    const auto from_price = value_bond_from_price(make_bond(), from_curve.clean_price, settle);
    ASSERT_TRUE(from_price.success) << from_price.error_message;
    EXPECT_NEAR(from_price.yield_to_maturity, from_curve.yield_to_maturity, 1e-10);
    EXPECT_NEAR(from_price.dirty_price, from_curve.dirty_price, 1e-10);
    EXPECT_NEAR(from_price.dv01, from_curve.dv01, 1e-10);
}

TEST(BondValuationTest, SettlesOnTheGivenDateEvenAtWeekends) {
    const ql::Date saturday(18, ql::January, 2025);
    const auto result = value_bond(make_bond(), flat_curve(0.04), saturday);
    ASSERT_TRUE(result.success);
    EXPECT_NEAR(result.accrued_interest, 2.0 * 64.0 / 181.0, 1e-10);
    EXPECT_NEAR(result.dirty_price - result.clean_price, result.accrued_interest, 1e-10);
}

TEST(BondValuationTest, FailuresAreExplicit) {
    auto matured = make_bond();
    matured.maturity = ql::Date(2, ql::January, 2025);
    matured.clean_price = 99.0;

    const auto valued = value_bond(matured, flat_curve(0.04), settle);
    EXPECT_FALSE(valued.success);
    EXPECT_FALSE(valued.error_message.empty());
    EXPECT_EQ(valued.dirty_price, 0.0);
    EXPECT_FALSE(value_bond(make_bond(), CurveHandle(), settle).success);
    EXPECT_FALSE(value_bond_from_price(matured, 99.0, settle).success);
    EXPECT_ANY_THROW((void)calculate_z_spread(matured, flat_curve(0.04), settle));
}

TEST(BondValuationTest, RequiresASettlementDate) {
    auto bond = make_bond();
    bond.clean_price = 98.0;
    const ql::Date unset;
    const auto curve = flat_curve(0.04);
    for (const auto& result :
         {value_bond(bond, curve, unset), value_bond_from_price(bond, 98.0, unset)}) {
        EXPECT_FALSE(result.success);
        EXPECT_FALSE(result.error_message.empty());
        EXPECT_EQ(result.yield_to_maturity, 0.0);
    }
    EXPECT_THROW((void)calculate_z_spread(bond, curve, unset), std::invalid_argument);
    EXPECT_THROW((void)calculate_carry(bond, 0.04, unset, 30), std::invalid_argument);
    const std::vector<Bond> bonds = {bond};
    const auto ranked = rank_bonds(bonds, curve, unset, 0.04);
    ASSERT_EQ(ranked.size(), 1U);
    EXPECT_FALSE(ranked[0].success);
    EXPECT_EQ(ranked[0].rank, 0);
}

TEST(MakeQlBondTest, MonthEndAndFirstCoupon) {
    auto eom = make_bond("EOM", 0.04, ql::Date(28, ql::February, 2027));
    eom.issue_date = ql::Date(28, ql::February, 2025);
    EXPECT_EQ(make_ql_bond(eom).cashflows()[0]->date(), ql::Date(31, ql::August, 2025));

    auto long_first = make_bond("LONG", 0.04, ql::Date(15, ql::May, 2030));
    long_first.issue_date = ql::Date(15, ql::March, 2025);
    long_first.first_coupon_date = ql::Date(15, ql::November, 2025);
    EXPECT_EQ(make_ql_bond(long_first).cashflows()[0]->date(), long_first.first_coupon_date);

    // A first coupon before issue is bad data and is ignored
    long_first.first_coupon_date = ql::Date(15, ql::November, 2024);
    EXPECT_EQ(make_ql_bond(long_first).cashflows()[0]->date(), ql::Date(15, ql::May, 2025));
}

TEST(ZSpreadTest, RecoversKnownSpreadInBps) {
    // Priced on a curve 50bp higher (same compounding as the spread)
    auto bond = make_bond();
    set_market(bond, flat_curve(0.045));
    EXPECT_NEAR(calculate_z_spread(bond, flat_curve(0.040), settle), 50.0, 1e-5);
}

TEST(ZSpreadTest, RejectsMissingPrices) {
    auto bond = make_bond();
    for (const double price : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()}) {
        bond.clean_price = price;
        EXPECT_THROW((void)calculate_z_spread(bond, flat_curve(0.04), settle),
                     std::invalid_argument)
            << price;
    }
    // Deep discounts are real prices: a zero coupon bond at 20 yields well over 10%
    auto deep = make_bond("DEEP", 0.0);
    deep.clean_price = 20.0;
    EXPECT_GT(calculate_z_spread(deep, flat_curve(0.04), settle), 1000.0);
}

// Return per unit of dirty price from holding at an unchanged semiannual yield, less repo.
// `fraction` is the part of a coupon period the horizon covers.
auto expected_carry_return(double yield, double fraction, double repo, int days) -> double {
    return std::pow(1.0 + yield / 2.0, fraction) - 1.0 - repo * days / 360.0;
}

TEST(CarryTest, IsReturnOverRepoAtUnchangedYield) {
    auto bond = make_bond();
    bond.clean_price = 98.0;
    const auto valuation = value_bond_from_price(bond, 98.0, settle);
    ASSERT_TRUE(valuation.success) << valuation.error_message;
    // 30 of the 181 days from 15 Nov to 15 May, with no coupon in between
    EXPECT_NEAR(calculate_carry(bond, 0.045, settle, 30) / valuation.dirty_price,
                expected_carry_return(valuation.yield_to_maturity, 30.0 / 181.0, 0.045, 30), 1e-10);
    EXPECT_NEAR(calculate_carry(bond, 0.045, settle, 0), 0.0, 1e-12);

    // From a separate street-convention pricer: 4% due 15 Nov 2034 at 98, 30 days
    EXPECT_NEAR(valuation.yield_to_maturity, 0.0425041808, 1e-9);
    EXPECT_NEAR(calculate_carry(bond, 0.045, settle, 30), -0.0254954166, 1e-8);
}

TEST(CarryTest, CountsCouponsPaidWithinTheHorizon) {
    const auto bond = [] {
        auto b = make_bond();
        b.clean_price = 98.0;
        return b;
    }();
    const auto valuation = value_bond_from_price(bond, 98.0, settle);
    // Settle to the 15 May coupon date itself: the price goes ex-coupon and the 2.0 is received
    const int to_coupon = ql::Date(15, ql::May, 2025) - settle;
    const double at_coupon = calculate_carry(bond, 0.045, settle, to_coupon);
    EXPECT_NEAR(at_coupon / valuation.dirty_price,
                expected_carry_return(valuation.yield_to_maturity, 120.0 / 181.0, 0.045, to_coupon),
                1e-10);
    // No jump across the coupon date
    EXPECT_NEAR(calculate_carry(bond, 0.045, settle, to_coupon + 1) - at_coupon,
                at_coupon - calculate_carry(bond, 0.045, settle, to_coupon - 1), 1e-3);
}

TEST(CarryTest, DoesNotDependOnTheCouponLevel) {
    const auto curve = flat_curve(0.04);
    const auto carry_return = [&](double coupon) {
        auto bond = make_bond("C", coupon);
        set_market(bond, curve);
        return calculate_carry(bond, 0.04, settle, 30) / bond.full_price() * 1e4 * 365.0 / 30.0;
    };
    // Coupon income alone would favor the premium bond by hundreds of bp a year
    EXPECT_NEAR(carry_return(0.08), carry_return(0.01), 0.25);
}

TEST(CarryTest, RejectsInvalidInputs) {
    auto bond = make_bond();
    bond.clean_price = 98.0;
    EXPECT_THROW((void)calculate_carry(bond, 0.04, settle, -1), std::invalid_argument);
    EXPECT_THROW((void)calculate_carry(bond, 0.04, settle, bond.maturity - settle),
                 std::invalid_argument);
    for (const double price : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()}) {
        bond.clean_price = price;
        EXPECT_THROW((void)calculate_carry(bond, 0.04, settle, 30), std::invalid_argument) << price;
        EXPECT_FALSE(value_bond_from_price(bond, price, settle).success) << price;
    }
}

TEST(RollDownTest, ZeroOnFlatCurve) {
    const auto bond = make_bond();
    const auto curve = flat_curve(0.04);
    EXPECT_NEAR(calculate_roll_down(value_bond(bond, curve, settle), bond.maturity, curve, 90), 0.0,
                1e-9);
}

TEST(RollDownTest, SignFollowsSlope) {
    const auto bond = make_bond();
    const auto steep = sloped_curve(0.03, 0.001);
    const auto inverted = sloped_curve(0.05, -0.001);
    EXPECT_GT(calculate_roll_down(value_bond(bond, steep, settle), bond.maturity, steep, 90), 0.0);
    EXPECT_LT(calculate_roll_down(value_bond(bond, inverted, settle), bond.maturity, inverted, 90),
              0.0);
}

TEST(RollDownTest, ReadsCurveAtMaturityNotAtSettlement) {
    // Steep for one year, flat after: a 10Y bond has nothing to roll down
    const std::vector<ql::Date> dates = {settle, settle + 365, settle + 40 * 365};
    const std::vector<double> zeros = {0.01, 0.04, 0.04};
    const CurveHandle kinked(
        ql::ext::make_shared<ql::ZeroCurve>(dates, zeros, ql::Actual365Fixed()));
    const auto bond = make_bond();
    EXPECT_NEAR(calculate_roll_down(value_bond(bond, kinked, settle), bond.maturity, kinked, 90),
                0.0, 1e-9);
}

TEST(RollDownTest, MatchesRepricingTheRolledBond) {
    // A near-zero coupon bond isolates the maturity point. Reprice it with every cash flow
    // 91 days closer on the same curve, against its own yield staying unchanged.
    const auto bond = make_bond("ZERO", 0.0);
    const auto curve = sloped_curve(0.03, 0.001);
    const int horizon = 91;
    const auto valuation = value_bond(bond, curve, settle);

    const double years = (bond.maturity - settle) / 365.0;
    const double zero_now = 0.03 + 0.001 * years;
    const double rolled = years - horizon / 365.0;
    const double static_curve = 100.0 * std::exp(-(0.03 + 0.001 * rolled) * rolled);
    const double unchanged_yield = 100.0 * std::exp(-zero_now * rolled);

    EXPECT_NEAR(calculate_roll_down(valuation, bond.maturity, curve, horizon),
                static_curve - unchanged_yield, 0.005);
}

// Upward sloping and anchored to the evaluation date instead of a fixed one
class FloatingSlopedCurve : public ql::ZeroYieldStructure {
public:
    FloatingSlopedCurve() : ql::ZeroYieldStructure(0, ql::NullCalendar(), ql::Actual365Fixed()) {}
    [[nodiscard]] auto maxDate() const -> ql::Date override { return ql::Date::maxDate(); }

protected:
    [[nodiscard]] auto zeroYieldImpl(ql::Time t) const -> ql::Rate override {
        return 0.03 + 0.001 * t * t;
    }
};

TEST(RollDownTest, ValuesFloatingCurvesOnTheSettlementDate) {
    const auto bond = make_bond();
    const CurveHandle curve(ql::ext::make_shared<FloatingSlopedCurve>());
    const auto valuation = value_bond(bond, curve, settle);
    ASSERT_TRUE(valuation.success) << valuation.error_message;

    ql::Settings::instance().evaluationDate() = settle;
    const double expected = calculate_roll_down(valuation, bond.maturity, curve, 90);
    const ql::Date later = settle + 5 * ql::Years;
    ql::Settings::instance().evaluationDate() = later;
    EXPECT_DOUBLE_EQ(calculate_roll_down(valuation, bond.maturity, curve, 90), expected);
    EXPECT_EQ(ql::Settings::instance().evaluationDate().value(), later);
    ql::Settings::instance().resetEvaluationDate();
}

TEST(RollDownTest, RejectsInvalidInputs) {
    const auto bond = make_bond();
    const auto curve = flat_curve(0.04);
    auto valuation = value_bond(bond, curve, settle);
    EXPECT_THROW((void)calculate_roll_down(valuation, settle + 30, curve, 30),
                 std::invalid_argument);
    EXPECT_THROW((void)calculate_roll_down(valuation, bond.maturity, curve, -1),
                 std::invalid_argument);
    auto undated = valuation;
    undated.settlement_date = ql::Date();
    EXPECT_THROW((void)calculate_roll_down(undated, bond.maturity, curve, 30),
                 std::invalid_argument);
    valuation.success = false;
    EXPECT_THROW((void)calculate_roll_down(valuation, bond.maturity, curve, 30),
                 std::invalid_argument);
}

TEST(RankBondsTest, ScoreIsAnnualizedReturnOverRepo) {
    // 4% due 15 Nov 2034 at 98 on a flat 4.00% curve. Expected values come from a separate
    // street-convention pricer, not from calculate_carry().
    auto bond = make_bond();
    bond.clean_price = 98.0;
    const std::vector<Bond> bonds = {bond};
    const auto ranked = rank_bonds(bonds, flat_curve(0.04), settle, 0.03);
    ASSERT_EQ(ranked.size(), 1U);
    const auto& rv = ranked[0];
    ASSERT_TRUE(rv.success) << rv.error_message;
    EXPECT_NEAR(rv.carry, 0.0978471249, 1e-8);
    EXPECT_NEAR(rv.roll_down, 0.0, 1e-9); // Nothing to roll down on a flat curve
    // Dirty price 98 + 2 x 61/181
    EXPECT_NEAR(rv.score_bps, 0.0978471249 / 98.6740331492 * 1e4 * 365.0 / 30.0, 1e-5);
    // The 25bp of extra yield, give or take the curve's ACT/365 day count
    EXPECT_NEAR(rv.z_spread, 25.0, 0.5);
}

TEST(RankBondsTest, CouponLevelDoesNotMatterOnAFlatCurve) {
    const auto curve = flat_curve(0.04);
    auto premium = make_bond("PREMIUM", 0.08);
    auto discount = make_bond("DISCOUNT", 0.01);
    set_market(premium, curve);
    set_market(discount, curve);

    const std::vector<Bond> bonds = {premium, discount};
    const auto ranked = rank_bonds(bonds, curve, settle, 0.04);
    ASSERT_EQ(ranked.size(), 2U);
    ASSERT_TRUE(ranked[0].success && ranked[1].success);
    EXPECT_NEAR(ranked[0].score_bps, ranked[1].score_bps, 0.25);
    // Financing at the curve's own rate leaves only the ACT/360 repo day count
    EXPECT_NEAR(ranked[0].score_bps, -400.0 * 5.0 / 360.0, 0.5);
}

TEST(RankBondsTest, SpreadIsScoredOnce) {
    // The same bond 50bp cheaper earns 50bp a year more, not 100
    const auto curve = flat_curve(0.04);
    auto fair = make_bond("FAIR");
    auto cheap = make_bond("CHEAP");
    set_market(fair, curve);
    set_market(cheap, flat_curve(0.045));

    const std::vector<Bond> bonds = {fair, cheap};
    const auto ranked = rank_bonds(bonds, curve, settle, 0.04);
    ASSERT_EQ(ranked.size(), 2U);
    EXPECT_EQ(ranked[0].cusip, "CHEAP");
    EXPECT_NEAR(ranked[0].z_spread - ranked[1].z_spread, 50.0, 1e-3);
    EXPECT_NEAR(ranked[0].score_bps - ranked[1].score_bps, 50.0, 1.0);
}

TEST(RankBondsTest, CarryCanOutweighASmallSpreadPickup) {
    // Same coupon on a curve rising 10bp a year. CHEAP is a 3Y at a few bp of spread; LONG is
    // a fairly priced 10Y that yields some 70bp more. Its carry should win.
    const auto curve = sloped_curve(0.03, 0.001);
    auto cheap = make_bond("CHEAP", 0.04, ql::Date(15, ql::November, 2027));
    auto carry = make_bond("LONG", 0.04, ql::Date(15, ql::November, 2034));
    set_market(cheap, curve, 0.10);
    set_market(carry, curve);

    const std::vector<Bond> bonds = {cheap, carry};
    const auto ranked = rank_bonds(bonds, curve, settle, 0.03);
    ASSERT_EQ(ranked.size(), 2U);
    EXPECT_EQ(ranked[0].cusip, "LONG");
    EXPECT_EQ(ranked[0].rank, 1);
    EXPECT_GT(ranked[0].carry, ranked[1].carry);
    EXPECT_GT(ranked[1].z_spread, ranked[0].z_spread + 2.0);
    EXPECT_NEAR(ranked[0].rich_cheap_zscore, -1.0, 1e-9);
    EXPECT_NEAR(ranked[1].rich_cheap_zscore, 1.0, 1e-9);

    // A wide enough spread wins it back
    set_market(cheap, curve, 5.0);
    const std::vector<Bond> wider = {cheap, carry};
    EXPECT_EQ(rank_bonds(wider, curve, settle, 0.03)[0].cusip, "CHEAP");
}

TEST(RankBondsTest, UsesTheMarketPriceThroughout) {
    // 10 points below the curve price: curve-based measures would be visibly different
    const auto curve = sloped_curve(0.03, 0.001);
    auto bond = make_bond();
    set_market(bond, curve, 10.0);
    const auto market = value_bond_from_price(bond, bond.clean_price, settle);
    ASSERT_TRUE(market.success);

    // Neither stale accrued interest nor a stale cached dirty price may leak in
    auto stale = bond;
    stale.accrued_interest = 0.0;
    stale.dirty_price = 150.0;
    for (const auto& input : {bond, stale}) {
        const std::vector<Bond> bonds = {input};
        const auto rv = rank_bonds(bonds, curve, settle, 0.03).at(0);
        ASSERT_TRUE(rv.success) << rv.error_message;
        EXPECT_NEAR(rv.roll_down, calculate_roll_down(market, bond.maturity, curve, 30), 1e-12);
        EXPECT_NEAR(rv.score_bps,
                    (rv.carry + rv.roll_down) / market.dirty_price * 1e4 * 365.0 / 30.0, 1e-9);
    }
}

TEST(RankBondsTest, RejectsUnusablePrices) {
    const auto curve = flat_curve(0.04);
    std::vector<Bond> bonds;
    for (const double price : {0.0, -5.0, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()}) {
        bonds.push_back(make_bond());
        bonds.back().clean_price = price;
        bonds.back().accrued_interest = 10.0; // A positive full price does not rescue it
        bonds.back().dirty_price = 100.0;
    }
    for (const auto& rv : rank_bonds(bonds, curve, settle, 0.04)) {
        EXPECT_FALSE(rv.success);
        EXPECT_EQ(rv.rank, 0);
        EXPECT_NE(rv.error_message.find("price"), std::string::npos);
    }
}

TEST(RankBondsTest, FailuresAreUnrankedAndLast) {
    const auto curve = flat_curve(0.04);
    auto good = make_bond("GOOD");
    set_market(good, curve, 0.1);
    auto matured = make_bond("MATURED", 0.04, ql::Date(2, ql::January, 2025));
    matured.clean_price = 100.0;
    auto no_price = make_bond("NAN");
    no_price.clean_price = std::numeric_limits<double>::quiet_NaN();

    const std::vector<Bond> bonds = {matured, no_price, good};
    const auto ranked = rank_bonds(bonds, curve, settle, 0.04);
    ASSERT_EQ(ranked.size(), 3U);
    EXPECT_EQ(ranked[0].cusip, "GOOD");
    EXPECT_EQ(ranked[0].rank, 1);
    for (std::size_t i = 1; i < 3; ++i) {
        EXPECT_FALSE(ranked[i].success);
        EXPECT_FALSE(ranked[i].error_message.empty());
        EXPECT_EQ(ranked[i].rank, 0);
    }
    EXPECT_TRUE(rank_bonds({}, curve, settle, 0.04).empty());
}

TEST(BondEvaluationDateTest, AlwaysRestored) {
    const ql::Date original(2, ql::June, 2025);
    ql::Settings::instance().evaluationDate() = original;
    const auto curve = flat_curve(0.04);
    auto bond = make_bond();
    bond.clean_price = 100.0;
    auto matured = bond;
    matured.maturity = settle - 1;
    const std::vector<Bond> bonds = {bond, matured};

    (void)value_bond(bond, curve, settle);
    (void)value_bond(matured, curve, settle);
    (void)value_bond_from_price(bond, 100.0, settle);
    (void)calculate_z_spread(bond, curve, settle);
    (void)calculate_carry(bond, 0.04, settle, 30);
    EXPECT_ANY_THROW((void)calculate_z_spread(matured, curve, settle));
    (void)rank_bonds(bonds, curve, settle, 0.04);
    EXPECT_EQ(ql::Settings::instance().evaluationDate().value(), original);
    ql::Settings::instance().resetEvaluationDate();
}

} // namespace
