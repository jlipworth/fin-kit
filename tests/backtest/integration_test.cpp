#include "../test_helpers.hpp"

#include <chrono>
#include <cmath>
#include <functional>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <ql/quantlib.hpp>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

import finkit.backtest;
import finkit.risk;
import finkit.trading;
import finkit.types;

namespace {

using namespace finkit::backtest;
using namespace finkit::trading;
using namespace finkit::types;

using finkit::test::make_timestamp;

namespace ql = QuantLib;

// Helper to create bar events for testing
auto make_bar(const std::string& symbol, int year, int month, int day, double open, double high,
              double low, double close, double volume = 1000.0) -> BarEvent {
    return BarEvent{
        .symbol = symbol,
        .timestamp = make_timestamp(year, static_cast<unsigned>(month), static_cast<unsigned>(day)),
        .open = open,
        .high = high,
        .low = low,
        .close = close,
        .volume = volume};
}

// ============================================================================
// Deterministic strategies (fixed share counts, no NAV-derived rounding)
// ============================================================================

class FixedBuyStrategy : public IStrategy {
public:
    FixedBuyStrategy(std::string sym, double qty) : sym_(std::move(sym)), qty_(qty) {}
    auto name() const -> std::string override { return "FixedBuy"; }
    auto id() const -> std::string override { return "fixed_buy_" + sym_; }
    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        if (bar.symbol != sym_)
            return;
        if (!done_) {
            done_ = true;
            ctx.submit_order(make_market_order(sym_, OrderSide::Buy, qty_, id()));
        }
    }

private:
    std::string sym_;
    double qty_;
    bool done_{false};
};

class TwoBuyStrategy : public IStrategy {
public:
    explicit TwoBuyStrategy(std::string sym) : sym_(std::move(sym)) {}
    auto name() const -> std::string override { return "TwoBuy"; }
    auto id() const -> std::string override { return "two_buy_" + sym_; }
    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        if (bar.symbol != sym_)
            return;
        ++n_;
        if (n_ == 1 || n_ == 3)
            ctx.submit_order(make_market_order(sym_, OrderSide::Buy, 50.0, id()));
    }

private:
    std::string sym_;
    int n_{0};
};

// ============================================================================
// FullBacktestKnownPnL — main happy path
// ============================================================================

TEST(IntegrationTest, FullBacktestKnownPnL) {
    BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                          .end_date = ql::Date(5, ql::January, 2024),
                          .initial_capital = 100000.0,
                          .base_currency = Currency::USD,
                          .slippage_bps = 0.0,
                          .commission_per_share = 0.0,
                          .commission_pct = 0.0};
    BacktestEngine engine(config);
    auto feed = std::make_unique<InMemoryDataFeed>();
    feed->add_bar(make_bar("XYZ", 2024, 1, 2, 100, 100, 100, 100));
    feed->add_bar(make_bar("XYZ", 2024, 1, 3, 110, 110, 110, 110));
    feed->add_bar(make_bar("XYZ", 2024, 1, 4, 105, 105, 105, 105));
    feed->add_bar(make_bar("XYZ", 2024, 1, 5, 120, 120, 120, 120));
    engine.set_data_feed(std::move(feed));
    engine.add_strategy(std::make_unique<FixedBuyStrategy>("XYZ", 100.0));
    auto r = engine.run();

    EXPECT_EQ(r.total_trades, 1);
    EXPECT_EQ(r.winning_trades, 0);
    EXPECT_EQ(r.losing_trades, 0);
    EXPECT_DOUBLE_EQ(r.win_rate, 0.0);
    EXPECT_EQ(r.orders_rejected, 0);
    EXPECT_EQ(r.forced_liquidations, 0);
    EXPECT_DOUBLE_EQ(r.final_nav, 101000.0);
    EXPECT_DOUBLE_EQ(r.total_return_pct, 0.01);
    EXPECT_NEAR(r.max_drawdown_pct, 0.005, 1e-12);
    EXPECT_NEAR(r.sharpe_ratio, 4.597860488980133, 1e-9);

    // --- Newly populated BacktestResult metrics (hand-derived) --------------
    // The daily-return series is r = [0, 0, -0.005, 1500/99500] (n = 4):
    //   NAV path 100000, 100000, 99500, 101000 ⇒ returns above.
    //   mean = 401/159200 = 0.0025188442211055272.
    //
    // Sortino (stats convention): one sub-target (< 0) observation (-0.005) over
    // n = 4 ⇒ downside_dev = sqrt(0.005^2 / 4) = 0.0025 ⇒
    //   (mean / 0.0025) * sqrt(252) = 15.994164960857804.
    EXPECT_NEAR(r.sortino_ratio, 15.994164960857804, 1e-9);
    // CAGR (geometric, years = n/252 = 4/252): total_return = 0.01 ⇒
    //   (1.01)^(252/4) − 1 = 1.01^63 − 1 = 0.8717444252272819.
    EXPECT_NEAR(r.cagr, 0.8717444252272819, 1e-9);
    // Annualized return (arithmetic): mean * 252 = 0.0025188442211055272 * 252
    //   = 0.6347487437185929.
    EXPECT_NEAR(r.annualized_return_pct, 0.6347487437185929, 1e-9);
    // Calmar (stats): geometric annualized return / return-series max drawdown
    //   = 0.8717444252272819 / 0.005 = 174.34888504545623.
    EXPECT_NEAR(r.calmar_ratio, 174.34888504545623, 1e-6);
    // Max drawdown duration: peak at 1/3 (NAV 100000), trough 1/4, recovery to a new
    //   high on 1/5 ⇒ 1/5 − 1/3 = 2 calendar days.
    EXPECT_DOUBLE_EQ(r.max_drawdown_duration_days, 2.0);
    // Average (time-weighted) drawdown: per-bar drawdowns [0, 0, 0.005, 0], mean
    //   = 0.005/4 = 0.00125.
    EXPECT_NEAR(r.avg_drawdown_pct, 0.00125, 1e-12);
    // Trade stats: the single fill is an opening buy (realized P&L 0), so there are
    //   no winners, no losers, no completed round trip, and no gross loss.
    EXPECT_DOUBLE_EQ(r.profit_factor, 0.0); // no losing trades ⇒ undefined ⇒ 0
    EXPECT_DOUBLE_EQ(r.avg_trade_pnl, 0.0);
    EXPECT_DOUBLE_EQ(r.avg_winner, 0.0);
    EXPECT_DOUBLE_EQ(r.avg_loser, 0.0);
    EXPECT_DOUBLE_EQ(r.avg_holding_period_days, 0.0); // position never closed
    EXPECT_EQ(r.risk_breaches, 0);                    // monitor emitted no actions

    const auto& pf = engine.get_portfolio();
    auto p = pf.position("XYZ");
    ASSERT_TRUE(p.has_value());
    EXPECT_DOUBLE_EQ(p->quantity, 100.0);
    EXPECT_DOUBLE_EQ(p->avg_cost, 110.0);
}

// ============================================================================
// FullBacktestRejectedOrder — rejected-order path
// ============================================================================

TEST(IntegrationTest, FullBacktestRejectedOrder) {
    BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                          .end_date = ql::Date(5, ql::January, 2024),
                          .initial_capital = 100000.0,
                          .base_currency = Currency::USD,
                          .slippage_bps = 0.0,
                          .commission_per_share = 0.0};
    config.risk.limits.default_position_limits.max_quantity = 50.0;

    BacktestEngine engine(config);
    auto feed = std::make_unique<InMemoryDataFeed>();
    feed->add_bar(make_bar("XYZ", 2024, 1, 2, 100, 100, 100, 100));
    feed->add_bar(make_bar("XYZ", 2024, 1, 3, 110, 110, 110, 110));
    feed->add_bar(make_bar("XYZ", 2024, 1, 4, 105, 105, 105, 105));
    feed->add_bar(make_bar("XYZ", 2024, 1, 5, 120, 120, 120, 120));
    engine.set_data_feed(std::move(feed));
    engine.add_strategy(std::make_unique<TwoBuyStrategy>("XYZ"));
    auto r = engine.run();

    EXPECT_EQ(r.total_trades, 1);
    EXPECT_EQ(r.orders_rejected, 1);
    EXPECT_DOUBLE_EQ(r.final_nav, 100500.0);
    EXPECT_DOUBLE_EQ(r.total_return_pct, 0.005);
    auto p = engine.get_portfolio().position("XYZ");
    ASSERT_TRUE(p.has_value());
    EXPECT_DOUBLE_EQ(p->quantity, 50.0);
}

// ============================================================================
// Two-round-trip strategy: buy→sell (winner), buy→sell (loser), scheduled by the
// per-symbol bar index. Exercises the trade-statistics and return-based metrics.
// ============================================================================

class RoundTripStrategy : public IStrategy {
public:
    explicit RoundTripStrategy(std::string sym) : sym_(std::move(sym)) {}
    auto name() const -> std::string override { return "RoundTrip"; }
    auto id() const -> std::string override { return "round_trip_" + sym_; }
    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        if (bar.symbol != sym_)
            return;
        const int i = n_++;
        if (i == 0 || i == 5)
            ctx.submit_order(make_market_order(sym_, OrderSide::Buy, 100.0, id()));
        else if (i == 3 || i == 8)
            ctx.submit_order(make_market_order(sym_, OrderSide::Sell, 100.0, id()));
    }

private:
    std::string sym_;
    int n_{0};
};

// ============================================================================
// FullBacktestRoundTripMetrics — pins the trade + return metrics on a scenario
// with two completed round trips (one winner, one loser) and four down days.
// ============================================================================

TEST(IntegrationTest, FullBacktestRoundTripMetrics) {
    BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                          .end_date = ql::Date(11, ql::January, 2024),
                          .initial_capital = 100000.0,
                          .base_currency = Currency::USD,
                          .slippage_bps = 0.0,
                          .commission_per_share = 0.0,
                          .commission_pct = 0.0};
    BacktestEngine engine(config);
    auto feed = std::make_unique<InMemoryDataFeed>();
    // Flat bars (o=h=l=c) so the market-order fill price equals the bar price
    // regardless of fill model. Market orders fill on the NEXT bar.
    feed->add_bar(make_bar("RT", 2024, 1, 2, 100, 100, 100, 100)); // i0: submit BUY
    feed->add_bar(make_bar("RT", 2024, 1, 3, 100, 100, 100, 100)); // i1: BUY fills @100
    feed->add_bar(make_bar("RT", 2024, 1, 4, 98, 98, 98, 98));     // i2: mark 98 (down)
    feed->add_bar(make_bar("RT", 2024, 1, 5, 96, 96, 96, 96)); // i3: mark 96 (down), submit SELL
    feed->add_bar(make_bar("RT", 2024, 1, 6, 110, 110, 110, 110)); // i4: SELL fills @110, close RT1
    feed->add_bar(make_bar("RT", 2024, 1, 7, 110, 110, 110, 110)); // i5: submit BUY
    feed->add_bar(make_bar("RT", 2024, 1, 8, 110, 110, 110, 110)); // i6: BUY fills @110
    feed->add_bar(make_bar("RT", 2024, 1, 9, 112, 112, 112, 112)); // i7: mark 112 (up)
    feed->add_bar(
        make_bar("RT", 2024, 1, 10, 109, 109, 109, 109)); // i8: mark 109 (down), submit SELL
    feed->add_bar(
        make_bar("RT", 2024, 1, 11, 105, 105, 105, 105)); // i9: SELL fills @105, close RT2
    engine.set_data_feed(std::move(feed));
    engine.add_strategy(std::make_unique<RoundTripStrategy>("RT"));
    auto r = engine.run();

    // Four fills: BUY@100, SELL@110 (RT1), BUY@110, SELL@105 (RT2).
    //   RT1 realized = (110 − 100) * 100 = +1000 (winner)
    //   RT2 realized = (105 − 110) * 100 =  −500 (loser)
    // Opening buys realize 0.
    EXPECT_EQ(r.total_trades, 4);
    EXPECT_EQ(r.winning_trades, 1);
    EXPECT_EQ(r.losing_trades, 1);
    EXPECT_DOUBLE_EQ(r.win_rate, 0.25);
    EXPECT_DOUBLE_EQ(r.largest_winner, 1000.0);
    EXPECT_DOUBLE_EQ(r.largest_loser, -500.0);
    EXPECT_DOUBLE_EQ(r.avg_winner, 1000.0);           // 1000 / 1
    EXPECT_DOUBLE_EQ(r.avg_loser, -500.0);            // −500 / 1
    EXPECT_DOUBLE_EQ(r.profit_factor, 2.0);           // gross 1000 / gross 500
    EXPECT_DOUBLE_EQ(r.avg_trade_pnl, 125.0);         // (0 + 1000 + 0 − 500) / 4
    EXPECT_DOUBLE_EQ(r.avg_holding_period_days, 3.0); // RT1 1/3→1/6, RT2 1/8→1/11

    EXPECT_DOUBLE_EQ(r.final_nav, 100500.0);
    EXPECT_DOUBLE_EQ(r.total_return_pct, 0.005);

    // NAV path: 100000, 100000, 99800, 99600, 101000, 101000, 101000, 101200,
    //           100900, 100500  ⇒ daily returns (n=10):
    //   [0, 0, −0.002, −1000/499000, 1400/99600, 0, 0, 200/101000,
    //    −300/101200, −400/100900]  (four sub-zero observations).
    // Values below are the stats-module results for that return series.
    EXPECT_NEAR(r.sharpe_ratio, 1.5977520821878204, 1e-9);
    EXPECT_NEAR(r.sortino_ratio, 4.492718590047375, 1e-9);
    EXPECT_NEAR(r.calmar_ratio, 19.36188931222231, 1e-6);
    EXPECT_NEAR(r.cagr, 0.13392611184343295, 1e-9);
    EXPECT_NEAR(r.annualized_return_pct, 0.12861240628037865, 1e-9);
    // NAV-based drawdown: peak 101200 (1/9), trough 100500 (1/11) ⇒ 700/101200.
    EXPECT_NEAR(r.max_drawdown_pct, 0.00691699604743083, 1e-12);
    EXPECT_NEAR(r.avg_drawdown_pct, 0.0015881422924901186, 1e-12);
    // Longest peak-to-recovery span: the peak on 1/3 (NAV 100000) stays underwater
    //   through 1/4, 1/5 and recovers to a new high on 1/6 ⇒ 1/6 − 1/3 = 3 days. The
    //   final underwater run (peak 1/9 → unrecovered at end 1/11) is only 2 days.
    EXPECT_DOUBLE_EQ(r.max_drawdown_duration_days, 3.0);

    EXPECT_EQ(r.orders_rejected, 0);
    EXPECT_EQ(r.forced_liquidations, 0);
    EXPECT_EQ(r.risk_breaches, 0);

    auto p = engine.get_portfolio().position("RT");
    ASSERT_TRUE(p.has_value());
    EXPECT_TRUE(p->is_flat());
}

// ============================================================================
// DrawdownBreachForcedLiquidationExecutes — end-to-end regression for the
// risk-engine liquidation flow: the engine's own liquidation order must pass
// the symbol lock (it previously deadlocked on it and never flattened the
// book), and monitor() must latch (previously it re-fired a fresh Liquidate
// event with duplicate orders on every bar while the breach persisted).
// ============================================================================

TEST(IntegrationTest, DrawdownBreachForcedLiquidationExecutes) {
    BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                          .end_date = ql::Date(5, ql::January, 2024),
                          .initial_capital = 100000.0,
                          .base_currency = Currency::USD,
                          .slippage_bps = 0.0,
                          .commission_per_share = 0.0,
                          .commission_pct = 0.0};
    config.risk.limits.pnl.max_drawdown_pct = 0.10;

    BacktestEngine engine(config);
    auto feed = std::make_unique<InMemoryDataFeed>();
    // NAV path: buy 900 @ 100 fills on 1/3 (cash 10000, position 90000).
    // 1/4 marks 88: nav = 10000 + 900*88 = 89200, drawdown 10.8% > 10% ->
    // monitor emits ONE Liquidate event and a sell-900 order; the sell fills
    // on 1/5 @ 88, realizing (88 - 100) * 900 = -10800 and flattening the book.
    feed->add_bar(make_bar("XYZ", 2024, 1, 2, 100, 100, 100, 100));
    feed->add_bar(make_bar("XYZ", 2024, 1, 3, 100, 100, 100, 100));
    feed->add_bar(make_bar("XYZ", 2024, 1, 4, 88, 88, 88, 88));
    feed->add_bar(make_bar("XYZ", 2024, 1, 5, 88, 88, 88, 88));
    engine.set_data_feed(std::move(feed));
    engine.add_strategy(std::make_unique<FixedBuyStrategy>("XYZ", 900.0));
    auto r = engine.run();

    // The liquidation order must NOT be rejected by its own symbol lock.
    EXPECT_EQ(r.orders_rejected, 0);
    // One breach, one Liquidate event (latched), one forced liquidation.
    EXPECT_EQ(r.risk_breaches, 1);
    EXPECT_EQ(r.forced_liquidations, 1);
    // Both fills happened: opening buy + liquidation sell.
    EXPECT_EQ(r.total_trades, 2);
    EXPECT_EQ(r.losing_trades, 1);
    EXPECT_DOUBLE_EQ(r.largest_loser, -10800.0);
    // Book flattened at the liquidation price: nav = 10000 + 900*88 = 89200.
    EXPECT_DOUBLE_EQ(r.final_nav, 89200.0);
    auto p = engine.get_portfolio().position("XYZ");
    ASSERT_TRUE(p.has_value());
    EXPECT_TRUE(p->is_flat());
}

// ============================================================================
// InstrumentCurrencyFlowsIntoPortfolio — regression: the engine hardcoded USD
// into Portfolio::apply_fill, so a non-USD instrument's cash leg landed in the
// USD bucket and its position value was never FX-converted in NAV.
// ============================================================================

TEST(IntegrationTest, InstrumentCurrencyFlowsIntoPortfolio) {
    BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                          .end_date = ql::Date(5, ql::January, 2024),
                          .initial_capital = 100000.0,
                          .base_currency = Currency::USD,
                          .slippage_bps = 0.0,
                          .commission_per_share = 0.0,
                          .commission_pct = 0.0};
    // EUR-denominated instrument, declared via risk reference data.
    config.risk.instrument_info["EFOO"].currency = Currency::EUR;

    BacktestEngine engine(config);
    auto fx = std::make_unique<StaticFXProvider>();
    fx->set_rate(Currency::EUR, Currency::USD, 1.25);
    engine.set_fx_provider(std::move(fx));

    auto feed = std::make_unique<InMemoryDataFeed>();
    feed->add_bar(make_bar("EFOO", 2024, 1, 2, 50, 50, 50, 50)); // submit buy 100
    feed->add_bar(make_bar("EFOO", 2024, 1, 3, 50, 50, 50, 50)); // fills @ EUR 50
    feed->add_bar(make_bar("EFOO", 2024, 1, 4, 60, 60, 60, 60)); // marks EUR 60
    engine.set_data_feed(std::move(feed));
    engine.add_strategy(std::make_unique<FixedBuyStrategy>("EFOO", 100.0));
    auto r = engine.run();

    const auto& pf = engine.get_portfolio();
    // The cash leg is EUR -5000 (100 @ EUR 50), NOT USD -5000.
    EXPECT_DOUBLE_EQ(pf.cash(Currency::EUR), -5000.0);
    EXPECT_DOUBLE_EQ(pf.cash(Currency::USD), 100000.0);
    auto p = pf.position("EFOO");
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(p->currency, Currency::EUR);
    // NAV (USD): 100000 + 1.25 * (-5000 + 100*60) = 100000 + 1250 = 101250.
    EXPECT_DOUBLE_EQ(r.final_nav, 101250.0);
    EXPECT_DOUBLE_EQ(r.total_return_pct, 0.0125);
}

// ============================================================================
// MultiBarDaysSampleOneReturnPerDay — regression: "daily" returns were sampled
// per BAR, so a multi-symbol/intraday feed produced several observations per
// day that were still annualized with sqrt(252), understating Sharpe by
// ~sqrt(bars-per-day).
// ============================================================================

TEST(IntegrationTest, MultiBarDaysSampleOneReturnPerDay) {
    BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                          .end_date = ql::Date(3, ql::January, 2024),
                          .initial_capital = 100000.0,
                          .base_currency = Currency::USD,
                          .slippage_bps = 0.0,
                          .commission_per_share = 0.0,
                          .commission_pct = 0.0};
    BacktestEngine engine(config);
    auto feed = std::make_unique<InMemoryDataFeed>();
    // TWO bars per calendar day (equal timestamps are legal and delivered).
    feed->add_bar(make_bar("XYZ", 2024, 1, 2, 100, 100, 100, 100)); // submit buy
    feed->add_bar(make_bar("XYZ", 2024, 1, 2, 100, 100, 100, 100)); // fills @100
    feed->add_bar(make_bar("XYZ", 2024, 1, 3, 121, 121, 121, 121));
    feed->add_bar(make_bar("XYZ", 2024, 1, 3, 121, 121, 121, 121));
    engine.set_data_feed(std::move(feed));
    engine.add_strategy(std::make_unique<FixedBuyStrategy>("XYZ", 100.0));
    auto r = engine.run();

    // Daily returns are [0, 0.021] (day1 flat, day2 +2100/100000): n = 2, one
    // per DAY, not one per bar.
    //   mean = 0.0105; sample std = 0.0105*sqrt(2)
    //   sharpe = mean/std * sqrt(252) = sqrt(252/2) = sqrt(126).
    // Per-bar sampling ([0, 0, 0.021, 0], n = 4) gave 0.5*sqrt(252) ~ 7.94.
    EXPECT_NEAR(r.sharpe_ratio, std::sqrt(126.0), 1e-12);
    // Arithmetic annualization over the DAILY series: 0.0105 * 252 = 2.646.
    EXPECT_NEAR(r.annualized_return_pct, 2.646, 1e-12);
    EXPECT_DOUBLE_EQ(r.final_nav, 102100.0);
}

// ============================================================================
// Shared fixtures for the scenarios below
// ============================================================================

/// Runs a scripted action keyed by (day of January, bar symbol). Restartable.
class CalendarStrategy : public IStrategy {
public:
    using Action = std::function<void(StrategyContext&)>;
    using Script = std::map<std::pair<int, std::string>, Action>;
    explicit CalendarStrategy(Script script) : script_(std::move(script)) {}
    auto name() const -> std::string override { return "Calendar"; }
    auto id() const -> std::string override { return "calendar"; }
    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        if (auto it = script_.find({ctx.current_date.dayOfMonth(), bar.symbol});
            it != script_.end()) {
            it->second(ctx);
        }
        if (observe) {
            observe(bar, ctx);
        }
    }
    void on_risk_action(const finkit::risk::RiskActionEvent& event, StrategyContext& ctx) override {
        actions.push_back(event);
        if (react) {
            react(event, ctx);
        }
    }
    std::function<void(const BarEvent&, StrategyContext&)> observe;
    std::function<void(const finkit::risk::RiskActionEvent&, StrategyContext&)> react;
    std::vector<finkit::risk::RiskActionEvent> actions;

private:
    Script script_;
};

auto frictionless(double capital = 100000.0) -> BacktestConfig {
    BacktestConfig config;
    config.start_date = ql::Date(1, ql::January, 2024);
    config.end_date = ql::Date(31, ql::January, 2024);
    config.initial_capital = capital;
    config.slippage_bps = 0.0;
    return config;
}

auto order_gtc(Order order) -> Order {
    order.tif = TimeInForce::GTC;
    return order;
}

/// One flat bar per (day of January, symbol, price), delivered in list order.
auto january(std::vector<std::tuple<int, std::string, double>> bars)
    -> std::unique_ptr<InMemoryDataFeed> {
    auto feed = std::make_unique<InMemoryDataFeed>();
    for (const auto& [day, symbol, price] : bars) {
        feed->add_bar(make_bar(symbol, 2024, 1, day, price, price, price, price));
    }
    return feed;
}

// ============================================================================
// Forced-liquidation lifecycle
// ============================================================================

// Working orders on a liquidated symbol are cancelled first: here a resting
// take-profit sell would fill alongside the liquidation and flip the book short.
TEST(IntegrationTest, LiquidationCancelsWorkingOrdersOnAffectedSymbols) {
    auto config = frictionless();
    config.risk.limits.pnl.max_drawdown_pct = 0.10;
    BacktestEngine engine(config);
    engine.set_data_feed(
        january({{2, "XYZ", 100}, {3, "XYZ", 100}, {4, "XYZ", 88}, {5, "XYZ", 95}}));
    engine.add_strategy(std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 900.0));
         }},
        {{3, "XYZ"}, [](StrategyContext& ctx) {
             ctx.submit_order(order_gtc(make_limit_order("XYZ", OrderSide::Sell, 900.0, 94.0)));
         }}}));
    // The limit is out of reach on 4 Jan (88) but fillable on 5 Jan (95), the bar
    // on which the liquidation order executes.
    auto r = engine.run();
    EXPECT_EQ(r.forced_liquidations, 1);
    EXPECT_EQ(r.total_trades, 2); // entry + liquidation, not the take-profit
    EXPECT_DOUBLE_EQ(engine.get_portfolio().position("XYZ")->quantity, 0.0);
}

// The hard-to-borrow gate counts pending sells, but a forced liquidation only
// closes a long and must never be blocked by it.
TEST(IntegrationTest, LiquidationExecutesOnHardToBorrowSymbol) {
    auto config = frictionless();
    config.risk.limits.pnl.max_drawdown_pct = 0.10;
    config.borrow["XYZ"].hard_to_borrow = true;
    BacktestEngine engine(config);
    engine.set_data_feed(
        january({{2, "XYZ", 100}, {3, "XYZ", 100}, {4, "XYZ", 88}, {5, "XYZ", 88}}));
    engine.add_strategy(std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 900.0));
         }},
        {{3, "XYZ"}, [](StrategyContext& ctx) {
             ctx.submit_order(order_gtc(make_limit_order("XYZ", OrderSide::Sell, 900.0, 150.0)));
         }}}));
    auto r = engine.run();
    EXPECT_EQ(r.orders_rejected, 0);
    EXPECT_EQ(r.forced_liquidations, 1);
    EXPECT_TRUE(engine.get_portfolio().position("XYZ")->is_flat());
}

// Once flat, locks are released and trading resumes without the old high-water
// mark re-triggering liquidation of every new position.
TEST(IntegrationTest, TradingResumesAfterLiquidationCompletes) {
    auto config = frictionless();
    config.risk.limits.pnl.max_drawdown_pct = 0.10;
    BacktestEngine engine(config);
    engine.set_data_feed(january({{2, "XYZ", 100},
                                  {3, "XYZ", 100},
                                  {4, "XYZ", 88},
                                  {5, "XYZ", 88},
                                  {6, "XYZ", 88},
                                  {7, "XYZ", 90}}));
    OrderId blocked{99};
    OrderId resumed{0};
    engine.add_strategy(std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 900.0));
         }},
        {{4, "XYZ"},
         [&](StrategyContext& ctx) {
             blocked = ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 1.0));
         }},
        {{5, "XYZ"}, [&](StrategyContext& ctx) {
             resumed = ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 100.0));
         }}}));
    auto r = engine.run();
    EXPECT_EQ(blocked, OrderId{0}); // liquidation still in progress
    EXPECT_NE(resumed, OrderId{0});
    EXPECT_EQ(r.forced_liquidations, 1);
    EXPECT_EQ(r.risk_breaches, 1);
    EXPECT_DOUBLE_EQ(engine.get_portfolio().position("XYZ")->quantity, 100.0);
    EXPECT_DOUBLE_EQ(r.final_nav, 89400.0); // 89200 + 100 * (90 - 88)
    // Reported drawdown is still measured from the true high.
    EXPECT_NEAR(r.max_drawdown_pct, 0.108, 1e-12);
}

TEST(IntegrationTest, StrategiesCannotForgeOrCancelLiquidations) {
    auto config = frictionless();
    config.risk.limits.pnl.max_drawdown_pct = 0.10;
    BacktestEngine engine(config);
    engine.set_data_feed(
        january({{2, "XYZ", 100}, {3, "XYZ", 100}, {4, "XYZ", 88}, {5, "XYZ", 88}}));
    OrderId forged{99};
    int cancelled = 0;
    auto strategy = std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 900.0));
         }},
        {{4, "XYZ"}, [&](StrategyContext& ctx) {
             for (const auto& open : ctx.get_open_orders()) {
                 cancelled += ctx.cancel_order(open.id) ? 1 : 0;
             }
         }}});
    strategy->react = [&](const auto& event, StrategyContext& ctx) {
        // Replaying the engine's own order would sell the position twice.
        forged = ctx.submit_order(event.generated_orders.at(0));
    };
    engine.add_strategy(std::move(strategy));
    auto r = engine.run();
    EXPECT_EQ(forged, OrderId{0});
    EXPECT_EQ(cancelled, 0);
    EXPECT_EQ(r.total_trades, 2);
    EXPECT_TRUE(engine.get_portfolio().position("XYZ")->is_flat());
}

// ============================================================================
// Risk limits see new symbols (regression: first orders bypassed notional limits)
// ============================================================================

TEST(IntegrationTest, FirstMarketOrderInSymbolIsConcentrationChecked) {
    auto config = frictionless();
    config.risk.limits.default_position_limits.max_concentration_pct = 0.10;
    BacktestEngine engine(config);
    engine.set_data_feed(january({{2, "XYZ", 100}, {3, "XYZ", 100}}));
    engine.add_strategy(std::make_unique<FixedBuyStrategy>("XYZ", 900.0));
    auto r = engine.run();
    EXPECT_EQ(r.orders_rejected, 1);
    EXPECT_EQ(r.total_trades, 0);
}

TEST(IntegrationTest, DailyLossLimitAppliesAcrossTheTradingDay) {
    auto config = frictionless();
    config.risk.limits.pnl.max_daily_loss_pct = 0.05;
    BacktestEngine engine(config);
    engine.set_data_feed(january(
        {{2, "XYZ", 100}, {3, "XYZ", 100}, {4, "XYZ", 90}, {5, "XYZ", 90}, {8, "XYZ", 90}}));
    auto buy = [](OrderId& id) {
        return [&id](StrategyContext& ctx) {
            id = ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 10.0));
        };
    };
    OrderId on_loss_day{99};
    OrderId next_day{0};
    auto strategy = std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 900.0));
         }},
        {{4, "XYZ"}, buy(on_loss_day)},
        {{5, "XYZ"}, buy(next_day)}});
    auto* raw = strategy.get();
    engine.add_strategy(std::move(strategy));
    auto r = engine.run();
    EXPECT_EQ(on_loss_day, OrderId{0}); // -9% on 4 Jan
    EXPECT_NE(next_day, OrderId{0});
    ASSERT_EQ(raw->actions.size(), 1u);
    EXPECT_EQ(raw->actions[0].limit_name, "max_daily_loss");
    EXPECT_EQ(r.forced_liquidations, 0);
}

// ============================================================================
// Same-timestamp bars are one market observation
// ============================================================================

// Long 500 AAA / short 500 BBB, both +20% at the same timestamp: NAV never
// moves. Marking the legs one at a time produced a phantom +10% high followed
// by a "drawdown" that liquidated the hedge.
TEST(IntegrationTest, HedgedPairHasNoPhantomDrawdown) {
    auto config = frictionless();
    config.risk.limits.pnl.max_drawdown_pct = 0.05;
    BacktestEngine engine(config);
    engine.set_data_feed(january({{2, "AAA", 100},
                                  {2, "BBB", 100},
                                  {3, "AAA", 100},
                                  {3, "BBB", 100},
                                  {4, "AAA", 120},
                                  {4, "BBB", 120},
                                  {5, "BBB", 90},
                                  {5, "AAA", 90}}));
    auto strategy = std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "AAA"}, [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("AAA", OrderSide::Buy, 500.0));
             ctx.submit_order(make_market_order("BBB", OrderSide::Sell, 500.0));
         }}});
    std::vector<double> navs;
    strategy->observe = [&](const BarEvent&, StrategyContext& ctx) {
        navs.push_back(ctx.portfolio.nav(ctx.fx));
    };
    engine.add_strategy(std::move(strategy));
    auto r = engine.run();
    EXPECT_EQ(r.forced_liquidations, 0);
    EXPECT_DOUBLE_EQ(r.max_drawdown_pct, 0.0);
    EXPECT_DOUBLE_EQ(engine.get_portfolio().high_water_mark(), 100000.0);
    ASSERT_EQ(navs.size(), 8u); // every bar is still delivered
    for (double nav : navs) {
        EXPECT_DOUBLE_EQ(nav, 100000.0);
    }
}

// ============================================================================
// Degenerate NAV: insolvency and no starting capital
// ============================================================================

TEST(IntegrationTest, InsolventRunHasFiniteCorrectlySignedReturns) {
    BacktestEngine engine(frictionless(10000.0));
    // Short 100 @ 100, squeezed to 300 (NAV -10000), then back to 250 (NAV -5000).
    engine.set_data_feed(
        january({{2, "XYZ", 100}, {3, "XYZ", 100}, {4, "XYZ", 300}, {5, "XYZ", 250}}));
    engine.add_strategy(std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"}, [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Sell, 100.0));
         }}}));
    auto r = engine.run();
    EXPECT_DOUBLE_EQ(r.final_nav, -5000.0);
    EXPECT_DOUBLE_EQ(r.total_return_pct, -1.5);
    // Daily returns [0, 0, -2, 0]: the partial recovery from a negative base is
    // undefined, not a further -50%.
    EXPECT_DOUBLE_EQ(r.annualized_return_pct, -0.5 * 252.0);
    EXPECT_DOUBLE_EQ(r.cagr, -1.0);
    EXPECT_DOUBLE_EQ(r.max_drawdown_pct, 2.0);
    EXPECT_DOUBLE_EQ(r.calmar_ratio, -0.5);
    EXPECT_TRUE(std::isfinite(r.sharpe_ratio));
    EXPECT_TRUE(std::isfinite(r.sortino_ratio));
}

TEST(IntegrationTest, ZeroInitialCapitalYieldsZeroReturn) {
    BacktestEngine engine(frictionless(0.0));
    engine.set_data_feed(january({{2, "XYZ", 100}, {3, "XYZ", 100}, {4, "XYZ", 110}}));
    engine.add_strategy(std::make_unique<FixedBuyStrategy>("XYZ", 10.0));
    auto r = engine.run();
    EXPECT_DOUBLE_EQ(r.final_nav, 100.0);
    EXPECT_DOUBLE_EQ(r.total_return_pct, 0.0);
    EXPECT_TRUE(std::isfinite(r.sharpe_ratio));
    EXPECT_TRUE(std::isfinite(r.cagr));
}

// ============================================================================
// Re-running an engine
// ============================================================================

TEST(IntegrationTest, RerunStartsFromScratch) {
    auto config = frictionless();
    config.commission_per_share = 0.01;
    config.risk.limits.pnl.max_drawdown_pct = 0.10;
    config.listing_windows["OLD"].delisted_at = make_timestamp(2024, 1, 4);
    BacktestEngine engine(config);
    engine.set_data_feed(january({{2, "XYZ", 100},
                                  {2, "OLD", 10},
                                  {3, "XYZ", 100},
                                  {3, "OLD", 10},
                                  {4, "XYZ", 88},
                                  {5, "XYZ", 88},
                                  {8, "XYZ", 90}}));
    engine.add_strategy(std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 900.0));
             ctx.submit_order(make_market_order("OLD", OrderSide::Buy, 10.0));
         }},
        {{5, "XYZ"}, [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 50.0));
             ctx.submit_order(order_gtc(make_limit_order("XYZ", OrderSide::Buy, 5.0, 1.0)));
         }}}));
    const auto first = engine.run();
    const auto second = engine.run();
    EXPECT_EQ(first.forced_liquidations, 2); // drawdown + delisting
    EXPECT_EQ(second.total_trades, first.total_trades);
    EXPECT_EQ(second.forced_liquidations, first.forced_liquidations);
    EXPECT_EQ(second.risk_breaches, first.risk_breaches);
    EXPECT_EQ(second.orders_rejected, first.orders_rejected);
    EXPECT_EQ(second.delisting_events.size(), 1u);
    EXPECT_DOUBLE_EQ(second.final_nav, first.final_nav);
    EXPECT_DOUBLE_EQ(second.total_return_pct, first.total_return_pct);
    EXPECT_DOUBLE_EQ(second.max_drawdown_pct, first.max_drawdown_pct);
    EXPECT_DOUBLE_EQ(second.sharpe_ratio, first.sharpe_ratio);
    EXPECT_DOUBLE_EQ(second.avg_trade_pnl, first.avg_trade_pnl);
}

// ============================================================================
// Trade statistics are net of commissions
// ============================================================================

TEST(IntegrationTest, TradePnlIsNetOfEntryAndExitCommissions) {
    auto config = frictionless();
    config.commission_per_share = 0.10;
    BacktestEngine engine(config);
    // Buy 100 @ 100, sell 50 @ 100.15 (gross +7.50, commissions 5 + 5: a loser),
    // then sell 50 @ 110 (gross +500, net +490).
    engine.set_data_feed(
        january({{2, "XYZ", 100}, {3, "XYZ", 100}, {4, "XYZ", 100.15}, {5, "XYZ", 110}}));
    auto sell_half = [](StrategyContext& ctx) {
        ctx.submit_order(make_market_order("XYZ", OrderSide::Sell, 50.0));
    };
    engine.add_strategy(std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 100.0));
         }},
        {{3, "XYZ"}, sell_half},
        {{4, "XYZ"}, sell_half}}));
    auto r = engine.run();
    EXPECT_EQ(r.total_trades, 3);
    EXPECT_EQ(r.losing_trades, 1); // the opening fill is not a losing trade
    EXPECT_EQ(r.winning_trades, 1);
    EXPECT_NEAR(r.largest_loser, -2.5, 1e-9);
    EXPECT_NEAR(r.largest_winner, 490.0, 1e-9);
    // Fully closed book: trade P&L sums to the change in NAV.
    EXPECT_NEAR(r.avg_trade_pnl * 3.0, r.final_nav - 100000.0, 1e-9);
}

// ============================================================================
// FullBacktestNoStrategyNoTrades — sanity / regression
// ============================================================================

TEST(IntegrationTest, FullBacktestNoStrategyNoTrades) {
    BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                          .end_date = ql::Date(5, ql::January, 2024),
                          .initial_capital = 100000.0,
                          .base_currency = Currency::USD};
    BacktestEngine engine(config);
    auto feed = std::make_unique<InMemoryDataFeed>();
    feed->add_bar(make_bar("XYZ", 2024, 1, 2, 100, 100, 100, 100));
    feed->add_bar(make_bar("XYZ", 2024, 1, 3, 110, 110, 110, 110));
    engine.set_data_feed(std::move(feed));
    auto r = engine.run();
    EXPECT_EQ(r.total_trades, 0);
    EXPECT_EQ(r.orders_rejected, 0);
    EXPECT_DOUBLE_EQ(r.final_nav, 100000.0);
    EXPECT_DOUBLE_EQ(r.total_return_pct, 0.0);
    EXPECT_DOUBLE_EQ(r.max_drawdown_pct, 0.0);
}

// ============================================================================
// Liquidation and halt clear every resting order
// ============================================================================

TEST(IntegrationTest, LiquidationCancelsRestingOrdersOnFlatSymbols) {
    auto config = frictionless();
    config.risk.limits.pnl.max_drawdown_pct = 0.10;
    BacktestEngine engine(config);
    engine.set_data_feed(january({{2, "XYZ", 100},
                                  {2, "ABC", 50},
                                  {3, "XYZ", 100},
                                  {3, "ABC", 50},
                                  {4, "XYZ", 88},
                                  {4, "ABC", 50},
                                  {5, "XYZ", 88},
                                  {5, "ABC", 39}}));
    std::vector<Order> open_after;
    auto strategy = std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 900.0));
             // Flat in ABC: this entry would fill at 39 while XYZ is being liquidated.
             ctx.submit_order(order_gtc(make_limit_order("ABC", OrderSide::Buy, 100.0, 40.0)));
         }},
        {{4, "XYZ"}, [&](StrategyContext& ctx) {
             open_after = ctx.get_open_orders();
         }}});
    engine.add_strategy(std::move(strategy));
    auto r = engine.run();
    ASSERT_EQ(open_after.size(), 1u); // only the liquidation order itself
    EXPECT_TRUE(open_after[0].is_risk_liquidation);
    EXPECT_EQ(r.forced_liquidations, 1);
    EXPECT_EQ(r.total_trades, 2);
    EXPECT_FALSE(engine.get_portfolio().position("ABC").has_value());
    EXPECT_TRUE(engine.get_portfolio().position("XYZ")->is_flat());
}

// Trading stops on a halt, so nothing accepted earlier may fill afterwards.
TEST(IntegrationTest, HaltCancelsAllRestingOrders) {
    using namespace finkit::risk;
    // Halts on 3 Jan, with orders resting in two symbols.
    class HaltingRiskEngine : public StandardRiskEngine {
    public:
        auto monitor_at_nav(const IPortfolio& /*portfolio*/, const IFXRateProvider& /*fx*/,
                            Timestamp now,
                            double /*nav*/) -> std::vector<RiskActionEvent> override {
            RiskActionEvent event;
            event.action = now == make_timestamp(2024, 1, 3) ? RiskActionEvent::Action::Halt
                                                             : RiskActionEvent::Action::Alert;
            event.timestamp = now;
            return {event};
        }
    };
    BacktestEngine engine(frictionless());
    engine.set_risk_engine(std::make_unique<HaltingRiskEngine>());
    engine.set_data_feed(january({{2, "XYZ", 100},
                                  {2, "ABC", 50},
                                  {3, "XYZ", 100},
                                  {3, "ABC", 50},
                                  {4, "XYZ", 80},
                                  {4, "ABC", 30}}));
    std::vector<size_t> open_counts;
    auto strategy = std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"}, [](StrategyContext& ctx) {
             ctx.submit_order(order_gtc(make_limit_order("XYZ", OrderSide::Buy, 1.0, 90.0)));
             ctx.submit_order(order_gtc(make_limit_order("ABC", OrderSide::Buy, 1.0, 40.0)));
         }}});
    strategy->observe = [&](const BarEvent& bar, StrategyContext& ctx) {
        if (bar.symbol == "ABC") {
            open_counts.push_back(ctx.get_open_orders().size());
        }
    };
    engine.add_strategy(std::move(strategy));
    auto r = engine.run();
    EXPECT_EQ(open_counts, (std::vector<size_t>{2, 0, 0})); // an alert cancels nothing
    EXPECT_EQ(r.total_trades, 0);
    EXPECT_EQ(r.forced_liquidations, 0);
}

// The strategy closes its own position on the bar that breaches the limit. The
// engine used to enter liquidation with nothing to liquidate.
TEST(IntegrationTest, DrawdownBreachOnFlatBookDoesNotStartLiquidation) {
    auto config = frictionless();
    config.risk.limits.pnl.max_drawdown_pct = 0.10;
    BacktestEngine engine(config);
    engine.set_data_feed(january(
        {{2, "XYZ", 100}, {3, "XYZ", 100}, {4, "XYZ", 88}, {5, "XYZ", 88}, {8, "XYZ", 90}}));
    OrderId reentry{0};
    auto strategy = std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 900.0));
         }},
        {{3, "XYZ"},
         [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Sell, 900.0));
         }},
        {{4, "XYZ"}, [&](StrategyContext& ctx) {
             reentry = ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 100.0));
         }}});
    auto* raw = strategy.get();
    engine.add_strategy(std::move(strategy));
    auto r = engine.run();
    ASSERT_EQ(raw->actions.size(), 1u);
    EXPECT_EQ(raw->actions[0].action, finkit::risk::RiskActionEvent::Action::Alert);
    EXPECT_EQ(r.forced_liquidations, 0);
    EXPECT_NE(reentry, OrderId{0}); // trading is open on the very same bar
    EXPECT_DOUBLE_EQ(r.final_nav, 89400.0);
}

TEST(IntegrationTest, InvalidQuantityOrdersAreRejectedAndCounted) {
    BacktestEngine engine(frictionless());
    engine.set_data_feed(january({{2, "XYZ", 100}, {3, "XYZ", 100}}));
    std::vector<OrderId> ids;
    engine.add_strategy(std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"}, [&](StrategyContext& ctx) {
             for (double qty : {0.0, -5.0, std::nan(""), HUGE_VAL}) {
                 ids.push_back(ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, qty)));
             }
         }}}));
    auto r = engine.run();
    EXPECT_EQ(ids, std::vector<OrderId>(4, OrderId{0}));
    EXPECT_EQ(r.orders_rejected, 4);
    EXPECT_EQ(r.total_trades, 0);
    EXPECT_DOUBLE_EQ(r.final_nav, 100000.0);
}

// ============================================================================
// Pre-trade checks count working orders
// ============================================================================

/// Runs `submit` on 2 Jan with XYZ and ABC at 100, holding `held` XYZ. Returns
/// whether each order was accepted.
auto accepted_orders(BacktestConfig config, double held,
                     std::vector<Order> orders) -> std::vector<bool> {
    BacktestEngine engine(std::move(config));
    engine.set_data_feed(january({{2, "XYZ", 100},
                                  {2, "ABC", 100},
                                  {3, "XYZ", 100},
                                  {3, "ABC", 100},
                                  {4, "XYZ", 100},
                                  {4, "ABC", 100}}));
    std::vector<bool> accepted;
    engine.add_strategy(std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "ABC"},
         [&](StrategyContext& ctx) {
             if (held != 0.0) {
                 ctx.submit_order(make_market_order(
                     "XYZ", held > 0.0 ? OrderSide::Buy : OrderSide::Sell, std::abs(held)));
             }
         }},
        {{3, "ABC"}, [&](StrategyContext& ctx) {
             for (const auto& order : orders) {
                 accepted.push_back(ctx.submit_order(order) != OrderId{0});
             }
         }}}));
    engine.run();
    return accepted;
}

TEST(IntegrationTest, PreTradeCountsWorkingOrders) {
    const auto buy = [](const char* symbol, double qty) {
        return make_market_order(symbol, OrderSide::Buy, qty);
    };
    const auto sell = [](const char* symbol, double qty) {
        return make_market_order(symbol, OrderSide::Sell, qty);
    };
    using Accepted = std::vector<bool>;

    auto notional = frictionless();
    notional.risk.limits.default_position_limits.max_notional = 10000.0;
    // Same side, same symbol: 60 + 60 breaks the 100-share equivalent.
    EXPECT_EQ(accepted_orders(notional, 0.0, {buy("XYZ", 60), buy("XYZ", 60), buy("XYZ", 40)}),
              (Accepted{true, false, true}));
    // A pending sell may not fill, so it makes no room for a buy.
    EXPECT_EQ(accepted_orders(notional, 100.0, {sell("XYZ", 50), buy("XYZ", 10)}),
              (Accepted{true, false}));

    auto gross = frictionless();
    gross.risk.limits.portfolio.max_gross_exposure = 10000.0;
    // Across symbols, in either direction.
    EXPECT_EQ(accepted_orders(gross, 0.0, {buy("XYZ", 60), sell("ABC", 60), sell("ABC", 40)}),
              (Accepted{true, false, true}));
    // Reducing orders neither consume nor create capacity, and always pass.
    EXPECT_EQ(accepted_orders(gross, 100.0, {sell("XYZ", 50), buy("ABC", 1), sell("XYZ", 50)}),
              (Accepted{true, false, true}));

    // Selling the same shares twice opens a short.
    auto shorts = frictionless();
    shorts.risk.limits.portfolio.max_short_exposure = 1000.0;
    EXPECT_EQ(accepted_orders(shorts, 100.0, {sell("XYZ", 100), sell("XYZ", 100), sell("XYZ", 10)}),
              (Accepted{true, false, true}));

    // Cover and reverse as two orders: judged as the resulting +80, not as -100 + 80.
    EXPECT_EQ(accepted_orders(notional, -100.0, {buy("XYZ", 100), buy("XYZ", 80), buy("XYZ", 30)}),
              (Accepted{true, true, false}));
}

TEST(IntegrationTest, PreTradeReducesOrderToRoomLeftByWorkingOrders) {
    auto config = frictionless();
    config.risk.limits.default_position_limits.max_quantity = 100.0;
    BacktestEngine engine(config);
    engine.set_data_feed(january({{2, "XYZ", 100}, {3, "XYZ", 100}}));
    engine.add_strategy(std::make_unique<CalendarStrategy>(CalendarStrategy::Script{
        {{2, "XYZ"}, [](StrategyContext& ctx) {
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 70.0));
             ctx.submit_order(make_market_order("XYZ", OrderSide::Buy, 70.0)); // cut to 30
         }}}));
    auto r = engine.run();
    EXPECT_EQ(r.total_trades, 2);
    EXPECT_DOUBLE_EQ(engine.get_portfolio().position("XYZ")->quantity, 100.0);
}

// Working limit orders in symbols that have never traded are valued at their limit.
TEST(IntegrationTest, WorkingOrdersInUnseenSymbolsAreValuedAtTheirLimit) {
    auto config = frictionless();
    config.risk.limits.portfolio.max_gross_exposure = 10000.0;
    EXPECT_EQ(accepted_orders(config, 0.0,
                              {make_limit_order("NEW1", OrderSide::Buy, 60.0, 100.0),
                               make_limit_order("NEW2", OrderSide::Buy, 60.0, 100.0)}),
              (std::vector<bool>{true, false}));
}

} // namespace
