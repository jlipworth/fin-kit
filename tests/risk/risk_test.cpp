#include "../test_helpers.hpp"

#include <chrono>
#include <cmath>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <optional>
#include <ql/quantlib.hpp>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

import finkit.risk;
import finkit.trading;
import finkit.types;

namespace {

using namespace finkit::risk;
using namespace finkit::trading;
using namespace finkit::types;

using finkit::test::make_timestamp;

namespace ql = QuantLib;

// ============================================================================
// Test-local portfolio implementing finkit::risk::IPortfolio
// ============================================================================

class MockPortfolio : public IPortfolio {
public:
    void set_position(const Position& p) { positions_[p.symbol] = p; }
    void set_nav(double n) { nav_ = n; }
    void set_hwm(double h) { hwm_ = h; }
    void set_cash(Currency c, double v) { cash_[c] = v; }
    void set_base(Currency c) { base_ = c; }
    void set_last_price(const std::string& s, double p) { last_prices_[s] = p; }

    auto positions() const -> const std::map<std::string, Position>& override { return positions_; }
    auto position(const std::string& s) const -> std::optional<Position> override {
        auto it = positions_.find(s);
        return it != positions_.end() ? std::optional{it->second} : std::nullopt;
    }
    auto nav(const IFXRateProvider&) const -> double override { return nav_; }
    auto cash(Currency c) const -> double override {
        auto it = cash_.find(c);
        return it != cash_.end() ? it->second : 0.0;
    }
    auto high_water_mark() const -> double override { return hwm_; }
    auto base_currency() const -> Currency override { return base_; }
    auto last_price(const std::string& s) const -> double override {
        auto it = last_prices_.find(s);
        return it != last_prices_.end() ? it->second : 0.0;
    }

private:
    std::map<std::string, Position> positions_;
    std::map<Currency, double> cash_;
    std::map<std::string, double> last_prices_;
    Currency base_{Currency::USD};
    double nav_{0.0};
    double hwm_{0.0};
};

auto pos(const std::string& s, double qty, double price, Currency c = Currency::USD) -> Position {
    return Position{
        .symbol = s, .quantity = qty, .avg_cost = price, .market_price = price, .currency = c};
}

// ============================================================================
// StaticFXProvider
// ============================================================================

TEST(RiskTest, FXProviderRatesAndConvert) {
    StaticFXProvider fx;
    fx.set_rate(Currency::EUR, Currency::USD, 1.25);
    EXPECT_DOUBLE_EQ(fx.rate(Currency::EUR, Currency::USD), 1.25);
    EXPECT_DOUBLE_EQ(fx.rate(Currency::USD, Currency::EUR), 0.8);
    EXPECT_DOUBLE_EQ(fx.rate(Currency::USD, Currency::USD), 1.0);
    EXPECT_DOUBLE_EQ(fx.rate(Currency::GBP, Currency::JPY), 1.0);
    EXPECT_DOUBLE_EQ(fx.convert(1000.0, Currency::EUR, Currency::USD), 1250.0);
}

// ============================================================================
// Limit / config defaults
// ============================================================================

TEST(RiskTest, LimitDefaults) {
    PositionLimits pl;
    EXPECT_DOUBLE_EQ(pl.max_quantity, 0.0);
    EXPECT_DOUBLE_EQ(pl.max_concentration_pct, 1.0);
    PortfolioLimits pf;
    EXPECT_DOUBLE_EQ(pf.max_gross_exposure, 0.0);
    EXPECT_DOUBLE_EQ(pf.max_leverage, 0.0);
    PnLLimits pn;
    EXPECT_DOUBLE_EQ(pn.max_drawdown_pct, 1.0);
    RiskConfig rc;
    EXPECT_TRUE(rc.check_pre_trade);
}

// ============================================================================
// get_metrics — exposure aggregation & FX conversion
// ============================================================================

TEST(RiskTest, MetricsExposureAndFX) {
    StandardRiskEngine eng;
    StaticFXProvider fx;
    fx.set_rate(Currency::EUR, Currency::USD, 1.2);
    MockPortfolio pf;
    pf.set_position(pos("FOO", 100.0, 10.0, Currency::EUR)); // notional 1000 EUR
    pf.set_position(pos("BAR", -50.0, 20.0, Currency::USD)); // notional 1000 USD (short)
    pf.set_nav(2200.0);
    pf.set_hwm(2750.0);
    auto m = eng.get_metrics(pf, fx);
    EXPECT_DOUBLE_EQ(m.gross_exposure, 2200.0);
    EXPECT_DOUBLE_EQ(m.long_exposure, 1200.0);
    EXPECT_DOUBLE_EQ(m.short_exposure, 1000.0);
    EXPECT_DOUBLE_EQ(m.net_exposure, 200.0);
    EXPECT_DOUBLE_EQ(m.leverage, 1.0);
    EXPECT_DOUBLE_EQ(m.drawdown_pct, 0.2);
}

// ============================================================================
// Pre-trade: per-symbol position limits (max_quantity)
// ============================================================================

TEST(RiskTest, PreTradeMaxQtyAllowAtLimit) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 100.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 100.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow);
}

TEST(RiskTest, PreTradeMaxQtyReduceFresh) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 100.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 150.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reduce);
    ASSERT_TRUE(r.adjusted_quantity.has_value());
    EXPECT_DOUBLE_EQ(*r.adjusted_quantity, 100.0);
    ASSERT_FALSE(r.violated_limits.empty());
    EXPECT_EQ(r.violated_limits[0], "position.max_quantity");
}

TEST(RiskTest, PreTradeMaxQtyRejectAtCap) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 100.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 100.0, 10.0));
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 50.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    EXPECT_EQ(r.reason, "Exceeds max quantity limit");
}

TEST(RiskTest, PreTradePerSymbolOverride) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 1000.0;
    cfg.limits.position_limits["AAPL"].max_quantity = 10.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    EXPECT_EQ(eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 20.0), pf, fx).decision,
              RiskDecision::Reduce);
    EXPECT_EQ(eng.check_pre_trade(make_market_order("MSFT", OrderSide::Buy, 20.0), pf, fx).decision,
              RiskDecision::Allow);
}

// ============================================================================
// Pre-trade: concentration limit (max_concentration_pct)
// ============================================================================

TEST(RiskTest, PreTradeConcentrationAllow) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 0.0;
    cfg.limits.default_position_limits.max_concentration_pct = 0.7;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 50.0, 100.0));
    pf.set_nav(10000.0);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 10.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow); // 60*100/10000 = 0.6 <= 0.7
}

TEST(RiskTest, PreTradeConcentrationReject) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 0.0;
    cfg.limits.default_position_limits.max_concentration_pct = 0.7;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 50.0, 100.0));
    pf.set_nav(10000.0);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 30.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject); // 80*100/10000 = 0.8 > 0.7
    EXPECT_EQ(r.reason, "Exceeds concentration limit");
    ASSERT_FALSE(r.violated_limits.empty());
    EXPECT_EQ(r.violated_limits[0], "position.max_concentration");
}

// ============================================================================
// Pre-trade: portfolio gross exposure (reject-only)
// ============================================================================

TEST(RiskTest, PreTradeGrossReject) {
    RiskConfig cfg;
    cfg.limits.portfolio.max_gross_exposure = 6000.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 100.0, 50.0)); // gross 5000
    pf.set_nav(10000.0);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 30.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject); // new gross 6500 > 6000
    ASSERT_FALSE(r.violated_limits.empty());
    EXPECT_EQ(r.violated_limits[0], "portfolio.max_gross_exposure");
}

TEST(RiskTest, PreTradeGrossAllow) {
    RiskConfig cfg;
    cfg.limits.portfolio.max_gross_exposure = 7000.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 100.0, 50.0));
    pf.set_nav(10000.0);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 30.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow); // 6500 < 7000
}

// ============================================================================
// Pre-trade: leverage (reject-only)
// ============================================================================

TEST(RiskTest, PreTradeLeverageReject) {
    RiskConfig cfg;
    cfg.limits.portfolio.max_gross_exposure = 0.0;
    cfg.limits.portfolio.max_leverage = 0.9;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 100.0, 50.0)); // gross 5000
    pf.set_nav(10000.0);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 100.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject); // new_leverage 1.0 > 0.9
    ASSERT_FALSE(r.violated_limits.empty());
    EXPECT_EQ(r.violated_limits[0], "portfolio.max_leverage");
}

TEST(RiskTest, PreTradeLeverageAllow) {
    RiskConfig cfg;
    cfg.limits.portfolio.max_gross_exposure = 0.0;
    cfg.limits.portfolio.max_leverage = 1.5;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 100.0, 50.0));
    pf.set_nav(10000.0);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 100.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow); // 1.0 < 1.5
}

// ============================================================================
// Pre-trade: per-position notional and directional exposure limits
// ============================================================================

TEST(RiskTest, PreTradeMaxNotionalEnforced) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_notional = 10000.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_last_price("AAPL", 100.0);
    EXPECT_EQ(
        eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 100.0), pf, fx).decision,
        RiskDecision::Allow);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 101.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    ASSERT_EQ(r.violated_limits.size(), 1u);
    EXPECT_EQ(r.violated_limits[0], "position.max_notional");
    // Neither a market order nor a sell limit (a floor, not an estimate) can be
    // valued in a symbol with no observed price; a buy limit caps what is paid.
    auto decide = [&](const Order& order) {
        return eng.check_pre_trade(order, pf, fx).decision;
    };
    EXPECT_EQ(decide(make_market_order("UNSEEN", OrderSide::Buy, 1.0)), RiskDecision::Reject);
    EXPECT_EQ(decide(make_limit_order("UNSEEN", OrderSide::Sell, 1.0, 0.01)), RiskDecision::Reject);
    EXPECT_EQ(decide(make_limit_order("UNSEEN", OrderSide::Buy, 100.0, 100.0)),
              RiskDecision::Allow);
    // Without a notional limit there is nothing to value it for.
    StandardRiskEngine unlimited;
    EXPECT_EQ(unlimited.check_pre_trade(make_market_order("UNSEEN", OrderSide::Buy, 1e6), pf, fx)
                  .decision,
              RiskDecision::Allow);
}

TEST(RiskTest, PreTradeDirectionalExposureLimits) {
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(100000.0);
    pf.set_position(pos("LNG", 100.0, 100.0)); // +10000
    pf.set_position(pos("SHT", -80.0, 100.0)); // -8000
    pf.set_last_price("NEW", 100.0);
    auto violation = [&](const PortfolioLimits& limits, const Order& order) -> std::string {
        RiskConfig cfg;
        cfg.limits.portfolio = limits;
        StandardRiskEngine eng(cfg);
        auto r = eng.check_pre_trade(order, pf, fx);
        return r.decision == RiskDecision::Allow ? "" : r.violated_limits.at(0);
    };
    const auto buy = make_market_order("NEW", OrderSide::Buy, 30.0);
    const auto sell = make_market_order("NEW", OrderSide::Sell, 30.0);

    // Net is +2000: buying 3000 worsens it to 5000, selling 3000 improves it.
    EXPECT_EQ(violation({.max_net_exposure = 4000.0}, buy), "portfolio.max_net_exposure");
    EXPECT_EQ(violation({.max_net_exposure = 4000.0}, sell), "");
    EXPECT_EQ(violation({.max_long_exposure = 12000.0}, buy), "portfolio.max_long_exposure");
    EXPECT_EQ(violation({.max_long_exposure = 12000.0}, sell), "");
    EXPECT_EQ(violation({.max_short_exposure = 10000.0}, sell), "portfolio.max_short_exposure");
    EXPECT_EQ(violation({.max_short_exposure = 10000.0}, buy), "");
    // Flipping +100 to -50 shrinks gross but opens new short exposure.
    EXPECT_EQ(violation({.max_short_exposure = 10000.0},
                        make_market_order("LNG", OrderSide::Sell, 150.0)),
              "portfolio.max_short_exposure");
    // Closing a long is de-risking even though it widens the net short.
    EXPECT_EQ(
        violation({.max_net_exposure = 1000.0}, make_market_order("LNG", OrderSide::Sell, 100.0)),
        "");
}

TEST(RiskTest, DailyLossLimitBlocksNewRiskUntilNextDay) {
    RiskConfig cfg;
    cfg.limits.pnl.max_daily_loss_pct = 0.02;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 100.0, 50.0));
    pf.set_hwm(100000.0);
    const auto buy = make_market_order("AAPL", OrderSide::Buy, 1.0);
    const auto sell = make_market_order("AAPL", OrderSide::Sell, 1.0);

    pf.set_nav(100000.0);
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 3, 14)).empty());
    pf.set_nav(98500.0); // -1.5%
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 3, 15)).empty());
    EXPECT_EQ(eng.check_pre_trade(buy, pf, fx).decision, RiskDecision::Allow);
    EXPECT_NEAR(eng.get_metrics(pf, fx).daily_pnl_pct, -0.015, 1e-12);

    pf.set_nav(97000.0); // -3%
    auto actions = eng.monitor(pf, fx, make_timestamp(2024, 6, 3, 16));
    ASSERT_EQ(actions.size(), 1u);
    EXPECT_EQ(actions[0].action, RiskActionEvent::Action::Alert);
    EXPECT_EQ(actions[0].limit_name, "max_daily_loss");
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 3, 17)).empty()); // once per day

    // Latched for the day, even if NAV recovers; reducing orders still pass.
    pf.set_nav(99500.0);
    auto r = eng.check_pre_trade(buy, pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    EXPECT_EQ(r.violated_limits.at(0), "pnl.max_daily_loss_pct");
    EXPECT_EQ(eng.check_pre_trade(sell, pf, fx).decision, RiskDecision::Allow);

    // An announced day opens trading before the first monitor() of that day.
    eng.begin_trading_day(99500.0, make_timestamp(2024, 6, 4));
    EXPECT_EQ(eng.check_pre_trade(buy, pf, fx).decision, RiskDecision::Allow);
}

// ============================================================================
// Reduce must not short-circuit later checks
// ============================================================================

TEST(RiskTest, ReducedOrderIsStillCheckedAgainstLaterLimits) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 100.0;
    cfg.limits.portfolio.max_gross_exposure = 3000.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(10000.0);
    pf.set_last_price("AAPL", 50.0);
    // Reduced to 100 shares = 5000, still over the 3000 gross limit.
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 500.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    EXPECT_EQ(r.reason, "Exceeds max gross exposure");
    EXPECT_FALSE(r.adjusted_quantity.has_value());
}

TEST(RiskTest, ExposureChecksSeeReducedQuantity) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 100.0;
    cfg.limits.default_position_limits.max_concentration_pct = 0.6;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(10000.0);
    pf.set_position(pos("AAPL", 20.0, 50.0));
    // The full order would reach 260% of NAV; the 100 shares allowed are 50%.
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 500.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reduce);
    EXPECT_DOUBLE_EQ(r.adjusted_quantity.value_or(0.0), 80.0);
}

// ============================================================================
// De-risking orders on positions already over a limit
// ============================================================================

TEST(RiskTest, OverLimitPositionCanBeReducedButNotFlipped) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 100.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 200.0, 10.0));
    // Previously "reduced" UP to 300, flipping the book to -100.
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, 50.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow);
    EXPECT_FALSE(r.adjusted_quantity.has_value());
    // A genuine flip is capped at the limit on the other side (-100).
    r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, 350.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reduce);
    EXPECT_DOUBLE_EQ(r.adjusted_quantity.value_or(0.0), 300.0);
    EXPECT_EQ(eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 1.0), pf, fx).decision,
              RiskDecision::Reject);
}

TEST(RiskTest, ExposureLimitsNeverBlockDeRisking) {
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(10000.0);
    pf.set_position(pos("AAPL", 200.0, 100.0)); // 20000 = 200% of NAV
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_notional = 5000.0;
    cfg.limits.default_position_limits.max_concentration_pct = 0.5;
    cfg.limits.portfolio = {.max_gross_exposure = 5000.0,
                            .max_net_exposure = 5000.0,
                            .max_leverage = 0.5,
                            .max_long_exposure = 5000.0};
    cfg.limits.concentration.default_max_sector_pct = 0.5;
    StandardRiskEngine eng(cfg);
    // Still over every limit afterwards, but strictly better than before.
    EXPECT_EQ(
        eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, 50.0), pf, fx).decision,
        RiskDecision::Allow);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 1.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    EXPECT_EQ(r.violated_limits.size(), 7u); // every configured limit is reported
}

// ============================================================================
// First order in a symbol: priced from the last observed market price
// ============================================================================

TEST(RiskTest, NewSymbolOrdersAreValuedAtLastPrice) {
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(10000.0);
    pf.set_last_price("NEW", 100.0);
    auto decide = [&](const RiskLimits& limits, const Order& order) {
        RiskConfig cfg;
        cfg.limits = limits;
        StandardRiskEngine eng(cfg);
        return eng.check_pre_trade(order, pf, fx).decision;
    };
    const auto market = make_market_order("NEW", OrderSide::Buy, 60.0); // 60% of NAV
    RiskLimits gross;
    gross.portfolio.max_gross_exposure = 5000.0;
    EXPECT_EQ(decide(gross, market), RiskDecision::Reject);
    RiskLimits concentration;
    concentration.default_position_limits.max_concentration_pct = 0.5;
    EXPECT_EQ(decide(concentration, market), RiskDecision::Reject);
    RiskLimits sector;
    sector.concentration.default_max_sector_pct = 0.5;
    EXPECT_EQ(decide(sector, market), RiskDecision::Reject);
    // A limit order in a never-observed symbol is valued at its limit.
    EXPECT_EQ(decide(sector, make_limit_order("UNSEEN", OrderSide::Buy, 60.0, 100.0)),
              RiskDecision::Reject);
}

// ============================================================================
// Non-USD portfolio base currency
// ============================================================================

TEST(RiskTest, ExposuresAreMeasuredInPortfolioBaseCurrency) {
    StaticFXProvider fx;
    fx.set_rate(Currency::EUR, Currency::USD, 1.25);
    MockPortfolio pf;
    pf.set_base(Currency::EUR);
    pf.set_nav(10000.0);                                      // EUR
    pf.set_position(pos("USCO", 50.0, 100.0));                // 5000 USD = 4000 EUR
    pf.set_position(pos("EUCO", 10.0, 100.0, Currency::EUR)); // 1000 EUR

    RiskConfig cfg;
    cfg.limits.default_position_limits.max_concentration_pct = 0.45;
    StandardRiskEngine eng(cfg);
    EXPECT_DOUBLE_EQ(eng.get_metrics(pf, fx).gross_exposure, 5000.0);
    // 55 x 100 USD = 4400 EUR = 44%; measured in USD it would be 55%.
    EXPECT_EQ(eng.check_pre_trade(make_market_order("USCO", OrderSide::Buy, 5.0), pf, fx).decision,
              RiskDecision::Allow);
    EXPECT_EQ(eng.check_pre_trade(make_market_order("USCO", OrderSide::Buy, 10.0), pf, fx).decision,
              RiskDecision::Reject);

    cfg.limits.portfolio.max_gross_exposure = 5100.0;
    StandardRiskEngine gross_eng(cfg);
    EXPECT_EQ(
        gross_eng.check_pre_trade(make_market_order("USCO", OrderSide::Buy, 1.0), pf, fx).decision,
        RiskDecision::Allow); // 5080 EUR
    EXPECT_EQ(
        gross_eng.check_pre_trade(make_market_order("USCO", OrderSide::Buy, 2.0), pf, fx).decision,
        RiskDecision::Reject); // 5160 EUR
}

// ============================================================================
// Forced-liquidation privilege and re-arm
// ============================================================================

TEST(RiskTest, LiquidationBypassCannotBeForged) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    cfg.limits.default_position_limits.max_quantity = 100.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(100000.0);
    pf.set_position(pos("AAPL", 100.0, 50.0));

    // Neither the metadata tag nor the typed flag lifts limits in normal trading.
    auto forged = make_market_order("AAPL", OrderSide::Buy, 500.0);
    forged.metadata["source"] = "risk_liquidation";
    EXPECT_EQ(eng.check_pre_trade(forged, pf, fx).decision, RiskDecision::Reject);
    forged.is_risk_liquidation = true;
    EXPECT_EQ(eng.check_pre_trade(forged, pf, fx).decision, RiskDecision::Reject);

    // During a liquidation the metadata tag does not open the symbol lock.
    pf.set_nav(85000.0);
    auto actions = eng.monitor(pf, fx, make_timestamp(2024, 6, 1));
    ASSERT_EQ(actions.size(), 1u);
    auto tagged = make_market_order("AAPL", OrderSide::Sell, 10.0);
    tagged.metadata["source"] = "risk_liquidation";
    EXPECT_EQ(eng.check_pre_trade(tagged, pf, fx).decision, RiskDecision::Reject);
    ASSERT_EQ(actions[0].generated_orders.size(), 1u);
    EXPECT_TRUE(actions[0].generated_orders[0].is_risk_liquidation);
    EXPECT_EQ(actions[0].generated_orders[0].tif, TimeInForce::GTC); // must not expire
}

TEST(RiskTest, DrawdownIsMeasuredFromReArmNavAfterLiquidation) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0);
    pf.set_position(pos("AAPL", 100.0, 50.0));
    ASSERT_EQ(eng.monitor(pf, fx, make_timestamp(2024, 6, 1)).size(), 1u);
    pf.set_position(pos("AAPL", 0.0, 50.0));
    eng.reset_liquidation();

    // The all-time high still implies 15%, but the limit restarts at 85000.
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 2)).empty());
    pf.set_position(pos("AAPL", 100.0, 50.0));
    pf.set_nav(90000.0); // reference follows new highs
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 3)).empty());
    pf.set_nav(82000.0); // 8.9% below 90000
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 4)).empty());
    pf.set_nav(80000.0); // 11.1%
    EXPECT_EQ(eng.monitor(pf, fx, make_timestamp(2024, 6, 5)).size(), 1u);

    // reset() forgets the rebased reference; the portfolio high applies again.
    eng.reset();
    pf.set_nav(89000.0);
    EXPECT_EQ(eng.monitor(pf, fx, make_timestamp(2024, 6, 6)).size(), 1u);
}

TEST(RiskTest, InsolventAfterLiquidationHaltsTrading) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(-5000.0);
    pf.set_position(pos("AAPL", -100.0, 50.0));
    ASSERT_EQ(eng.monitor(pf, fx, make_timestamp(2024, 6, 1)).size(), 1u);
    pf.set_position(pos("AAPL", 0.0, 50.0));
    eng.reset_liquidation();
    auto actions = eng.monitor(pf, fx, make_timestamp(2024, 6, 2));
    ASSERT_EQ(actions.size(), 1u);
    EXPECT_EQ(actions[0].action, RiskActionEvent::Action::Halt);
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 3)).empty());
    EXPECT_EQ(eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 1.0), pf, fx).decision,
              RiskDecision::Reject);
}

// ============================================================================
// check_post_trade is a no-op stub
// ============================================================================

TEST(RiskTest, PostTradeAlwaysAllow) {
    StandardRiskEngine eng;
    StaticFXProvider fx;
    MockPortfolio pf;
    Fill f{.order_id = OrderId{1},
           .symbol = "AAPL",
           .side = OrderSide::Buy,
           .quantity = 1e9,
           .price = 1e9};
    EXPECT_EQ(eng.check_post_trade(f, pf, fx).decision, RiskDecision::Allow);
}

// ============================================================================
// monitor — drawdown auto-liquidation
// ============================================================================

TEST(RiskTest, MonitorTriggersLiquidation) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0); // drawdown 0.15 > 0.10
    pf.set_position(pos("AAPL", 100.0, 50.0));
    pf.set_position(pos("MSFT", -40.0, 25.0));
    auto actions = eng.monitor(pf, fx, make_timestamp(2024, 6, 1));
    ASSERT_EQ(actions.size(), 1u);
    const auto& a = actions[0];
    EXPECT_EQ(a.action, RiskActionEvent::Action::Liquidate);
    EXPECT_EQ(a.limit_name, "max_drawdown");
    EXPECT_EQ(a.affected_symbols.size(), 2u);
    ASSERT_EQ(a.generated_orders.size(), 2u);
    EXPECT_EQ(a.generated_orders[0].symbol, "AAPL");
    EXPECT_EQ(a.generated_orders[0].side, OrderSide::Sell);
    EXPECT_DOUBLE_EQ(a.generated_orders[0].quantity, 100.0);
    EXPECT_EQ(a.generated_orders[0].metadata.at("source"), "risk_liquidation");
    EXPECT_EQ(a.generated_orders[1].symbol, "MSFT");
    EXPECT_EQ(a.generated_orders[1].side, OrderSide::Buy);
    EXPECT_DOUBLE_EQ(a.generated_orders[1].quantity, 40.0);
    EXPECT_EQ(eng.get_state(), PortfolioState::Liquidating);
    EXPECT_TRUE(eng.is_symbol_locked("AAPL"));
    EXPECT_TRUE(eng.is_symbol_locked("MSFT"));
}

TEST(RiskTest, MonitorNoTriggerBelowLimit) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.20;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0); // drawdown 0.15 < 0.20
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 1)).empty());
    EXPECT_EQ(eng.get_state(), PortfolioState::Normal);
}

TEST(RiskTest, MonitorNoTriggerZeroNav) {
    StandardRiskEngine eng(RiskConfig{});
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(0.0);
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 1)).empty());
}

// ============================================================================
// Liquidation-mode gating in check_pre_trade + reset_liquidation
// ============================================================================

TEST(RiskTest, PreTradeLiquidationGating) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0);
    pf.set_position(pos("AAPL", 100.0, 50.0));
    pf.set_position(pos("MSFT", -40.0, 25.0));
    (void)eng.monitor(pf, fx, make_timestamp(2024, 6, 1)); // trigger liquidation

    // (a) Increasing order on a position in liquidation -> Reject (conflicts_with_liquidation).
    // AAPL is locked, but the liquidation-mode gate is checked first for a non-reducing order.
    auto inc = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 10.0), pf, fx);
    EXPECT_EQ(inc.decision, RiskDecision::Reject);
    EXPECT_TRUE(inc.conflicts_with_liquidation);
    EXPECT_EQ(inc.reason, "Portfolio in liquidation mode - only reducing orders allowed");

    // (b) Reducing order on a LOCKED symbol -> passes liquidation gate but rejected by symbol lock.
    auto red = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, 10.0), pf, fx);
    EXPECT_EQ(red.decision, RiskDecision::Reject);
    EXPECT_TRUE(red.conflicts_with_liquidation);
    EXPECT_EQ(red.reason, "Symbol AAPL is locked for liquidation");
}

// The engine's own liquidation orders (Order::is_risk_liquidation)
// must pass the symbol lock, or forced liquidation deadlocks on its own lock
// and can never execute.
TEST(RiskTest, LiquidationOrdersPassSymbolLock) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0);
    pf.set_position(pos("AAPL", 100.0, 50.0));
    auto actions = eng.monitor(pf, fx, make_timestamp(2024, 6, 1));
    ASSERT_EQ(actions.size(), 1u);
    ASSERT_EQ(actions[0].generated_orders.size(), 1u);
    ASSERT_TRUE(eng.is_symbol_locked("AAPL"));

    // The generated liquidation order itself must be allowed through.
    auto r = eng.check_pre_trade(actions[0].generated_orders[0], pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow);
}

// monitor() must latch: one Liquidate event per breach, not one per call
// (repeat firings would emit duplicate liquidation orders every bar).
TEST(RiskTest, MonitorLatchesWhileLiquidating) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0);
    pf.set_position(pos("AAPL", 100.0, 50.0));
    EXPECT_EQ(eng.monitor(pf, fx, make_timestamp(2024, 6, 1)).size(), 1u);
    // Drawdown unchanged on the next call: still Liquidating, no new event.
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 2)).empty());
    EXPECT_EQ(eng.get_state(), PortfolioState::Liquidating);
}

// A wiped-out/negative NAV is a >= 100% drawdown and must trigger liquidation
// (the old nav <= 0 early-return disabled it exactly when it mattered most).
TEST(RiskTest, MonitorTriggersOnNegativeNav) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.20;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(1000000.0);
    pf.set_nav(-50000.0); // drawdown 105% > 20%
    pf.set_position(pos("AAPL", 100.0, 50.0));
    auto actions = eng.monitor(pf, fx, make_timestamp(2024, 6, 1));
    ASSERT_EQ(actions.size(), 1u);
    EXPECT_EQ(actions[0].action, RiskActionEvent::Action::Liquidate);
    EXPECT_EQ(eng.get_state(), PortfolioState::Liquidating);
}

// In liquidation mode, "reducing" is capped by the open quantity: an
// opposite-side order LARGER than the position flips the book, it does not
// reduce it.
TEST(RiskTest, LiquidatingRejectsPositionFlippingOrder) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0);
    pf.set_position(pos("AAPL", 100.0, 50.0));
    (void)eng.monitor(pf, fx, make_timestamp(2024, 6, 1)); // trigger

    // MSFT gets a small short AFTER the trigger (so it is not locked).
    pf.set_position(pos("MSFT", -10.0, 25.0));
    // Buy 1000 vs short 10: crosses to +990 long -> not reducing -> Reject.
    auto flip = eng.check_pre_trade(make_market_order("MSFT", OrderSide::Buy, 1000.0), pf, fx);
    EXPECT_EQ(flip.decision, RiskDecision::Reject);
    EXPECT_TRUE(flip.conflicts_with_liquidation);
    // Buy 10 exactly covers the short: genuinely reducing -> Allow.
    auto cover = eng.check_pre_trade(make_market_order("MSFT", OrderSide::Buy, 10.0), pf, fx);
    EXPECT_EQ(cover.decision, RiskDecision::Allow);
}

// reset_liquidation is reachable through the IRiskEngine interface (callers
// hold unique_ptr<IRiskEngine>; previously the method existed only on the
// concrete class, so locks leaked for the rest of the run).
TEST(RiskTest, ResetLiquidationReachableViaInterface) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0);
    pf.set_position(pos("AAPL", 100.0, 50.0));
    (void)eng.monitor(pf, fx, make_timestamp(2024, 6, 1));

    IRiskEngine& iface = eng;
    iface.reset_liquidation();
    EXPECT_EQ(eng.get_state(), PortfolioState::Normal);
    EXPECT_FALSE(eng.is_symbol_locked("AAPL"));
}

// ============================================================================
// Pre-trade: portfolio limits — FX conversion, signed exposure delta,
// limit-price fallback (regressions)
// ============================================================================

// Order notional must be FX-converted before mixing into the USD gross
// aggregate (an EUR notional was previously added as if it were USD).
TEST(RiskTest, PortfolioGrossFXConvertsOrderNotional) {
    RiskConfig cfg;
    cfg.limits.portfolio.max_gross_exposure = 1000000.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    fx.set_rate(Currency::EUR, Currency::USD, 1.10);
    MockPortfolio pf;
    pf.set_nav(2000000.0);
    pf.set_position(pos("EFOO", 8000.0, 100.0, Currency::EUR)); // gross 880k USD

    // Buy 1000: delta 100k EUR = 110k USD -> 990k <= 1M -> Allow.
    EXPECT_EQ(
        eng.check_pre_trade(make_market_order("EFOO", OrderSide::Buy, 1000.0), pf, fx).decision,
        RiskDecision::Allow);
    // Buy 1200: delta 120k EUR = 132k USD -> 1012k > 1M -> Reject.
    // (Unconverted, 880k + 120k = 1000k would have slipped through.)
    auto r = eng.check_pre_trade(make_market_order("EFOO", OrderSide::Buy, 1200.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    ASSERT_FALSE(r.violated_limits.empty());
    EXPECT_EQ(r.violated_limits[0], "portfolio.max_gross_exposure");
}

// A sell that reduces a long book LOWERS gross exposure; it must not be
// rejected by the gross/leverage projection (previously order notional was
// added regardless of side, blocking pure de-risking).
TEST(RiskTest, PortfolioGrossSellReducesExposure) {
    RiskConfig cfg;
    cfg.limits.portfolio.max_gross_exposure = 2000.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(10000.0);
    pf.set_position(pos("AAPL", 30.0, 50.0)); // gross 1500
    // Sell 20: gross 1500 -> 500. Old code projected 1500 + 1000 = 2500 -> Reject.
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, 20.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow);
}

// The first order in a symbol has no position mark; the order's limit price
// is the fallback so notional-based checks are not silently bypassed.
TEST(RiskTest, PortfolioGrossUsesLimitPriceFallback) {
    RiskConfig cfg;
    cfg.limits.portfolio.max_gross_exposure = 1000.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(10000.0);
    // No position: limit 50 x 100 = 5000 > 1000 -> Reject (was Allow: price 0).
    auto r = eng.check_pre_trade(make_limit_order("NEW", OrderSide::Buy, 100.0, 50.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    ASSERT_FALSE(r.violated_limits.empty());
    EXPECT_EQ(r.violated_limits[0], "portfolio.max_gross_exposure");
}

// Per-symbol concentration must FX-convert the position notional before
// dividing by the USD NAV.
TEST(RiskTest, ConcentrationPositionLimitFXConverted) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_concentration_pct = 0.25;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    fx.set_rate(Currency::GBP, Currency::USD, 1.27);
    MockPortfolio pf;
    pf.set_nav(1000000.0);
    pf.set_position(pos("GFOO", 1000.0, 100.0, Currency::GBP));
    // New qty 2000 x GBP100 = 200k GBP = 254k USD = 25.4% > 25% -> Reject.
    // (Unconverted: 200k/1M = 20% would have been allowed.)
    auto r = eng.check_pre_trade(make_market_order("GFOO", OrderSide::Buy, 1000.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    EXPECT_EQ(r.reason, "Exceeds concentration limit");
}

// max_quantity Reduce headroom is signed: a buy against a short may cross up
// to (max_quantity - current_qty), not (max_quantity - |current_qty|).
TEST(RiskTest, PreTradeMaxQtySignedHeadroomOnCrossing) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 100.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", -50.0, 10.0));
    // Buy 200 -> new qty +150 violates; correct allowance is 150 (final +100).
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 200.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reduce);
    ASSERT_TRUE(r.adjusted_quantity.has_value());
    EXPECT_DOUBLE_EQ(*r.adjusted_quantity, 150.0); // old (wrong) value: 50
}

// ============================================================================
// Pre-trade: liquidity limits (ADV-based sizing)
// ============================================================================

// adv 1,000,000; order cap = 1% ADV = 10000; position cap = 5% ADV = 50000.
auto liquidity_config() -> RiskConfig {
    RiskConfig cfg;
    cfg.limits.liquidity.max_adv_pct = 0.05;
    cfg.limits.liquidity.max_order_adv_pct = 0.01;
    cfg.instrument_info["AAPL"] = InstrumentRiskInfo{.asset_class = AssetClass::Equity,
                                                     .currency = Currency::USD,
                                                     .sector = "Tech",
                                                     .adv = 1'000'000.0};
    return cfg;
}

TEST(RiskTest, LiquidityOrderSizeCap) {
    StandardRiskEngine eng(liquidity_config());
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(1e9);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 20000.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reduce);
    ASSERT_TRUE(r.adjusted_quantity.has_value());
    EXPECT_DOUBLE_EQ(*r.adjusted_quantity, 10000.0);
    ASSERT_EQ(r.violated_limits.size(), 1u);
    EXPECT_EQ(r.violated_limits[0], "liquidity.max_order_adv_pct");
}

TEST(RiskTest, LiquidityPositionCapBinds) {
    StandardRiskEngine eng(liquidity_config());
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(1e9);
    pf.set_position(pos("AAPL", 45000.0, 100.0));
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 20000.0), pf, fx);
    // Both caps violated; allowed = min(order cap 10000, headroom 50000-45000) = 5000.
    EXPECT_EQ(r.decision, RiskDecision::Reduce);
    ASSERT_TRUE(r.adjusted_quantity.has_value());
    EXPECT_DOUBLE_EQ(*r.adjusted_quantity, 5000.0);
    ASSERT_EQ(r.violated_limits.size(), 2u);
    EXPECT_EQ(r.violated_limits[0], "liquidity.max_order_adv_pct");
    EXPECT_EQ(r.violated_limits[1], "liquidity.max_adv_pct");
}

TEST(RiskTest, LiquidityPositionCapExhausted) {
    auto cfg = liquidity_config();
    cfg.limits.liquidity.max_order_adv_pct = 0.0; // order cap disabled
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(1e9);
    pf.set_position(pos("AAPL", 50000.0, 100.0)); // exactly at the position cap
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 1000.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject); // headroom 0
    EXPECT_EQ(r.reason, "Exceeds liquidity (ADV) limits");
    ASSERT_EQ(r.violated_limits.size(), 1u);
    EXPECT_EQ(r.violated_limits[0], "liquidity.max_adv_pct");
}

// ADV headroom is signed: covering a short does not consume long capacity.
TEST(RiskTest, LiquidityPositionCapSignedHeadroomOnCrossing) {
    auto cfg = liquidity_config();
    cfg.limits.liquidity.max_order_adv_pct = 0.0; // order cap disabled
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(1e9);
    pf.set_position(pos("AAPL", -45000.0, 100.0));
    // -45000 + 120000 = 75000 > 50000: may buy 95000 (old, wrong value: 5000).
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 120000.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reduce);
    EXPECT_DOUBLE_EQ(r.adjusted_quantity.value_or(0.0), 95000.0);
    pf.set_position(pos("AAPL", 45000.0, 100.0));
    r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, 120000.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reduce);
    EXPECT_DOUBLE_EQ(r.adjusted_quantity.value_or(0.0), 95000.0);
}

TEST(RiskTest, LiquidityUnknownAdvAllows) {
    StandardRiskEngine eng(liquidity_config());
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(1e9);
    // No instrument_info entry for MSFT -> adv unknown -> not enforced.
    auto r = eng.check_pre_trade(make_market_order("MSFT", OrderSide::Buy, 500000.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow);
}

TEST(RiskTest, LiquidityReducingOrderSkipsPositionCap) {
    StandardRiskEngine eng(liquidity_config());
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(1e9);
    pf.set_position(pos("AAPL", 60000.0, 100.0)); // already over the position cap
    // Reducing order (|new| < |current|); 5000 <= order cap 10000 -> Allow.
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, 5000.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow);
}

// ============================================================================
// Pre-trade: concentration limits (sector / currency gross exposure)
// ============================================================================

// nav 100000; AAPL 30000 (Tech), MSFT 20000 (Tech), XOM 10000 (Energy), all USD.
auto concentration_fixture(RiskConfig& cfg, MockPortfolio& pf) -> void {
    pf.set_nav(100000.0);
    pf.set_position(pos("AAPL", 200.0, 150.0));
    pf.set_position(pos("MSFT", 200.0, 100.0));
    pf.set_position(pos("XOM", 100.0, 100.0));
    cfg.instrument_info["AAPL"] = InstrumentRiskInfo{.sector = "Tech"};
    cfg.instrument_info["MSFT"] = InstrumentRiskInfo{.sector = "Tech"};
    cfg.instrument_info["XOM"] = InstrumentRiskInfo{.sector = "Energy"};
}

TEST(RiskTest, ConcentrationSectorReject) {
    RiskConfig cfg;
    MockPortfolio pf;
    concentration_fixture(cfg, pf);
    cfg.limits.concentration.max_sector_pct["Tech"] = 0.55;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    // New MSFT = 300 * 100 = 30000; Tech gross = 30000 + 30000 = 60000 -> 0.60 > 0.55.
    auto r = eng.check_pre_trade(make_market_order("MSFT", OrderSide::Buy, 100.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    EXPECT_EQ(r.reason, "Exceeds sector concentration limit");
    ASSERT_EQ(r.violated_limits.size(), 1u);
    EXPECT_EQ(r.violated_limits[0], "concentration.sector.Tech");
}

TEST(RiskTest, ConcentrationSectorAllow) {
    RiskConfig cfg;
    MockPortfolio pf;
    concentration_fixture(cfg, pf);
    cfg.limits.concentration.max_sector_pct["Tech"] = 0.55;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    // New MSFT = 240 * 100 = 24000; Tech gross = 54000 -> 0.54 <= 0.55.
    auto r = eng.check_pre_trade(make_market_order("MSFT", OrderSide::Buy, 40.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow);
}

TEST(RiskTest, ConcentrationCurrencyReject) {
    RiskConfig cfg;
    MockPortfolio pf;
    concentration_fixture(cfg, pf);
    pf.set_position(pos("BUND", 50.0, 100.0, Currency::EUR));
    cfg.instrument_info["BUND"] = InstrumentRiskInfo{
        .asset_class = AssetClass::Bond, .currency = Currency::EUR, .sector = "Govt"};
    cfg.limits.concentration.max_currency_pct[Currency::EUR] = 0.05;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    fx.set_rate(Currency::EUR, Currency::USD, 1.10);
    // New BUND = 60 * 100 = 6000 EUR = 6600 USD -> 0.066 > 0.05.
    auto r = eng.check_pre_trade(make_market_order("BUND", OrderSide::Buy, 10.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Reject);
    EXPECT_EQ(r.reason, "Exceeds currency concentration limit");
    ASSERT_EQ(r.violated_limits.size(), 1u);
    EXPECT_EQ(r.violated_limits[0], "concentration.currency.EUR");
}

TEST(RiskTest, ConcentrationReducingOrderAllowed) {
    RiskConfig cfg;
    MockPortfolio pf;
    concentration_fixture(cfg, pf);
    pf.set_position(pos("MSFT", 300.0, 100.0)); // Tech gross now 60000 = 0.60 of nav
    cfg.limits.concentration.max_sector_pct["Tech"] = 0.55;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    // Already over the limit, but a reducing order must never be blocked.
    auto r = eng.check_pre_trade(make_market_order("MSFT", OrderSide::Sell, 50.0), pf, fx);
    EXPECT_EQ(r.decision, RiskDecision::Allow);
}

// ============================================================================
// Several sizing limits bind: the tightest wins, all are reported in order
// ============================================================================

TEST(RiskTest, PreTradeReducesToTightestSizingLimit) {
    RiskConfig cfg;
    cfg.limits.default_position_limits.max_quantity = 100.0;
    cfg.limits.liquidity.max_order_adv_pct = 0.05; // order cap = 50 with adv 1000
    cfg.instrument_info["AAPL"] = InstrumentRiskInfo{.adv = 1000.0};
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(1e9);
    auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 500.0), pf, fx);
    // The quantity limit alone allows 100, the ADV order cap only 50.
    EXPECT_EQ(r.decision, RiskDecision::Reduce);
    ASSERT_TRUE(r.adjusted_quantity.has_value());
    EXPECT_DOUBLE_EQ(*r.adjusted_quantity, 50.0);
    ASSERT_EQ(r.violated_limits.size(), 2u);
    EXPECT_EQ(r.violated_limits[0], "position.max_quantity");
    EXPECT_EQ(r.violated_limits[1], "liquidity.max_order_adv_pct");
}

TEST(RiskTest, ResetLiquidationClearsState) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0);
    pf.set_position(pos("AAPL", 100.0, 50.0));
    (void)eng.monitor(pf, fx, make_timestamp(2024, 6, 1)); // trigger liquidation

    eng.reset_liquidation();
    EXPECT_EQ(eng.get_state(), PortfolioState::Normal);
    EXPECT_FALSE(eng.is_symbol_locked("AAPL"));
    EXPECT_EQ(eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 10.0), pf, fx).decision,
              RiskDecision::Allow);
}

// ============================================================================
// Orders that cross zero open a new position and are held to every limit
// ============================================================================

TEST(RiskTest, CrossZeroFlipIsHeldToExposureLimits) {
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(10000.0);
    pf.set_position(pos("AAPL", 100.0, 100.0)); // 100% of NAV
    auto violations = [&](const RiskLimits& limits, double sell_qty) {
        RiskConfig cfg;
        cfg.limits = limits;
        StandardRiskEngine eng(cfg);
        return eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, sell_qty), pf, fx)
            .violated_limits;
    };
    RiskLimits notional, concentration, sector, currency, gross, leverage;
    notional.default_position_limits.max_notional = 5000.0;
    concentration.default_position_limits.max_concentration_pct = 0.5;
    sector.concentration.default_max_sector_pct = 0.5;
    currency.concentration.default_max_currency_pct = 0.5;
    gross.portfolio.max_gross_exposure = 5000.0;
    leverage.portfolio.max_leverage = 0.5;
    const std::vector<std::pair<RiskLimits, std::string>> cases = {
        {notional, "position.max_notional"},
        {concentration, "position.max_concentration"},
        {sector, "concentration.sector.UNCLASSIFIED"},
        {currency, "concentration.currency.USD"},
        {gross, "portfolio.max_gross_exposure"},
        {leverage, "portfolio.max_leverage"}};
    for (const auto& [limits, name] : cases) {
        // To -80 (smaller than before) and to -100 (the same size): over the limit.
        for (double qty : {180.0, 200.0}) {
            EXPECT_EQ(violations(limits, qty), std::vector<std::string>{name})
                << name << " " << qty;
        }
        // To -50, exactly at the limit, and to flat.
        EXPECT_TRUE(violations(limits, 150.0).empty()) << name;
        EXPECT_TRUE(violations(limits, 100.0).empty()) << name;
    }
}

TEST(RiskTest, CrossZeroFlipCannotWorsenNetFromPostCloseBook) {
    RiskConfig cfg;
    cfg.limits.portfolio.max_net_exposure = 5000.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(100000.0);
    pf.set_position(pos("AAPL", 200.0, 100.0)); // net +20000
    auto decide = [&](double qty) {
        return eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, qty), pf, fx)
            .decision;
    };
    EXPECT_EQ(decide(350.0), RiskDecision::Reject); // net -15000: smaller, but newly opened
    EXPECT_EQ(decide(250.0), RiskDecision::Allow);  // net -5000: at the limit
    EXPECT_EQ(decide(200.0), RiskDecision::Allow);

    // Rest of the book +30000: the new short leg offsets it, so the flip helps.
    pf.set_position(pos("MSFT", 300.0, 100.0));
    EXPECT_EQ(decide(350.0), RiskDecision::Allow);
    // Rest of the book -30000: closing is allowed, going further short is not.
    pf.set_position(pos("MSFT", -300.0, 100.0));
    EXPECT_EQ(decide(200.0), RiskDecision::Allow);
    EXPECT_EQ(decide(210.0), RiskDecision::Reject);
}

// ============================================================================
// NAV-relative limits without positive NAV
// ============================================================================

TEST(RiskTest, NavRelativeLimitsFailClosedWithoutPositiveNav) {
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 100.0, 100.0));
    RiskLimits concentration, sector, currency, leverage;
    concentration.default_position_limits.max_concentration_pct = 0.5;
    sector.concentration.default_max_sector_pct = 0.5;
    currency.concentration.default_max_currency_pct = 0.5;
    leverage.portfolio.max_leverage = 2.0;
    const auto buy = make_market_order("AAPL", OrderSide::Buy, 1.0);
    const auto sell = make_market_order("AAPL", OrderSide::Sell, 50.0);
    for (double nav : {0.0, -5000.0, std::nan("")}) {
        pf.set_nav(nav);
        for (const auto& limits : {concentration, sector, currency, leverage}) {
            RiskConfig cfg;
            cfg.limits = limits;
            StandardRiskEngine eng(cfg);
            EXPECT_EQ(eng.check_pre_trade(buy, pf, fx).decision, RiskDecision::Reject) << nav;
            EXPECT_EQ(eng.check_pre_trade(sell, pf, fx).decision, RiskDecision::Allow) << nav;
        }
        // Limits that are not enabled stay out of the way.
        StandardRiskEngine unlimited;
        EXPECT_EQ(unlimited.check_pre_trade(buy, pf, fx).decision, RiskDecision::Allow) << nav;
    }
}

// ============================================================================
// Drawdown breach with nothing left to liquidate
// ============================================================================

TEST(RiskTest, DrawdownBreachOnFlatBookRebasesInsteadOfLiquidating) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(85000.0);
    pf.set_position(pos("AAPL", 0.0, 50.0)); // closed earlier
    auto actions = eng.monitor(pf, fx, make_timestamp(2024, 6, 1));
    ASSERT_EQ(actions.size(), 1u);
    EXPECT_EQ(actions[0].action, RiskActionEvent::Action::Alert);
    EXPECT_EQ(actions[0].limit_name, "max_drawdown");
    EXPECT_EQ(eng.get_state(), PortfolioState::Normal);
    EXPECT_EQ(eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 1.0), pf, fx).decision,
              RiskDecision::Allow);
    // Reported once; drawdown now counts from 85000.
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 2)).empty());
    pf.set_position(pos("AAPL", 100.0, 50.0));
    pf.set_nav(80000.0); // 5.9%
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 3)).empty());
    pf.set_nav(76000.0); // 10.6%
    actions = eng.monitor(pf, fx, make_timestamp(2024, 6, 4));
    ASSERT_EQ(actions.size(), 1u);
    EXPECT_EQ(actions[0].action, RiskActionEvent::Action::Liquidate);
}

TEST(RiskTest, InsolventFlatBookHaltsDirectly) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    for (double nav : {0.0, -5000.0}) {
        StandardRiskEngine eng(cfg);
        StaticFXProvider fx;
        MockPortfolio pf;
        pf.set_hwm(100000.0);
        pf.set_nav(nav);
        auto actions = eng.monitor(pf, fx, make_timestamp(2024, 6, 1));
        ASSERT_EQ(actions.size(), 1u);
        EXPECT_EQ(actions[0].action, RiskActionEvent::Action::Halt);
        EXPECT_EQ(actions[0].limit_name, "insolvent");
        EXPECT_EQ(eng.get_state(), PortfolioState::Halted);
        EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 2)).empty());
    }
}

// ============================================================================
// Order quantity validation
// ============================================================================

TEST(RiskTest, PreTradeRejectsInvalidQuantity) {
    StandardRiskEngine eng;
    StaticFXProvider fx;
    MockPortfolio pf;
    for (double qty : {0.0, -5.0, std::nan(""), HUGE_VAL, -HUGE_VAL}) {
        auto r = eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, qty), pf, fx);
        EXPECT_EQ(r.decision, RiskDecision::Reject) << qty;
        EXPECT_FALSE(r.reason.empty());
        EXPECT_FALSE(r.adjusted_quantity.has_value());
    }
}

// ============================================================================
// Reference data decides the denomination currency everywhere
// ============================================================================

TEST(RiskTest, DenominationCurrencyIsResolvedConsistently) {
    // The position was booked as USD, but reference data says EUR.
    RiskConfig cfg;
    cfg.instrument_info["EFOO"].currency = Currency::EUR;
    cfg.limits.portfolio.max_gross_exposure = 1400.0;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    fx.set_rate(Currency::EUR, Currency::USD, 1.25);
    MockPortfolio pf;
    pf.set_nav(10000.0);
    pf.set_position(pos("EFOO", 10.0, 100.0, Currency::USD)); // 1000 EUR = 1250 USD
    pf.set_last_price("OTHER", 1.0);
    EXPECT_DOUBLE_EQ(eng.get_metrics(pf, fx).gross_exposure, 1250.0);
    // As the order's own symbol: 11 x 100 EUR = 1375, 12 x 100 EUR = 1500.
    EXPECT_EQ(eng.check_pre_trade(make_market_order("EFOO", OrderSide::Buy, 1.0), pf, fx).decision,
              RiskDecision::Allow);
    EXPECT_EQ(eng.check_pre_trade(make_market_order("EFOO", OrderSide::Buy, 2.0), pf, fx).decision,
              RiskDecision::Reject);
    // As the rest of the book: 1250 + 150 is at the limit, 1250 + 151 over it.
    EXPECT_EQ(
        eng.check_pre_trade(make_market_order("OTHER", OrderSide::Buy, 150.0), pf, fx).decision,
        RiskDecision::Allow);
    EXPECT_EQ(
        eng.check_pre_trade(make_market_order("OTHER", OrderSide::Buy, 151.0), pf, fx).decision,
        RiskDecision::Reject);
}

// ============================================================================
// Non-finite valuations fail closed for new risk only (#47 H2)
// ============================================================================

TEST(RiskTest, UnvaluedPositionBlocksNewRiskNotExits) {
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(100000.0);
    pf.set_position(pos("DARK", 10.0, std::nan("")));
    pf.set_position(pos("AAPL", 10.0, 100.0));
    RiskLimits gross, net, longs, leverage, sector, currency;
    gross.portfolio.max_gross_exposure = 50000.0;
    net.portfolio.max_net_exposure = 50000.0;
    longs.portfolio.max_long_exposure = 50000.0;
    leverage.portfolio.max_leverage = 0.5;
    sector.concentration.default_max_sector_pct = 0.5;
    currency.concentration.default_max_currency_pct = 0.5;
    for (const auto& limits : {gross, net, longs, leverage, sector, currency}) {
        RiskConfig cfg;
        cfg.limits = limits;
        StandardRiskEngine eng(cfg);
        auto decide = [&](OrderSide side, double qty) {
            return eng.check_pre_trade(make_market_order("AAPL", side, qty), pf, fx).decision;
        };
        // DARK has no price at all, so not even one more share can be cleared.
        EXPECT_EQ(decide(OrderSide::Buy, 1.0), RiskDecision::Reject);
        EXPECT_EQ(decide(OrderSide::Sell, 10.0), RiskDecision::Allow);
        // With a last price it is valued at that: 1000, leaving 48000 to buy.
        pf.set_last_price("DARK", 100.0);
        EXPECT_EQ(decide(OrderSide::Buy, 480.0), RiskDecision::Allow);
        EXPECT_EQ(decide(OrderSide::Buy, 481.0), RiskDecision::Reject);
        pf.set_last_price("DARK", 0.0);
    }
}

TEST(RiskTest, NonFiniteNavIsNeverStoredAndFailsClosed) {
    RiskConfig cfg;
    cfg.limits.pnl.max_daily_loss_pct = 0.05;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_position(pos("AAPL", 100.0, 50.0));
    pf.set_nav(100000.0);
    (void)eng.monitor(pf, fx, make_timestamp(2024, 6, 3));
    pf.set_nav(std::nan(""));
    EXPECT_TRUE(eng.monitor(pf, fx, make_timestamp(2024, 6, 3, 1)).empty());
    EXPECT_EQ(eng.check_pre_trade(make_market_order("AAPL", OrderSide::Buy, 1.0), pf, fx).decision,
              RiskDecision::Reject);
    EXPECT_EQ(eng.check_pre_trade(make_market_order("AAPL", OrderSide::Sell, 1.0), pf, fx).decision,
              RiskDecision::Allow);
    // The next day is measured from the last known NAV, announced or not.
    for (const bool announced : {false, true}) {
        const auto day = make_timestamp(2024, 6, announced ? 5 : 4);
        if (announced) {
            eng.begin_trading_day(std::nan(""), day);
        }
        pf.set_nav(90000.0);
        const auto actions = eng.monitor(pf, fx, day);
        ASSERT_EQ(actions.size(), announced ? 0u : 1u);
        pf.set_nav(announced ? 80000.0 : 90000.0);
        EXPECT_EQ(eng.monitor(pf, fx, day).size(), announced ? 1u : 0u);
    }
}

TEST(RiskTest, StaticFxProviderRefusesUnusableRates) {
    StaticFXProvider fx;
    for (const double bad : {0.0, -1.0, std::nan(""), HUGE_VAL}) {
        EXPECT_THROW(fx.set_rate(Currency::EUR, Currency::USD, bad), std::invalid_argument);
    }
    EXPECT_DOUBLE_EQ(fx.rate(Currency::EUR, Currency::USD), 1.0);
}

// ============================================================================
// Metrics agree with what the limits see (#47 L2)
// ============================================================================

TEST(RiskTest, MetricsLeverageWithoutPositiveNav) {
    StandardRiskEngine eng;
    StaticFXProvider fx;
    MockPortfolio pf;
    for (const double nav : {0.0, -5000.0}) {
        pf.set_nav(nav);
        EXPECT_DOUBLE_EQ(eng.get_metrics(pf, fx).leverage, 0.0); // nothing held
    }
    pf.set_position(pos("AAPL", 100.0, 50.0));
    EXPECT_EQ(eng.get_metrics(pf, fx).leverage, HUGE_VAL);
}

TEST(RiskTest, MetricsDrawdownUsesTheReArmedReference) {
    RiskConfig cfg;
    cfg.limits.pnl.max_drawdown_pct = 0.10;
    StandardRiskEngine eng(cfg);
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_hwm(100000.0);
    pf.set_nav(80000.0); // flat: rebases to 80000
    ASSERT_EQ(eng.monitor(pf, fx, make_timestamp(2024, 6, 1)).size(), 1u);
    pf.set_nav(76000.0);
    EXPECT_NEAR(eng.get_metrics(pf, fx).drawdown_pct, 0.05, 1e-12);
}

// ============================================================================
// ProjectedBook (#47 H1, M6)
// ============================================================================

TEST(RiskTest, SymbolExposureRange) {
    struct Case {
        double position, buys, sells, lower, upper, net_lower, net_upper;
    };
    for (const auto& c : {
             Case{100, 20, 150, -50, 120, -50, 120},
             // An end that merely closes the position leaves net at its current size.
             Case{100, 0, 100, 0, 100, 100, 100},
             Case{100, 0, 30, 70, 100, 100, 100},
             Case{-100, 60, 0, -100, -40, -100, -100},
             Case{-100, 130, 10, -110, 30, -110, 30},
             Case{0, 50, 40, -40, 50, -40, 50},
         }) {
        const SymbolExposure e{.position = c.position,
                               .buys = c.buys,
                               .sells = c.sells,
                               .price = 2.0,
                               .currency = Currency::USD};
        EXPECT_EQ((std::pair{e.lower(), e.upper()}), (std::pair{c.lower, c.upper}));
        const auto totals = BookTotals::of(e);
        EXPECT_EQ((std::pair{totals.net_lower, totals.net_upper}),
                  (std::pair{2.0 * c.net_lower, 2.0 * c.net_upper}));
    }
}

TEST(RiskTest, IncrementalBookEqualsOneBuiltFromScratch) {
    const std::vector<Currency> currencies = {Currency::USD, Currency::EUR, Currency::JPY};
    const std::vector<std::string> sectors = {"", "Tech", "Energy"};
    for (unsigned seed = 0; seed < 40; ++seed) {
        std::mt19937 gen(0x47B00Cu + seed);
        auto below = [&](int n) {
            return std::uniform_int_distribution<int>(0, n - 1)(gen);
        };
        auto quantity = [&] {
            return below(3) == 0 ? 0.0 : below(10000) / 7.0;
        };
        std::map<std::string, std::pair<std::string, SymbolExposure>> truth;
        ProjectedBook book;
        // Long enough to pass the periodic re-summation.
        for (int step = 0; step < 5000; ++step) {
            const std::string symbol = "S" + std::to_string(below(25));
            SymbolExposure e{.position = below(2) == 0 ? quantity() : -quantity(),
                             .buys = quantity(),
                             .sells = quantity(),
                             .price = std::nullopt,
                             .currency = currencies[static_cast<size_t>(below(3))]};
            if (below(200) != 0) {
                e.price = below(50000) / 11.0;
            }
            if (below(100) == 0) {
                e.price = below(5) == 0 ? 1e308 : 1e18; // bad ticks: overflow and absorption
            }
            const auto& sector = sectors[static_cast<size_t>(below(3))];
            truth[symbol] = {sector, e};
            book.set(symbol, sector, e);
            if (step % 25 != 0) {
                continue;
            }
            ProjectedBook rebuilt;
            for (const auto& [name, entry] : truth) {
                rebuilt.set(name, entry.first, entry.second);
            }
            ASSERT_EQ(book.size(), rebuilt.size());
            auto rate = [](Currency c) {
                return c == Currency::USD ? 1.0 : c == Currency::EUR ? 1.1 : 0.007;
            };
            const std::string except = "S" + std::to_string(below(25));
            const auto a = book.totals_excluding(except, sector, e.currency, rate);
            const auto b = rebuilt.totals_excluding(except, sector, e.currency, rate);
            ASSERT_EQ(a.all_priced, b.all_priced);
            if (!std::isfinite(b.gross)) {
                ASSERT_FALSE(std::isfinite(a.gross));
                continue;
            }
            // The excluded symbol's own size limits how exactly it can be taken out.
            const double own = BookTotals::of(truth[except].second).gross;
            auto same = [&](double x, double y) {
                return std::abs(x - y) <= 1e-9 * (1.0 + b.gross) + 1e-12 * own;
            };
            for (const auto& [x, y] :
                 {std::pair{a.gross, b.gross}, std::pair{a.net_upper, b.net_upper},
                  std::pair{a.net_lower, b.net_lower}, std::pair{a.long_exposure, b.long_exposure},
                  std::pair{a.short_exposure, b.short_exposure},
                  std::pair{a.sector_gross, b.sector_gross},
                  std::pair{a.currency_gross, b.currency_gross}}) {
                ASSERT_TRUE(same(x, y))
                    << "seed " << seed << " step " << step << ": " << x << " vs " << y;
            }
        }
    }
}

TEST(RiskTest, LastValidFxProviderBridgesGaps) {
    class Scripted : public IFXRateProvider {
    public:
        explicit Scripted(const double& rate) : rate_(rate) {}
        auto rate(Currency, Currency) const -> double override { return rate_; }
        auto convert(double amount, Currency, Currency) const -> double override {
            return amount * rate_;
        }

    private:
        const double& rate_;
    };
    double current = std::nan("");
    LastValidFXProvider fx(std::make_unique<Scripted>(current));
    EXPECT_TRUE(std::isnan(fx.convert(1.0, Currency::EUR, Currency::USD))); // never known
    current = 1.25;
    EXPECT_DOUBLE_EQ(fx.convert(2.0, Currency::EUR, Currency::USD), 2.5);
    for (const double bad : {std::nan(""), HUGE_VAL, 0.0, -1.0}) {
        current = bad;
        EXPECT_DOUBLE_EQ(fx.convert(2.0, Currency::EUR, Currency::USD), 2.5);
        EXPECT_DOUBLE_EQ(fx.rate(Currency::EUR, Currency::USD), 1.25);
    }
    fx.reset();
    EXPECT_TRUE(std::isnan(fx.rate(Currency::EUR, Currency::USD)));
}

TEST(RiskTest, MetricsDoNotPassOffAPartialSumAsTheBook) {
    StandardRiskEngine eng;
    StaticFXProvider fx;
    MockPortfolio pf;
    pf.set_nav(1000.0);
    pf.set_position(pos("AAPL", 1.0, 100.0));
    pf.set_position(pos("DARK", 1.0, std::nan("")));
    EXPECT_TRUE(std::isnan(eng.get_metrics(pf, fx).gross_exposure));
    EXPECT_TRUE(std::isnan(eng.get_metrics(pf, fx).leverage));
}

} // namespace
