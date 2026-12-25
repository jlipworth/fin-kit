#include <gtest/gtest.h>
#include <ql/quantlib.hpp>
#include <stdexcept>
#include <string>
#include <vector>

import finkit.types;

namespace {

using namespace finkit::types;
namespace ql = QuantLib;

const std::vector<Currency> all_currencies = {
    Currency::USD, Currency::EUR, Currency::GBP, Currency::JPY, Currency::CHF,
    Currency::AUD, Currency::CAD, Currency::NZD, Currency::NOK, Currency::SEK};

// The raw stored date: null when the evaluation date floats with today
auto stored_evaluation_date() -> ql::Date {
    return ql::Settings::instance().evaluationDate().value();
}

TEST(CurrencyTest, StringRoundTrip) {
    for (const auto ccy : all_currencies) {
        const auto parsed = string_to_currency(currency_to_string(ccy));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, ccy);
    }
    EXPECT_FALSE(string_to_currency("usd").has_value());
    EXPECT_FALSE(string_to_currency("").has_value());
    EXPECT_FALSE(string_to_currency("USDX").has_value());
}

TEST(ConventionTest, EveryCurrencyMatchesItsOvernightIndex) {
    for (const auto ccy : all_currencies) {
        const auto& convention = get_convention(ccy);
        const auto index = make_overnight_index(convention.ois_index);
        EXPECT_EQ(convention.currency, ccy);
        EXPECT_EQ(index->currency().code(), currency_to_string(ccy));
        EXPECT_EQ(convention.day_count, index->dayCounter());
        EXPECT_EQ(convention.calendar, index->fixingCalendar());
    }
}

TEST(ConventionTest, DayCounts) {
    for (const auto ccy : {Currency::USD, Currency::EUR, Currency::CHF, Currency::SEK}) {
        EXPECT_EQ(get_convention(ccy).day_count, ql::Actual360()) << currency_to_string(ccy);
    }
    for (const auto ccy : {Currency::GBP, Currency::JPY, Currency::AUD, Currency::CAD,
                           Currency::NZD, Currency::NOK}) {
        EXPECT_EQ(get_convention(ccy).day_count, ql::Actual365Fixed()) << currency_to_string(ccy);
    }
}

TEST(ConventionTest, SettlementLagsAndPips) {
    EXPECT_EQ(get_convention(Currency::GBP).ois_settlement_days, 0);
    EXPECT_EQ(get_convention(Currency::CAD).ois_settlement_days, 1);
    EXPECT_EQ(get_convention(Currency::USD).ois_settlement_days, 2);
    EXPECT_EQ(get_convention(Currency::EUR).ois_settlement_days, 2);
    // FX spot is a separate convention: cable settles T+2 even though SONIA OIS is T+0
    EXPECT_EQ(get_convention(Currency::GBP).spot_lag, 2);
    EXPECT_EQ(get_convention(Currency::CAD).spot_lag, 1);
    EXPECT_DOUBLE_EQ(get_convention(Currency::JPY).pip_size, 0.01);
}

TEST(ConventionTest, UnknownEnumValuesThrow) {
    EXPECT_THROW((void)get_convention(static_cast<Currency>(99)), std::invalid_argument);
    EXPECT_THROW((void)make_overnight_index(static_cast<OvernightIndex>(99)),
                 std::invalid_argument);
}

TEST(ScopedEvaluationDateTest, RestoresPreviousDate) {
    const ql::Date original(3, ql::March, 2025);
    ql::Settings::instance().evaluationDate() = original;
    {
        const ScopedEvaluationDate outer(ql::Date(4, ql::March, 2025));
        EXPECT_EQ(stored_evaluation_date(), ql::Date(4, ql::March, 2025));
        {
            const ScopedEvaluationDate inner(ql::Date(5, ql::March, 2025));
            EXPECT_EQ(stored_evaluation_date(), ql::Date(5, ql::March, 2025));
        }
        EXPECT_EQ(stored_evaluation_date(), ql::Date(4, ql::March, 2025));
    }
    EXPECT_EQ(stored_evaluation_date(), original);
    ql::Settings::instance().resetEvaluationDate();
}

TEST(ScopedEvaluationDateTest, RestoresAfterException) {
    const ql::Date original(3, ql::March, 2025);
    ql::Settings::instance().evaluationDate() = original;
    try {
        const ScopedEvaluationDate guard(ql::Date(4, ql::March, 2025));
        throw std::runtime_error("pricing failed");
    } catch (const std::runtime_error&) {}
    EXPECT_EQ(stored_evaluation_date(), original);
    ql::Settings::instance().resetEvaluationDate();
}

// QuantLib stores the new date before it notifies, so a throwing observer would otherwise
// leave the target date in place with no guard object alive to undo it
TEST(ScopedEvaluationDateTest, RestoresWhenAnObserverRejectsTheDate) {
    struct Rejecting : ql::Observer {
        void update() override { throw std::runtime_error("cannot update"); }
    };
    const ql::Date original(3, ql::March, 2025);
    ql::Settings::instance().evaluationDate() = original;
    {
        Rejecting observer;
        observer.registerWith(ql::Settings::instance().evaluationDate());
        EXPECT_ANY_THROW(ScopedEvaluationDate(ql::Date(4, ql::March, 2025)));
        EXPECT_EQ(stored_evaluation_date(), original);
    }
    ql::Settings::instance().resetEvaluationDate();
}

TEST(ScopedEvaluationDateTest, UnsetDateStaysFloating) {
    ql::Settings::instance().resetEvaluationDate();
    { const ScopedEvaluationDate guard(ql::Date(4, ql::March, 2025)); }
    EXPECT_EQ(stored_evaluation_date(), ql::Date());
}

TEST(ScopedEvaluationDateTest, SkipsRedundantNotifications) {
    struct Counter : ql::Observer {
        int updates{0};
        void update() override { ++updates; }
    } counter;
    const ql::Date date(3, ql::March, 2025);
    ql::Settings::instance().evaluationDate() = date;
    counter.registerWith(ql::Settings::instance().evaluationDate());
    { const ScopedEvaluationDate guard(date); }
    EXPECT_EQ(counter.updates, 0);
    { const ScopedEvaluationDate guard(date + 1); }
    EXPECT_EQ(counter.updates, 2);
    ql::Settings::instance().resetEvaluationDate();
}

TEST(TreasuryBondTest, RollsBackToRegularCouponWithoutIssueDate) {
    const ql::Date settle(15, ql::January, 2025);
    const auto bond =
        make_treasury_bond(0.04, ql::Date(15, ql::November, 2034), ql::Date(), ql::Date(), settle);
    // Accrual period is 15 Nov 2024 to 15 May 2025: 61 of 181 days
    EXPECT_NEAR(bond.accruedAmount(settle), 2.0 * 61.0 / 181.0, 1e-12);
    EXPECT_NEAR(bond.cashflows().front()->amount(), 2.0, 1e-12);
}

TEST(TreasuryBondTest, MonthEndMaturityKeepsMonthEndCoupons) {
    const auto bond = make_treasury_bond(0.04, ql::Date(28, ql::February, 2027),
                                         ql::Date(28, ql::February, 2025), ql::Date(), ql::Date());
    ASSERT_EQ(bond.cashflows().size(), 5U); // 4 coupons + redemption
    EXPECT_EQ(bond.cashflows()[0]->date(), ql::Date(31, ql::August, 2025));
    EXPECT_EQ(bond.cashflows()[1]->date(), ql::Date(28, ql::February, 2026));
    EXPECT_NEAR(bond.cashflows()[0]->amount(), 2.0, 1e-12);

    // 30 Aug is not a month-end, so its February coupon falls on the 28th by clamping only
    const auto mid = make_treasury_bond(0.04, ql::Date(30, ql::August, 2027),
                                        ql::Date(28, ql::February, 2026), ql::Date(), ql::Date());
    EXPECT_EQ(mid.cashflows()[0]->date(), ql::Date(30, ql::August, 2026));
}

TEST(TreasuryBondTest, HonorsLongFirstCoupon) {
    const ql::Date maturity(15, ql::May, 2030);
    const ql::Date issue(15, ql::March, 2025);
    const ql::Date long_first(15, ql::November, 2025);

    const auto regular = make_treasury_bond(0.04, maturity, issue, ql::Date(), ql::Date());
    EXPECT_EQ(regular.cashflows()[0]->date(), ql::Date(15, ql::May, 2025));

    const auto with_long = make_treasury_bond(0.04, maturity, issue, long_first, ql::Date());
    EXPECT_EQ(with_long.cashflows()[0]->date(), long_first);
    // One full period plus 61 of the 181 days from 15 Nov 2024 to 15 May 2025
    EXPECT_NEAR(with_long.cashflows()[0]->amount(), 2.0 * (1.0 + 61.0 / 181.0), 1e-10);
}

TEST(TreasuryBondTest, FirstCouponNeedsAnIssueDate) {
    // Accrual starts at the last regular coupon date when the issue date is unknown. Pairing
    // that with a later first coupon would merge two periods into one 12-month coupon.
    const ql::Date settle(15, ql::January, 2025);
    const auto bond = make_treasury_bond(0.04, ql::Date(15, ql::November, 2034), ql::Date(),
                                         ql::Date(15, ql::November, 2025), settle);
    EXPECT_EQ(bond.cashflows().front()->date(), ql::Date(15, ql::May, 2025));
    EXPECT_NEAR(bond.cashflows().front()->amount(), 2.0, 1e-12);
    EXPECT_NEAR(bond.accruedAmount(settle), 2.0 * 61.0 / 181.0, 1e-12);
}

TEST(TreasuryBondTest, RequiresUsableDates) {
    const ql::Date maturity(15, ql::May, 2030);
    EXPECT_THROW((void)make_treasury_bond(0.04, maturity, ql::Date(), ql::Date(), maturity),
                 std::invalid_argument);
    EXPECT_THROW((void)make_treasury_bond(0.04, ql::Date(), ql::Date(), ql::Date(),
                                          ql::Date(1, ql::May, 2025)),
                 std::invalid_argument);
    EXPECT_THROW((void)make_treasury_bond(0.04, ql::Date(15, ql::May, 2030), ql::Date(), ql::Date(),
                                          ql::Date()),
                 std::invalid_argument);
}

// Default-initialized (not value-initialized) objects must still hold defined values
TEST(DefaultInitTest, ResultStructsStartAtZero) {
    G10BasisSnapshot snapshot;
    EXPECT_EQ(snapshot.avg_basis_bps, 0.0);
    EXPECT_EQ(snapshot.basis_dispersion, 0.0);

    DeliverableBasket basket;
    EXPECT_EQ(basket.repo_rate, 0.0);
    EXPECT_EQ(basket.avg_net_basis, 0.0);
    EXPECT_EQ(basket.min_net_basis, 0.0);
    EXPECT_EQ(basket.max_net_basis, 0.0);

    CIPBasisResult cip;
    EXPECT_EQ(cip.cip_basis_bps, 0.0);
    EXPECT_FALSE(cip.is_exploitable);
    EXPECT_FALSE(cip.is_valid);

    DeliveryOptionValues options;
    EXPECT_EQ(options.total, 0.0);
}

} // namespace
