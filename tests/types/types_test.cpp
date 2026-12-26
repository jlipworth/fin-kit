#include <cstddef>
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

// Published market conventions, written out rather than read back from the table under test.
//
// OIS start lags are the "Market standard" effective dates in the TP ICAP (Coex Partners) IRP
// confirmation templates per currency, "IRP MET TEMPLATE <CCY> OIS.pdf" on tpicap.com. Also:
// - AUD: AFMA Interest Rate Derivative Conventions (June 2025), 3.3 and 5.2: "The Start Date for
//   Domestic Swaps is the next business day after dealing".
// - NOK: OIS working group response to Norges Bank's ARR consultation: "Start date: Spot (T+2)".
// - CAD: NOT CONFIRMED. T+1 follows QuantLib's MakeOIS, but the TP ICAP template says T+0 and
//   the Bank of Canada's CARR terms for CORRA basis swaps say two business days.
struct PublishedConvention {
    Currency currency;
    std::string index;
    ql::DayCounter day_count;
    ql::Calendar calendar;
    int ois_settlement_days;
    int spot_lag;
};

TEST(ConventionTest, MatchesPublishedConventions) {
    const ql::DayCounter act360 = ql::Actual360();
    const ql::DayCounter act365 = ql::Actual365Fixed();
    const std::vector<PublishedConvention> published = {
        {Currency::USD, "SOFRON Actual/360", act360, ql::UnitedStates(ql::UnitedStates::SOFR), 2,
         2},
        {Currency::EUR, "ESTRON Actual/360", act360, ql::TARGET(), 2, 2},
        {Currency::GBP, "SoniaON Actual/365 (Fixed)", act365,
         ql::UnitedKingdom(ql::UnitedKingdom::Exchange), 0, 2},
        {Currency::JPY, "TonarON Actual/365 (Fixed)", act365, ql::Japan(), 2, 2},
        {Currency::CHF, "SARONON Actual/360", act360, ql::Switzerland(), 2, 2},
        {Currency::AUD, "AoniaON Actual/365 (Fixed)", act365, ql::Australia(), 1, 2},
        {Currency::CAD, "CORRAON Actual/365 (Fixed)", act365, ql::Canada(), 1, 1},
        {Currency::NZD, "NzocrON Actual/365 (Fixed)", act365, ql::NewZealand(), 2, 2},
        {Currency::NOK, "NOWAON Actual/365 (Fixed)", act365, ql::Norway(), 2, 2},
        {Currency::SEK, "SWESTRON Actual/360", act360, ql::Sweden(), 2, 2},
    };
    ASSERT_EQ(published.size(), all_currencies.size());
    for (const auto& expected : published) {
        const auto code = currency_to_string(expected.currency);
        const auto& convention = get_convention(expected.currency);
        const auto index = make_overnight_index(convention.ois_index);
        EXPECT_EQ(convention.currency, expected.currency);
        EXPECT_EQ(index->name(), expected.index) << code;
        EXPECT_EQ(index->currency().code(), code);
        EXPECT_EQ(convention.day_count, expected.day_count) << code;
        EXPECT_EQ(convention.calendar, expected.calendar) << code;
        EXPECT_EQ(convention.ois_settlement_days, expected.ois_settlement_days) << code;
        EXPECT_EQ(convention.spot_lag, expected.spot_lag) << code;
    }
}

TEST(ConventionTest, PipSizeFollowsTheQuotation) {
    EXPECT_DOUBLE_EQ(get_convention(Currency::JPY).pip_size, 0.01);
    EXPECT_DOUBLE_EQ(fx_pip_size(Currency::EUR, Currency::USD), 0.0001);
    EXPECT_DOUBLE_EQ(fx_pip_size(Currency::SEK, Currency::USD), 0.0001);
    EXPECT_DOUBLE_EQ(fx_pip_size(Currency::USD, Currency::JPY), 0.01);
    EXPECT_DOUBLE_EQ(fx_pip_size(Currency::EUR, Currency::JPY), 0.01);
    // USD per yen: two decimals further out than 0.0001, not two fewer
    EXPECT_DOUBLE_EQ(fx_pip_size(Currency::JPY, Currency::USD), 0.000001);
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

TEST(ScopedEvaluationDateTest, RejectsAnUnsetDate) {
    // Setting a null date would make QuantLib price as of today
    const ql::Date original(3, ql::March, 2025);
    ql::Settings::instance().evaluationDate() = original;
    const ql::Date unset;
    EXPECT_THROW(const ScopedEvaluationDate guard(unset), std::invalid_argument);
    EXPECT_EQ(stored_evaluation_date(), original);
    ql::Settings::instance().resetEvaluationDate();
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

TEST(TreasuryBondTest, PaymentDatesDoNotMoveTheFirstCoupon) {
    // 15 Nov 2025 is a Saturday, so the first coupon is paid on Monday the 17th
    const ql::Date maturity(15, ql::May, 2030);
    const ql::Date issue(15, ql::May, 2025);
    const auto paid_monday =
        make_treasury_bond(0.04, maturity, issue, ql::Date(17, ql::November, 2025), ql::Date());
    EXPECT_EQ(paid_monday.cashflows()[0]->date(), ql::Date(15, ql::November, 2025));
    EXPECT_NEAR(paid_monday.cashflows()[0]->amount(), 2.0, 1e-12);
    // 15 Dec is 30 of the 181 days to 15 May
    EXPECT_NEAR(paid_monday.accruedAmount(ql::Date(15, ql::December, 2025)), 2.0 * 30.0 / 181.0,
                1e-12);

    // Saturday 15 Feb 2025, then Presidents' Day: paid on Tuesday the 18th
    const auto after_holiday =
        make_treasury_bond(0.04, ql::Date(15, ql::August, 2034), ql::Date(15, ql::August, 2024),
                           ql::Date(18, ql::February, 2025), ql::Date());
    EXPECT_EQ(after_holiday.cashflows()[0]->date(), ql::Date(15, ql::February, 2025));

    // Month-end cycle: Sunday 31 Aug 2025, then Labor Day
    const auto month_end =
        make_treasury_bond(0.04, ql::Date(28, ql::February, 2030), ql::Date(28, ql::February, 2025),
                           ql::Date(2, ql::September, 2025), ql::Date());
    EXPECT_EQ(month_end.cashflows()[0]->date(), ql::Date(31, ql::August, 2025));
}

TEST(TreasuryBondTest, NominalAndPaymentFirstCouponDatesAgree) {
    // Short (6 month) and long (12 month) first coupons on mid-month and month-end cycles
    const ql::Calendar payments = ql::UnitedStates(ql::UnitedStates::FederalReserve);
    int moved = 0;
    for (int month = 0; month < 120; ++month) {
        const ql::Date mid = ql::Date(15, ql::January, 2020) + month * ql::Months;
        for (const auto& maturity : {mid, ql::Date::endOfMonth(mid)}) {
            const auto cycle = [&](int months) {
                return ql::NullCalendar().advance(maturity, -months, ql::Months, ql::Unadjusted,
                                                  ql::Date::isEndOfMonth(maturity));
            };
            const ql::Date issue = cycle(60);
            for (const auto& nominal : {cycle(54), cycle(48)}) {
                const ql::Date paid = payments.adjust(nominal, ql::Following);
                moved += paid != nominal ? 1 : 0;
                const auto expected =
                    make_treasury_bond(0.04, maturity, issue, nominal, ql::Date());
                const auto actual = make_treasury_bond(0.04, maturity, issue, paid, ql::Date());
                ASSERT_EQ(expected.cashflows()[0]->date(), nominal);
                ASSERT_EQ(actual.cashflows().size(), expected.cashflows().size());
                for (std::size_t i = 0; i < actual.cashflows().size(); ++i) {
                    ASSERT_EQ(actual.cashflows()[i]->date(), expected.cashflows()[i]->date());
                    ASSERT_DOUBLE_EQ(actual.cashflows()[i]->amount(),
                                     expected.cashflows()[i]->amount());
                }
            }
        }
    }
    EXPECT_GT(moved, 100);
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
