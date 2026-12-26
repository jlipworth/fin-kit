#include "../test_helpers.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <optional>
#include <ql/quantlib.hpp>
#include <string>
#include <tuple>
#include <vector>

import finkit.trading;
import finkit.types;

namespace {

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
// Order / Fill construction & factories
// ============================================================================

TEST(TradingTest, MakeMarketOrder) {
    auto o = make_market_order("AAPL", OrderSide::Sell, 100.0, "strat1");
    EXPECT_EQ(o.symbol, "AAPL");
    EXPECT_EQ(o.side, OrderSide::Sell);
    EXPECT_EQ(o.type, OrderType::Market);
    EXPECT_DOUBLE_EQ(o.quantity, 100.0);
    EXPECT_EQ(o.strategy_id, "strat1");
    EXPECT_EQ(o.status, OrderStatus::Pending);
    EXPECT_FALSE(o.limit_price.has_value());
    EXPECT_DOUBLE_EQ(o.filled_quantity, 0.0);
}

TEST(TradingTest, MakeLimitOrder) {
    auto o = make_limit_order("MSFT", OrderSide::Buy, 50.0, 300.0, "s");
    EXPECT_EQ(o.type, OrderType::Limit);
    ASSERT_TRUE(o.limit_price.has_value());
    EXPECT_DOUBLE_EQ(*o.limit_price, 300.0);
    EXPECT_DOUBLE_EQ(o.quantity, 50.0);
    EXPECT_EQ(o.side, OrderSide::Buy);
}

TEST(TradingTest, OrderIdComparable) {
    OrderId a{1}, b{2}, c{1};
    EXPECT_TRUE(a == c);
    EXPECT_TRUE(a != b);
    EXPECT_TRUE(a < b);
}

// ============================================================================
// Position math
// ============================================================================

TEST(TradingTest, PositionLong) {
    Position p{.symbol = "X", .quantity = 10.0, .avg_cost = 100.0, .market_price = 110.0};
    EXPECT_TRUE(p.is_long());
    EXPECT_FALSE(p.is_short());
    EXPECT_FALSE(p.is_flat());
    EXPECT_DOUBLE_EQ(p.notional(), 1100.0);
    EXPECT_DOUBLE_EQ(p.unrealized_pnl(), 100.0);
}

TEST(TradingTest, PositionShort) {
    Position p{.quantity = -5.0, .avg_cost = 50.0, .market_price = 40.0};
    EXPECT_TRUE(p.is_short());
    EXPECT_DOUBLE_EQ(p.notional(), 200.0);
    EXPECT_DOUBLE_EQ(p.unrealized_pnl(), 50.0);
}

TEST(TradingTest, PositionFlat) {
    Position p{.quantity = 0.0};
    EXPECT_TRUE(p.is_flat());
    EXPECT_FALSE(p.is_long());
    EXPECT_FALSE(p.is_short());
}

// ============================================================================
// Instrument abstraction
// ============================================================================

TEST(TradingTest, EquityInstrument) {
    EquityInstrument eq("AAPL");
    EXPECT_EQ(eq.symbol(), "AAPL");
    EXPECT_EQ(eq.asset_class(), AssetClass::Equity);
    EXPECT_EQ(eq.currency(), Currency::USD);
    EXPECT_DOUBLE_EQ(eq.multiplier(), 1.0);
    EXPECT_DOUBLE_EQ(eq.tick_size(), 0.01);
    EXPECT_DOUBLE_EQ(eq.calculate_pnl(100, 110, 10), 100.0);
    EXPECT_DOUBLE_EQ(eq.notional_value(110, -10), 1100.0);
}

TEST(TradingTest, FuturesInstrument) {
    FuturesInstrument fut("ESZ4", 50.0, 0.25, Currency::USD);
    EXPECT_EQ(fut.asset_class(), AssetClass::Future);
    EXPECT_DOUBLE_EQ(fut.multiplier(), 50.0);
    EXPECT_DOUBLE_EQ(fut.tick_size(), 0.25);
    EXPECT_DOUBLE_EQ(fut.calculate_pnl(4000, 4010, 2), 1000.0);
    EXPECT_DOUBLE_EQ(fut.notional_value(4000, 2), 400000.0);
}

// ============================================================================
// OrderBook
// ============================================================================

TEST(TradingTest, OrderBookLifecycle) {
    OrderBook book;
    auto o = make_market_order("SPY", OrderSide::Buy, 100.0);
    o.id = OrderId{7};
    book.add_order(o);
    EXPECT_FALSE(book.get_order(OrderId{7})->status == OrderStatus::Working); // still Pending
    EXPECT_TRUE(book.get_open_orders().empty()); // Pending is NOT "open"
    book.update_order(OrderId{7}, OrderStatus::Working);
    EXPECT_EQ(book.get_open_orders().size(), 1u);
}

TEST(TradingTest, OrderBookPartialThenFull) {
    OrderBook book;
    auto o = make_market_order("SPY", OrderSide::Buy, 100.0);
    o.id = OrderId{1};
    book.add_order(o);
    book.apply_fill(Fill{.order_id = OrderId{1},
                         .symbol = "SPY",
                         .side = OrderSide::Buy,
                         .quantity = 60.0,
                         .price = 10.0});
    auto after1 = book.get_order(OrderId{1});
    ASSERT_TRUE(after1.has_value());
    EXPECT_DOUBLE_EQ(after1->filled_quantity, 60.0);
    EXPECT_DOUBLE_EQ(after1->avg_fill_price, 10.0);
    EXPECT_EQ(after1->status, OrderStatus::PartialFill);
    book.apply_fill(Fill{.order_id = OrderId{1},
                         .symbol = "SPY",
                         .side = OrderSide::Buy,
                         .quantity = 40.0,
                         .price = 12.0});
    auto after2 = book.get_order(OrderId{1});
    ASSERT_TRUE(after2.has_value());
    EXPECT_DOUBLE_EQ(after2->filled_quantity, 100.0);
    EXPECT_DOUBLE_EQ(after2->avg_fill_price, 10.8);
    EXPECT_EQ(after2->status, OrderStatus::Filled);
    EXPECT_EQ(book.get_all_fills().size(), 2u);
    EXPECT_EQ(book.get_fills_for_order(OrderId{1}).size(), 2u);
    EXPECT_TRUE(book.get_open_orders().empty());
}

TEST(TradingTest, OrderBookGetMissing) {
    OrderBook book;
    EXPECT_FALSE(book.get_order(OrderId{999}).has_value());
    EXPECT_TRUE(book.get_fills_for_order(OrderId{999}).empty());
}

// ============================================================================
// Fill models (direct)
// ============================================================================

TEST(TradingTest, CloseFillBuySlippage) {
    auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 99.0, 100.0);
    auto order = make_market_order("SPY", OrderSide::Buy, 10.0);
    order.id = OrderId{1};
    CloseFillModel m;
    auto f = m.simulate_fill(order, bar, 50.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 100.5);
    EXPECT_DOUBLE_EQ(f->quantity, 10.0);
    EXPECT_EQ(f->side, OrderSide::Buy);
    EXPECT_EQ(f->fill_id, 0u);
    EXPECT_DOUBLE_EQ(f->commission, 0.0);
    EXPECT_EQ(f->order_id, OrderId{1});
}

TEST(TradingTest, CloseFillSellSlippage) {
    auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 99.0, 100.0);
    auto order = make_market_order("SPY", OrderSide::Sell, 10.0);
    order.id = OrderId{1};
    CloseFillModel m;
    auto f = m.simulate_fill(order, bar, 50.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 99.5);
}

TEST(TradingTest, CloseFillBuyLimitReject) {
    auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 99.0, 100.0);
    auto order = make_limit_order("SPY", OrderSide::Buy, 10.0, 100.4);
    order.id = OrderId{1};
    CloseFillModel m;
    auto f = m.simulate_fill(order, bar, 50.0);
    EXPECT_FALSE(f.has_value());
}

TEST(TradingTest, CloseFillBuyLimitPass) {
    auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 99.0, 100.0);
    auto order = make_limit_order("SPY", OrderSide::Buy, 10.0, 100.6);
    order.id = OrderId{1};
    CloseFillModel m;
    auto f = m.simulate_fill(order, bar, 50.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 100.5);
}

TEST(TradingTest, CloseFillSymbolMismatch) {
    auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 99.0, 100.0);
    auto order = make_market_order("AAPL", OrderSide::Buy, 10.0);
    order.id = OrderId{1};
    CloseFillModel m;
    auto f = m.simulate_fill(order, bar, 50.0);
    EXPECT_FALSE(f.has_value());
}

TEST(TradingTest, NextBarOpenBuyMarket) {
    auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 105.0, 98.0, 103.0);
    auto order = make_market_order("SPY", OrderSide::Buy, 10.0);
    order.id = OrderId{1};
    NextBarOpenFillModel m;
    auto f = m.simulate_fill(order, bar, 50.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 100.5);
}

TEST(TradingTest, NextBarOpenBuyLimitClampsDown) {
    auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 105.0, 98.0, 103.0);
    auto order = make_limit_order("SPY", OrderSide::Buy, 10.0, 99.5);
    order.id = OrderId{1};
    NextBarOpenFillModel m;
    auto f = m.simulate_fill(order, bar, 50.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 99.5);
}

TEST(TradingTest, NextBarOpenBuyLimitUnreachable) {
    auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 105.0, 98.0, 103.0);
    auto order = make_limit_order("SPY", OrderSide::Buy, 10.0, 97.0);
    order.id = OrderId{1};
    NextBarOpenFillModel m;
    auto f = m.simulate_fill(order, bar, 50.0);
    EXPECT_FALSE(f.has_value());
}

TEST(TradingTest, NextBarOpenSellLimitClampsUp) {
    auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 105.0, 98.0, 103.0);
    auto order = make_limit_order("SPY", OrderSide::Sell, 10.0, 104.0);
    order.id = OrderId{1};
    NextBarOpenFillModel m;
    auto f = m.simulate_fill(order, bar, 50.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 104.0);
}

// ============================================================================
// BacktestExecutionEngine
// ============================================================================

TEST(TradingTest, ExecEngineSubmitAssignsIds) {
    BacktestExecutionEngine eng;
    Order o1 = make_market_order("SPY", OrderSide::Buy, 10.0);
    Order o2 = make_market_order("SPY", OrderSide::Buy, 5.0);
    OrderId id1 = eng.submit_order(o1);
    OrderId id2 = eng.submit_order(o2);
    EXPECT_EQ(id1, OrderId{1});
    EXPECT_EQ(id2, OrderId{2});
    auto stored = eng.get_order(id1);
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->status, OrderStatus::Working);
    EXPECT_EQ(eng.get_open_orders().size(), 2u);
    EXPECT_EQ(eng.get_open_orders("SPY").size(), 2u);
    EXPECT_TRUE(eng.get_open_orders("AAPL").empty());
    EXPECT_TRUE(eng.is_connected());
}

TEST(TradingTest, ExecEngineFillOnBar) {
    auto bar = make_bar("SPY", 2024, 1, 2, 200.0, 201.0, 199.0, 200.0);
    BacktestExecutionEngine eng; // default_slippage_bps = 0.5
    OrderId id = eng.submit_order(make_market_order("SPY", OrderSide::Buy, 10.0));
    eng.on_bar(bar); // close=200; slippage=200*0.5/10000=0.01
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].price, 200.01);
    EXPECT_DOUBLE_EQ(fills[0].quantity, 10.0);
    EXPECT_EQ(fills[0].fill_id, 1u);
    EXPECT_DOUBLE_EQ(fills[0].commission, 0.0);
    auto o = eng.get_order(id);
    ASSERT_TRUE(o.has_value());
    EXPECT_EQ(o->status, OrderStatus::Filled);
    EXPECT_DOUBLE_EQ(o->filled_quantity, 10.0);
    EXPECT_DOUBLE_EQ(o->avg_fill_price, 200.01);
    EXPECT_TRUE(eng.get_open_orders().empty());
    EXPECT_TRUE(eng.get_pending_fills().empty());
}

TEST(TradingTest, ExecEngineSlippageBuySell) {
    auto bar = make_bar("SPY", 2024, 1, 2, 200.0, 201.0, 199.0, 200.0);
    BacktestExecutionConfig cfg{.default_slippage_bps = 10.0};

    BacktestExecutionEngine eng_buy(cfg);
    (void)eng_buy.submit_order(make_market_order("SPY", OrderSide::Buy, 100.0));
    eng_buy.on_bar(bar);
    auto buy_fills = eng_buy.get_pending_fills();
    ASSERT_EQ(buy_fills.size(), 1u);
    EXPECT_DOUBLE_EQ(buy_fills[0].price, 200.2);

    BacktestExecutionEngine eng_sell(cfg);
    (void)eng_sell.submit_order(make_market_order("SPY", OrderSide::Sell, 100.0));
    eng_sell.on_bar(bar);
    auto sell_fills = eng_sell.get_pending_fills();
    ASSERT_EQ(sell_fills.size(), 1u);
    EXPECT_DOUBLE_EQ(sell_fills[0].price, 199.8);
}

TEST(TradingTest, CommissionPerShare) {
    auto bar50 = make_bar("SPY", 2024, 1, 2, 50, 50, 50, 50);
    BacktestExecutionConfig cfg{.default_slippage_bps = 0.0, .commission_per_share = 0.01};
    BacktestExecutionEngine eng(cfg);
    (void)eng.submit_order(make_market_order("SPY", OrderSide::Buy, 100.0));
    eng.on_bar(bar50);
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].commission, 1.0);
}

TEST(TradingTest, CommissionMinFloor) {
    auto bar50 = make_bar("SPY", 2024, 1, 2, 50, 50, 50, 50);
    BacktestExecutionConfig cfg{
        .default_slippage_bps = 0.0, .commission_per_share = 0.001, .min_commission = 5.0};
    BacktestExecutionEngine eng(cfg);
    (void)eng.submit_order(make_market_order("SPY", OrderSide::Buy, 100.0));
    eng.on_bar(bar50);
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].commission, 5.0);
}

TEST(TradingTest, CommissionPct) {
    auto bar50 = make_bar("SPY", 2024, 1, 2, 50, 50, 50, 50);
    BacktestExecutionConfig cfg{.default_slippage_bps = 0.0, .commission_pct = 0.001};
    BacktestExecutionEngine eng(cfg);
    (void)eng.submit_order(make_market_order("SPY", OrderSide::Buy, 100.0));
    eng.on_bar(bar50);
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].commission, 5.0);
}

TEST(TradingTest, CommissionPerContract) {
    auto bar50 = make_bar("SPY", 2024, 1, 2, 50, 50, 50, 50);
    BacktestExecutionConfig cfg{.default_slippage_bps = 0.0, .commission_per_contract = 2.5};
    BacktestExecutionEngine eng(cfg);
    (void)eng.submit_order(make_market_order("SPY", OrderSide::Buy, 10.0));
    eng.on_bar(bar50);
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].commission, 25.0);
}

TEST(TradingTest, CommissionComponentsAreSummed) {
    auto bar50 = make_bar("SPY", 2024, 1, 2, 50, 50, 50, 50);
    BacktestExecutionConfig cfg{
        .default_slippage_bps = 0.0, .commission_per_share = 0.01, .commission_pct = 0.001};
    BacktestExecutionEngine eng(cfg);
    (void)eng.submit_order(make_market_order("SPY", OrderSide::Buy, 100.0));
    eng.on_bar(bar50);
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].commission, 6.0); // 100 * 0.01 + 5000 * 0.001
}

// Test-local fill model that fills in fixed chunks (exercises PartialFill branch).
class ChunkFillModel : public IFillModel {
public:
    explicit ChunkFillModel(double chunk) : chunk_(chunk) {}
    auto simulate_fill(const Order& order, const BarEvent& bar, double /*slippage_bps*/,
                       double /*half_spread_bps*/) -> std::optional<Fill> override {
        double remaining = order.quantity - order.filled_quantity;
        if (remaining < 1e-9)
            return std::nullopt;
        double q = std::min(remaining, chunk_);
        return Fill{.order_id = order.id,
                    .symbol = order.symbol,
                    .side = order.side,
                    .quantity = q,
                    .price = bar.close,
                    .fill_time = bar.timestamp};
    }

private:
    double chunk_;
};

TEST(TradingTest, ExecEnginePartialFills) {
    BacktestExecutionConfig cfg{.default_slippage_bps = 0.0};
    BacktestExecutionEngine eng(cfg);
    eng.set_fill_model(std::make_unique<ChunkFillModel>(60.0));
    // GTC: this order must rest across two calendar days to complete. The old
    // behavior (a Day order living forever) embodied the ignored-TIF defect.
    auto order = make_market_order("SPY", OrderSide::Buy, 100.0);
    order.tif = TimeInForce::GTC;
    OrderId id = eng.submit_order(order);

    eng.on_bar(make_bar("SPY", 2024, 1, 2, 10, 10, 10, 10));
    auto f1 = eng.get_pending_fills();
    ASSERT_EQ(f1.size(), 1u);
    EXPECT_DOUBLE_EQ(f1[0].quantity, 60.0);
    EXPECT_TRUE(f1[0].is_partial);
    EXPECT_DOUBLE_EQ(f1[0].cumulative_filled, 60.0);
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::PartialFill);
    EXPECT_DOUBLE_EQ(eng.get_order(id)->avg_fill_price, 10.0);

    eng.on_bar(make_bar("SPY", 2024, 1, 3, 12, 12, 12, 12));
    auto f2 = eng.get_pending_fills();
    ASSERT_EQ(f2.size(), 1u);
    EXPECT_DOUBLE_EQ(f2[0].quantity, 40.0);
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Filled);
    EXPECT_DOUBLE_EQ(eng.get_order(id)->avg_fill_price, 10.8);
    EXPECT_EQ(eng.get_fills(id).size(), 2u);
}

// ============================================================================
// Half-spread (bid/ask) adjustment
// ============================================================================

TEST(TradingTest, HalfSpreadAppliedToMarketFills) {
    BacktestExecutionEngine eng{
        BacktestExecutionConfig{.default_slippage_bps = 0.0, .half_spread_bps = 20.0}};

    auto buy_id = eng.submit_order(make_market_order("AAA", OrderSide::Buy, 100.0));
    auto sell_id = eng.submit_order(make_market_order("AAA", OrderSide::Sell, 100.0));
    (void)buy_id;
    (void)sell_id;

    eng.on_bar(make_bar("AAA", 2024, 1, 5, 50, 50, 50, 50));
    auto fills = eng.get_pending_fills();

    ASSERT_EQ(fills.size(), 2u);
    for (const auto& f : fills) {
        if (f.side == OrderSide::Buy) {
            EXPECT_DOUBLE_EQ(f.price, 50.1);
        } else {
            EXPECT_DOUBLE_EQ(f.price, 49.9);
        }
    }
}

TEST(TradingTest, HalfSpreadRespectsLimitPrice) {
    BacktestExecutionEngine eng{
        BacktestExecutionConfig{.default_slippage_bps = 0.0, .half_spread_bps = 20.0}};

    // GTC: the order rests to a later day; a Day order would now (correctly)
    // expire after its first eligible session instead.
    auto resting = make_limit_order("AAA", OrderSide::Buy, 100.0, 50.05);
    resting.tif = TimeInForce::GTC;
    auto id = eng.submit_order(resting);
    (void)id;

    eng.on_bar(make_bar("AAA", 2024, 1, 5, 50, 50, 50, 50));
    EXPECT_TRUE(eng.get_pending_fills().empty());
    EXPECT_EQ(eng.get_open_orders().size(), 1u);

    eng.on_bar(make_bar("AAA", 2024, 1, 6, 49, 49, 49, 49));
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].price, 49.098);
    EXPECT_TRUE(eng.get_open_orders().empty());
}

// A marketable limit order whose fill the model clamped to the limit price must
// fill AT the limit, not be discarded: with NextBarOpenFillModel the market
// traded through the limit intra-bar, and discarding would starve the order on
// every subsequent bar with open above the limit.
TEST(TradingTest, HalfSpreadCapsClampedMarketableLimitAtLimit) {
    BacktestExecutionConfig cfg{.default_slippage_bps = 0.0, .half_spread_bps = 20.0};
    BacktestExecutionEngine eng(cfg);
    eng.set_fill_model(std::make_unique<NextBarOpenFillModel>());

    OrderId id = eng.submit_order(make_limit_order("SPY", OrderSide::Buy, 10.0, 100.0));

    // Open 105 above the limit, low 95 trades through it: model clamps to 100,
    // spread-adjusted 100.2 violates the limit -> capped back to 100.
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 105.0, 106.0, 95.0, 96.0));
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].price, 100.0);
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Filled);
    EXPECT_TRUE(eng.get_open_orders().empty());
}

// ============================================================================
// Stop / StopLimit / LOC semantics (regression: these previously executed as
// unconditional market orders, ignoring stop_price and their limit)
// ============================================================================

TEST(TradingTest, StopOrderRestsUntilTriggered) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    Order o;
    o.symbol = "SPY";
    o.side = OrderSide::Sell;
    o.type = OrderType::Stop;
    o.quantity = 10.0;
    o.stop_price = 90.0;
    o.tif = TimeInForce::GTC;
    OrderId id = eng.submit_order(o);

    // Bar low 95 never touches the 90 stop: the protective stop must NOT fire.
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 95.0, 100.0));
    EXPECT_TRUE(eng.get_pending_fills().empty());
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Working);

    // Bar low 89 trades through the stop: triggered, fills at the close.
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 95.0, 96.0, 89.0, 92.0));
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].price, 92.0);
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Filled);
}

TEST(TradingTest, StopLimitNeverFillsThroughItsLimit) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    Order o;
    o.symbol = "SPY";
    o.side = OrderSide::Buy;
    o.type = OrderType::StopLimit;
    o.quantity = 10.0;
    o.stop_price = 105.0;
    o.limit_price = 95.0;
    o.tif = TimeInForce::GTC;
    OrderId id = eng.submit_order(o);

    // High 100 < stop 105: not triggered (previously filled at 100, five
    // points through its own 95 limit).
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100.0, 100.0, 99.0, 100.0));
    EXPECT_TRUE(eng.get_pending_fills().empty());

    // Triggered (high 106 >= 105) but close 100 > limit 95: no fill.
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100.0, 106.0, 99.0, 100.0));
    EXPECT_TRUE(eng.get_pending_fills().empty());
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Working);

    // Triggered AND close 94 <= limit 95: fills at 94.
    eng.on_bar(make_bar("SPY", 2024, 1, 4, 105.0, 106.0, 90.0, 94.0));
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].price, 94.0);
}

TEST(TradingTest, LOCRespectsLimitPrice) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    Order o;
    o.symbol = "SPY";
    o.side = OrderSide::Buy;
    o.type = OrderType::LOC;
    o.quantity = 10.0;
    o.limit_price = 99.0;
    o.tif = TimeInForce::GTC;
    OrderId id = eng.submit_order(o);

    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 99.5, 100.0)); // close 100 > 99
    EXPECT_TRUE(eng.get_pending_fills().empty());

    eng.on_bar(make_bar("SPY", 2024, 1, 3, 99.0, 99.5, 97.0, 98.0)); // close 98 <= 99
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_DOUBLE_EQ(fills[0].price, 98.0);
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Filled);
}

// ============================================================================
// Time-in-force (regression: TIF was ignored entirely)
// ============================================================================

TEST(TradingTest, DayOrderExpiresAfterItsFirstEligibleSession) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    // Buy limit 90, never marketable at 100; default TIF is Day.
    OrderId id = eng.submit_order(make_limit_order("SPY", OrderSide::Buy, 10.0, 90.0));

    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 99.0, 100.0)); // first session
    EXPECT_TRUE(eng.get_pending_fills().empty());
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Working);

    // Next calendar day: the Day order expires instead of resting.
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100.0, 101.0, 99.0, 100.0));
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Cancelled);
    EXPECT_TRUE(eng.get_open_orders().empty());

    // Even a crossing bar two months later books NO stale fill (the old
    // behavior filled here, systematically flattering limit strategies).
    eng.on_bar(make_bar("SPY", 2024, 3, 10, 89.0, 89.5, 88.0, 89.0));
    EXPECT_TRUE(eng.get_pending_fills().empty());
}

TEST(TradingTest, IOCCancelsAfterFirstEligibleBar) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    auto o = make_limit_order("SPY", OrderSide::Buy, 10.0, 90.0);
    o.tif = TimeInForce::IOC;
    OrderId id = eng.submit_order(o);

    // A bar for ANOTHER symbol must not consume the IOC.
    eng.on_bar(make_bar("AAPL", 2024, 1, 2, 100.0, 101.0, 99.0, 100.0));
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Working);

    // First eligible bar, unmarketable: cancelled, not rested.
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 99.0, 100.0));
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Cancelled);
    EXPECT_TRUE(eng.get_open_orders().empty());
}

TEST(TradingTest, FOKDiscardsPartialFillAndKills) {
    BacktestExecutionConfig cfg{.default_slippage_bps = 0.0};
    BacktestExecutionEngine eng(cfg);
    eng.set_fill_model(std::make_unique<ChunkFillModel>(60.0)); // can only fill 60
    auto o = make_market_order("SPY", OrderSide::Buy, 100.0);
    o.tif = TimeInForce::FOK;
    OrderId id = eng.submit_order(o);

    eng.on_bar(make_bar("SPY", 2024, 1, 2, 10, 10, 10, 10));
    // All-or-none: the 60-share partial is discarded and the order killed.
    EXPECT_TRUE(eng.get_pending_fills().empty());
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Cancelled);
    EXPECT_DOUBLE_EQ(eng.get_order(id)->filled_quantity, 0.0);
}

// ============================================================================
// Order validation & template reuse (regression: zero-qty NaN fills, stale
// filled_quantity on resubmitted Order objects)
// ============================================================================

TEST(TradingTest, ZeroOrNegativeQuantityOrderRejected) {
    BacktestExecutionEngine eng{
        BacktestExecutionConfig{.default_slippage_bps = 0.0, .min_commission = 1.0}};
    OrderId id0 = eng.submit_order(make_market_order("SPY", OrderSide::Buy, 0.0));
    OrderId idn = eng.submit_order(make_market_order("SPY", OrderSide::Buy, -5.0));
    EXPECT_EQ(eng.get_order(id0)->status, OrderStatus::Rejected);
    EXPECT_EQ(eng.get_order(idn)->status, OrderStatus::Rejected);
    EXPECT_TRUE(eng.get_open_orders().empty());

    // No phantom fill (previously: quantity 0, price NaN, $1 min commission).
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100.0, 101.0, 99.0, 100.0));
    EXPECT_TRUE(eng.get_pending_fills().empty());
}

TEST(TradingTest, ResubmittedOrderTemplateResetsFillState) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    OrderId id1 = eng.submit_order(make_market_order("SPY", OrderSide::Buy, 10.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100.0, 100.0, 100.0, 100.0));
    (void)eng.get_pending_fills();

    // Reuse the completed order as a template (filled_quantity = 10 inherited).
    Order tmpl = *eng.get_order(id1);
    tmpl.quantity = 20.0;
    OrderId id2 = eng.submit_order(tmpl);
    EXPECT_DOUBLE_EQ(eng.get_order(id2)->filled_quantity, 0.0);

    eng.on_bar(make_bar("SPY", 2024, 1, 2, 110.0, 110.0, 110.0, 110.0));
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    // Previously: a 20 - 10 = 10-share (or with equal qty a 0-share NaN) fill.
    EXPECT_DOUBLE_EQ(fills[0].quantity, 20.0);
    EXPECT_DOUBLE_EQ(fills[0].price, 110.0);
    EXPECT_DOUBLE_EQ(eng.get_order(id2)->avg_fill_price, 110.0);
    EXPECT_EQ(eng.get_order(id2)->status, OrderStatus::Filled);
}

// ============================================================================
// modify_order routing & PartialFill (regression: PartialFill unmodifiable,
// stop trigger unmodifiable, non-positive quantities accepted)
// ============================================================================

TEST(TradingTest, ModifyRoutesPriceByTypeAndValidatesQty) {
    BacktestExecutionEngine eng;
    Order stop;
    stop.symbol = "SPY";
    stop.side = OrderSide::Sell;
    stop.type = OrderType::Stop;
    stop.quantity = 10.0;
    stop.stop_price = 90.0;
    stop.tif = TimeInForce::GTC;
    OrderId sid = eng.submit_order(stop);

    // Price modification of a plain Stop moves its trigger, not limit_price.
    EXPECT_TRUE(eng.modify_order(sid, std::nullopt, 85.0));
    ASSERT_TRUE(eng.get_order(sid)->stop_price.has_value());
    EXPECT_DOUBLE_EQ(*eng.get_order(sid)->stop_price, 85.0);
    EXPECT_FALSE(eng.get_order(sid)->limit_price.has_value());

    // Non-positive quantity is rejected (would create a NaN-priced fill).
    EXPECT_FALSE(eng.modify_order(sid, 0.0, std::nullopt));
    EXPECT_FALSE(eng.modify_order(sid, -1.0, std::nullopt));
    EXPECT_DOUBLE_EQ(eng.get_order(sid)->quantity, 10.0);
}

TEST(TradingTest, ModifyAcceptsPartiallyFilledOrder) {
    BacktestExecutionConfig cfg{.default_slippage_bps = 0.0};
    BacktestExecutionEngine eng(cfg);
    eng.set_fill_model(std::make_unique<ChunkFillModel>(60.0));
    auto o = make_limit_order("SPY", OrderSide::Buy, 100.0, 10.0);
    o.tif = TimeInForce::GTC;
    OrderId id = eng.submit_order(o);
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 10, 10, 10, 10));
    ASSERT_EQ(eng.get_order(id)->status, OrderStatus::PartialFill);

    // cancel_order accepts PartialFill; modify_order must too (repricing a
    // partially filled limit order was impossible).
    EXPECT_TRUE(eng.modify_order(id, std::nullopt, 12.0));
    EXPECT_DOUBLE_EQ(*eng.get_order(id)->limit_price, 12.0);
}

// ============================================================================
// OrderBook bookkeeping guards
// ============================================================================

TEST(TradingTest, OrderBookCancelledOrderIgnoresLateFill) {
    OrderBook book;
    auto o = make_market_order("SPY", OrderSide::Buy, 100.0);
    o.id = OrderId{1};
    book.add_order(o);
    book.update_order(OrderId{1}, OrderStatus::Cancelled);
    book.apply_fill(Fill{.order_id = OrderId{1},
                         .symbol = "SPY",
                         .side = OrderSide::Buy,
                         .quantity = 100.0,
                         .price = 10.0});
    // The late fill must not resurrect the cancelled order.
    EXPECT_EQ(book.get_order(OrderId{1})->status, OrderStatus::Cancelled);
    EXPECT_DOUBLE_EQ(book.get_order(OrderId{1})->filled_quantity, 0.0);
    EXPECT_TRUE(book.get_fills_for_order(OrderId{1}).empty());
    EXPECT_TRUE(book.get_all_fills().empty());
}

TEST(TradingTest, OrderBookZeroQuantityFillNoNaN) {
    OrderBook book;
    auto o = make_market_order("SPY", OrderSide::Buy, 100.0);
    o.id = OrderId{1};
    book.add_order(o);
    book.apply_fill(Fill{.order_id = OrderId{1},
                         .symbol = "SPY",
                         .side = OrderSide::Buy,
                         .quantity = 0.0,
                         .price = 10.0});
    auto after = book.get_order(OrderId{1});
    ASSERT_TRUE(after.has_value());
    EXPECT_DOUBLE_EQ(after->filled_quantity, 0.0);
    EXPECT_FALSE(std::isnan(after->avg_fill_price)); // was 0/0 = NaN
    EXPECT_DOUBLE_EQ(after->avg_fill_price, 0.0);
    // Not an execution at all: no status change, no fill record.
    EXPECT_EQ(after->status, OrderStatus::Pending);
    EXPECT_TRUE(book.get_all_fills().empty());
}

TEST(TradingTest, OrderBookDuplicateAddKeepsOriginal) {
    OrderBook book;
    auto o = make_market_order("SPY", OrderSide::Buy, 100.0);
    o.id = OrderId{1};
    book.add_order(o);
    book.apply_fill(Fill{.order_id = OrderId{1},
                         .symbol = "SPY",
                         .side = OrderSide::Buy,
                         .quantity = 60.0,
                         .price = 10.0});
    // Re-adding the same id must not reset filled_quantity while the fill
    // history is retained (order state and fills would diverge).
    auto dup = make_market_order("SPY", OrderSide::Buy, 5.0);
    dup.id = OrderId{1};
    book.add_order(dup);
    EXPECT_DOUBLE_EQ(book.get_order(OrderId{1})->quantity, 100.0);
    EXPECT_DOUBLE_EQ(book.get_order(OrderId{1})->filled_quantity, 60.0);
    EXPECT_EQ(book.get_fills_for_order(OrderId{1}).size(), 1u);
}

TEST(TradingTest, ExecEngineCancel) {
    BacktestExecutionEngine eng;
    OrderId id = eng.submit_order(make_market_order("SPY", OrderSide::Buy, 10.0));
    EXPECT_TRUE(eng.cancel_order(id));
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Cancelled);
    EXPECT_TRUE(eng.get_open_orders().empty());
    EXPECT_FALSE(eng.cancel_order(id));
    EXPECT_FALSE(eng.cancel_order(OrderId{999}));
}

TEST(TradingTest, ExecEngineModify) {
    BacktestExecutionEngine eng;
    OrderId id = eng.submit_order(make_limit_order("SPY", OrderSide::Buy, 10.0, 100.0));
    EXPECT_TRUE(eng.modify_order(id, 20.0, 105.0));
    auto o = eng.get_order(id);
    ASSERT_TRUE(o.has_value());
    EXPECT_DOUBLE_EQ(o->quantity, 20.0);
    ASSERT_TRUE(o->limit_price.has_value());
    EXPECT_DOUBLE_EQ(*o->limit_price, 105.0);
    EXPECT_FALSE(eng.modify_order(OrderId{999}, 1.0, std::nullopt));
}

TEST(TradingTest, OrderBookFilledOrderIgnoresFurtherFills) {
    OrderBook book;
    auto o = make_market_order("SPY", OrderSide::Buy, 100.0);
    o.id = OrderId{1};
    book.add_order(o);
    const Fill fill{.order_id = OrderId{1},
                    .symbol = "SPY",
                    .side = OrderSide::Buy,
                    .quantity = 100.0,
                    .price = 10.0};
    book.apply_fill(fill);
    book.apply_fill(fill); // duplicate report
    EXPECT_EQ(book.get_order(OrderId{1})->status, OrderStatus::Filled);
    EXPECT_DOUBLE_EQ(book.get_order(OrderId{1})->filled_quantity, 100.0);
    EXPECT_EQ(book.get_all_fills().size(), 1u);
}

TEST(TradingTest, OrderFactoriesDoNotReadTheClock) {
    EXPECT_EQ(make_market_order("SPY", OrderSide::Buy, 1.0).created_at, Timestamp{});
    const auto ts = make_timestamp(2024, 1, 2);
    EXPECT_EQ(make_market_order("SPY", OrderSide::Buy, 1.0, "s", ts).created_at, ts);
    EXPECT_EQ(make_limit_order("SPY", OrderSide::Buy, 1.0, 9.0, "s", ts).created_at, ts);
}

// ============================================================================
// NextBarOpenFillModel: price attainability by order type
// ============================================================================

auto make_order(OrderType type, OrderSide side, std::optional<double> stop,
                std::optional<double> limit = std::nullopt) -> Order {
    Order o;
    o.id = OrderId{1};
    o.symbol = "SPY";
    o.side = side;
    o.type = type;
    o.quantity = 10.0;
    o.stop_price = stop;
    o.limit_price = limit;
    o.tif = TimeInForce::GTC;
    return o;
}

// A stop triggered intra-bar fills at the stop. Filling at the open would use a
// price from before the trigger, i.e. look-ahead in the trader's favour.
TEST(TradingTest, NextBarOpenStopFillsAtStopWhenTriggeredIntrabar) {
    NextBarOpenFillModel m;
    const auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 110.0, 90.0, 105.0);
    auto sell = m.simulate_fill(make_order(OrderType::Stop, OrderSide::Sell, 95.0), bar, 0.0);
    ASSERT_TRUE(sell.has_value());
    EXPECT_DOUBLE_EQ(sell->price, 95.0);
    auto buy = m.simulate_fill(make_order(OrderType::Stop, OrderSide::Buy, 105.0), bar, 0.0);
    ASSERT_TRUE(buy.has_value());
    EXPECT_DOUBLE_EQ(buy->price, 105.0);
    // Slippage is adverse to the stop price, not to the open.
    auto slipped = m.simulate_fill(make_order(OrderType::Stop, OrderSide::Sell, 95.0), bar, 100.0);
    ASSERT_TRUE(slipped.has_value());
    EXPECT_DOUBLE_EQ(slipped->price, 95.0 * 0.99);
}

TEST(TradingTest, NextBarOpenStopFillsAtOpenOnGap) {
    NextBarOpenFillModel m;
    auto sell = m.simulate_fill(make_order(OrderType::Stop, OrderSide::Sell, 95.0),
                                make_bar("SPY", 2024, 1, 2, 90.0, 96.0, 88.0, 92.0), 0.0);
    ASSERT_TRUE(sell.has_value());
    EXPECT_DOUBLE_EQ(sell->price, 90.0);
    auto buy = m.simulate_fill(make_order(OrderType::Stop, OrderSide::Buy, 105.0),
                               make_bar("SPY", 2024, 1, 2, 110.0, 112.0, 104.0, 108.0), 0.0);
    ASSERT_TRUE(buy.has_value());
    EXPECT_DOUBLE_EQ(buy->price, 110.0);
}

TEST(TradingTest, NextBarOpenStopLimit) {
    NextBarOpenFillModel m;
    // Marketable at the trigger: fills at the stop, within the limit. Slippage
    // cannot push the fill through the limit.
    const auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 108.0, 99.0, 107.0);
    auto f =
        m.simulate_fill(make_order(OrderType::StopLimit, OrderSide::Buy, 105.0, 106.0), bar, 0.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 105.0);
    f = m.simulate_fill(make_order(OrderType::StopLimit, OrderSide::Buy, 105.0, 105.0), bar, 50.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 105.0);

    // Gap beyond the limit, then trades back to it after the (open) trigger.
    f = m.simulate_fill(make_order(OrderType::StopLimit, OrderSide::Buy, 105.0, 106.0),
                        make_bar("SPY", 2024, 1, 2, 110.0, 112.0, 104.0, 111.0), 0.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 106.0);

    // Triggers intra-bar with the limit below the stop. The bar's low reached the
    // limit, but possibly before the trigger, so only the close can confirm it.
    const auto order = make_order(OrderType::StopLimit, OrderSide::Buy, 105.0, 95.0);
    EXPECT_FALSE(
        m.simulate_fill(order, make_bar("SPY", 2024, 1, 2, 100.0, 106.0, 90.0, 104.0), 0.0));
    f = m.simulate_fill(order, make_bar("SPY", 2024, 1, 2, 100.0, 106.0, 90.0, 94.0), 0.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 95.0);
}

TEST(TradingTest, NextBarOpenOnCloseOrdersFillAtClose) {
    NextBarOpenFillModel m;
    const auto bar = make_bar("SPY", 2024, 1, 2, 100.0, 105.0, 98.0, 103.0);
    auto moc = m.simulate_fill(make_order(OrderType::MOC, OrderSide::Buy, std::nullopt), bar, 0.0);
    ASSERT_TRUE(moc.has_value());
    EXPECT_DOUBLE_EQ(moc->price, 103.0);
    auto loc =
        m.simulate_fill(make_order(OrderType::LOC, OrderSide::Buy, std::nullopt, 104.0), bar, 0.0);
    ASSERT_TRUE(loc.has_value());
    EXPECT_DOUBLE_EQ(loc->price, 103.0);
    // The bar traded below 100 but closed above it: an on-close order gets no fill.
    EXPECT_FALSE(
        m.simulate_fill(make_order(OrderType::LOC, OrderSide::Buy, std::nullopt, 100.0), bar, 0.0));
}

// ============================================================================
// modify_order against already-executed quantity
// ============================================================================

TEST(TradingTest, ModifyCannotStrandPartialFill) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    eng.set_fill_model(std::make_unique<ChunkFillModel>(60.0));
    auto o = make_limit_order("SPY", OrderSide::Buy, 100.0, 10.0);
    o.tif = TimeInForce::GTC;
    const OrderId id = eng.submit_order(o);
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 10, 10, 10, 10)); // fills 60

    // Below the executed quantity: refused, and nothing else changes either.
    EXPECT_FALSE(eng.modify_order(id, 50.0, 12.0));
    EXPECT_DOUBLE_EQ(eng.get_order(id)->quantity, 100.0);
    EXPECT_DOUBLE_EQ(*eng.get_order(id)->limit_price, 10.0);
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::PartialFill);

    // Exactly the executed quantity: the order is complete.
    EXPECT_TRUE(eng.modify_order(id, 60.0, std::nullopt));
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Filled);
    EXPECT_TRUE(eng.get_open_orders().empty());
    EXPECT_FALSE(eng.cancel_order(id));
    EXPECT_EQ(eng.get_fills(id).size(), 1u);
}

// ============================================================================
// Per-symbol working-order book
// ============================================================================

TEST(TradingTest, WorkingOrdersKeepFifoPriorityAcrossRemovals) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    auto gtc_limit = [&](const char* symbol, double limit) {
        auto o = make_limit_order(symbol, OrderSide::Buy, 1.0, limit);
        o.tif = TimeInForce::GTC;
        return eng.submit_order(o);
    };
    const OrderId a1 = gtc_limit("AAA", 90.0);
    const OrderId b1 = gtc_limit("BBB", 90.0);
    const OrderId a2 = gtc_limit("AAA", 100.0); // fills first
    const OrderId a3 = gtc_limit("AAA", 90.0);
    const OrderId a4 = gtc_limit("AAA", 90.0);
    const OrderId a5 = gtc_limit("AAA", 90.0);

    eng.on_bar(make_bar("AAA", 2024, 1, 2, 100, 100, 100, 100));
    auto fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_EQ(fills[0].order_id, a2);
    EXPECT_TRUE(eng.cancel_order(a4));

    // Open orders list in submission order, across symbols and within one.
    auto open = eng.get_open_orders();
    ASSERT_EQ(open.size(), 4u);
    EXPECT_EQ(open[0].id, a1);
    EXPECT_EQ(open[1].id, b1);
    EXPECT_EQ(open[2].id, a3);
    EXPECT_EQ(open[3].id, a5);
    EXPECT_EQ(eng.get_open_orders("AAA").size(), 3u);

    eng.on_bar(make_bar("AAA", 2024, 1, 3, 90, 90, 90, 90));
    fills = eng.get_pending_fills();
    ASSERT_EQ(fills.size(), 3u);
    EXPECT_EQ(fills[0].order_id, a1);
    EXPECT_EQ(fills[1].order_id, a3);
    EXPECT_EQ(fills[2].order_id, a5);
    EXPECT_EQ(eng.get_order(b1)->status, OrderStatus::Working);
}

TEST(TradingTest, DayOrderExpiryUsesUtcDate) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    auto bar_at = [](Timestamp ts) {
        auto bar = make_bar("SPY", 2024, 1, 2, 100, 100, 100, 100);
        bar.timestamp = ts;
        return bar;
    };
    const OrderId id = eng.submit_order(make_limit_order("SPY", OrderSide::Buy, 10.0, 90.0));
    eng.on_bar(bar_at(make_timestamp(2024, 1, 2, 0, 30)));
    eng.on_bar(bar_at(make_timestamp(2024, 1, 2, 23, 30))); // same UTC day
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Working);
    eng.on_bar(bar_at(make_timestamp(2024, 1, 3, 0, 30)));
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Cancelled);

    // Resubmitting the expired order as a template starts a fresh day.
    const OrderId again = eng.submit_order(*eng.get_order(id));
    eng.on_bar(bar_at(make_timestamp(2024, 1, 4)));
    EXPECT_EQ(eng.get_order(again)->status, OrderStatus::Working);
}

// ============================================================================
// Half-spread: attainability is judged on the quote, so fills are monotonic
// ============================================================================

// A bar that is cheaper for a buyer (dearer for a seller) must never miss a fill
// that a worse bar gets. The spread used to be applied after the model had
// decided, with a cap that only recognised prices exactly at the limit.
TEST(TradingTest, HalfSpreadLimitFillsAreMonotonicInPrice) {
    CloseFillModel close;
    NextBarOpenFillModel open;
    for (IFillModel* model : {static_cast<IFillModel*>(&close), static_cast<IFillModel*>(&open)}) {
        for (OrderSide side : {OrderSide::Buy, OrderSide::Sell}) {
            const double sign = side == OrderSide::Buy ? 1.0 : -1.0;
            const auto order = make_order(OrderType::Limit, side, std::nullopt, 100.0);
            bool filled_before = false;
            int fills = 0;
            // Flat bars from 1.00 beyond the limit to 1.00 within it.
            for (int cents = 100; cents >= -100; --cents) {
                const double px = 100.0 + sign * cents / 100.0;
                const auto fill = model->simulate_fill(
                    order, make_bar("SPY", 2024, 1, 2, px, px, px, px), 0.0, 20.0);
                EXPECT_TRUE(fill.has_value() || !filled_before) << "missed the better price " << px;
                filled_before = fill.has_value();
                if (fill) {
                    ++fills;
                    EXPECT_LE(sign * fill->price, sign * 100.0); // never through the limit
                }
            }
            // 20 bps of ~100 is 20 cents: fills from 20 cents within the limit.
            EXPECT_NEAR(fills, 81, 1);
        }
    }
}

TEST(TradingTest, CloseModelRejectsSpreadAdjustedCloseBeyondLimit) {
    for (OrderType type : {OrderType::Limit, OrderType::LOC}) {
        BacktestExecutionEngine eng{
            BacktestExecutionConfig{.default_slippage_bps = 0.0, .half_spread_bps = 20.0}};
        const OrderId id = eng.submit_order(make_order(type, OrderSide::Buy, std::nullopt, 100.0));
        // Closing exactly at the limit: the ask is 100.20.
        eng.on_bar(make_bar("SPY", 2024, 1, 2, 100, 100, 100, 100));
        EXPECT_TRUE(eng.get_pending_fills().empty());
        EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Working);
        eng.on_bar(make_bar("SPY", 2024, 1, 3, 99, 99, 99, 99));
        auto fills = eng.get_pending_fills();
        ASSERT_EQ(fills.size(), 1u);
        EXPECT_DOUBLE_EQ(fills[0].price, 99.0 * 1.002);
    }
}

TEST(TradingTest, NextBarOpenLimitAttainabilityUsesQuotes) {
    NextBarOpenFillModel m;
    const auto buy = make_order(OrderType::Limit, OrderSide::Buy, std::nullopt, 100.0);
    // Open within the limit but its ask is not; the low's ask is.
    auto f = m.simulate_fill(buy, make_bar("SPY", 2024, 1, 2, 99.9, 101, 99.5, 101), 0.0, 20.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 100.0);
    // The low trades below the limit, but the ask never gets there.
    EXPECT_FALSE(m.simulate_fill(buy, make_bar("SPY", 2024, 1, 2, 101, 102, 99.9, 101), 0.0, 20.0));
    // Marketable at the open: pays the ask.
    f = m.simulate_fill(buy, make_bar("SPY", 2024, 1, 2, 99, 101, 98, 101), 0.0, 20.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 99.0 * 1.002);

    const auto sell = make_order(OrderType::Limit, OrderSide::Sell, std::nullopt, 100.0);
    EXPECT_FALSE(m.simulate_fill(sell, make_bar("SPY", 2024, 1, 2, 99, 100.1, 98, 99), 0.0, 20.0));
    f = m.simulate_fill(sell, make_bar("SPY", 2024, 1, 2, 99, 100.5, 98, 99), 0.0, 20.0);
    ASSERT_TRUE(f.has_value());
    EXPECT_DOUBLE_EQ(f->price, 100.0);

    // On-close and intra-bar-triggered orders are judged on the close's quote.
    const auto loc = make_order(OrderType::LOC, OrderSide::Buy, std::nullopt, 100.0);
    EXPECT_FALSE(m.simulate_fill(loc, make_bar("SPY", 2024, 1, 2, 99, 101, 98, 99.9), 0.0, 20.0));
    const auto stop_limit = make_order(OrderType::StopLimit, OrderSide::Buy, 105.0, 100.0);
    EXPECT_FALSE(
        m.simulate_fill(stop_limit, make_bar("SPY", 2024, 1, 2, 101, 106, 98, 99.9), 0.0, 20.0));
    EXPECT_TRUE(
        m.simulate_fill(stop_limit, make_bar("SPY", 2024, 1, 2, 101, 106, 98, 99.5), 0.0, 20.0));
}

// ============================================================================
// Stop triggers are latched
// ============================================================================

TEST(TradingTest, TriggeredStopLimitStaysTriggeredAcrossBars) {
    for (bool next_open : {false, true}) {
        BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
        if (next_open) {
            eng.set_fill_model(std::make_unique<NextBarOpenFillModel>());
        }
        const OrderId id =
            eng.submit_order(make_order(OrderType::StopLimit, OrderSide::Buy, 105.0, 95.0));
        eng.on_bar(make_bar("SPY", 2024, 1, 2, 100, 101, 94, 94)); // in the limit, no trigger
        EXPECT_TRUE(eng.get_pending_fills().empty());
        EXPECT_FALSE(eng.get_order(id)->stop_triggered);
        eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 106, 99, 104)); // trigger, not the limit
        EXPECT_TRUE(eng.get_pending_fills().empty());
        EXPECT_TRUE(eng.get_order(id)->stop_triggered);
        // Never back at the stop, but the order is a live limit order by now.
        eng.on_bar(make_bar("SPY", 2024, 1, 4, 94, 96, 92, 93));
        auto fills = eng.get_pending_fills();
        ASSERT_EQ(fills.size(), 1u);
        EXPECT_DOUBLE_EQ(fills[0].price, next_open ? 94.0 : 93.0);

        // As a template the order waits for its trigger again.
        const OrderId again = eng.submit_order(*eng.get_order(id));
        EXPECT_FALSE(eng.get_order(again)->stop_triggered);
    }
}

// ============================================================================
// Non-finite quantities
// ============================================================================

TEST(TradingTest, NonFiniteQuantityRejectedOnSubmitAndModify) {
    BacktestExecutionEngine eng;
    const OrderId good = eng.submit_order(make_market_order("SPY", OrderSide::Buy, 10.0));
    for (double bad :
         {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
        const OrderId id = eng.submit_order(make_market_order("SPY", OrderSide::Buy, bad));
        EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Rejected);
        EXPECT_FALSE(eng.modify_order(good, bad, std::nullopt));
    }
    EXPECT_DOUBLE_EQ(eng.get_order(good)->quantity, 10.0);
    EXPECT_EQ(eng.get_open_orders().size(), 1u);
}

// ============================================================================
// Day orders expire on the clock, not on their own symbol's next bar
// ============================================================================

TEST(TradingTest, DayOrdersExpireAcrossSymbolsOnDayRoll) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    const OrderId seen = eng.submit_order(make_limit_order("AAA", OrderSide::Buy, 1.0, 90.0));
    const OrderId waiting = eng.submit_order(make_limit_order("BBB", OrderSide::Buy, 1.0, 90.0));
    auto gtc_order = make_limit_order("AAA", OrderSide::Buy, 1.0, 90.0);
    gtc_order.tif = TimeInForce::GTC;
    const OrderId gtc = eng.submit_order(gtc_order);
    eng.on_bar(make_bar("AAA", 2024, 1, 2, 100, 100, 100, 100));

    // AAA has no bar on 3 Jan; its Day order is over all the same.
    eng.on_bar(make_bar("CCC", 2024, 1, 3, 100, 100, 100, 100));
    EXPECT_EQ(eng.get_order(seen)->status, OrderStatus::Cancelled);
    EXPECT_EQ(eng.get_order(seen)->rejection_reason.value_or(""), "Day order expired");
    EXPECT_EQ(eng.get_order(gtc)->status, OrderStatus::Working);
    // BBB has not had a session yet, so its order is still waiting for one.
    EXPECT_EQ(eng.get_order(waiting)->status, OrderStatus::Working);
    EXPECT_EQ(eng.get_open_orders().size(), 2u);

    eng.on_bar(make_bar("BBB", 2024, 1, 4, 100, 100, 100, 100));
    EXPECT_EQ(eng.get_order(waiting)->status, OrderStatus::Working);
    eng.set_time(make_timestamp(2024, 1, 5)); // the clock alone is enough
    EXPECT_EQ(eng.get_order(waiting)->status, OrderStatus::Cancelled);
}

// ============================================================================
// Submission and modification validate prices and time in force (#47 M3, L3)
// ============================================================================

TEST(TradingTest, OrdersNeedTheFinitePricesTheirTypeUses) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    auto status = [](OrderType type, std::optional<double> stop, std::optional<double> limit) {
        BacktestExecutionEngine eng;
        Order order = make_market_order("SPY", OrderSide::Buy, 10.0);
        order.type = type;
        order.stop_price = stop;
        order.limit_price = limit;
        return eng.get_order(eng.submit_order(order))->status;
    };
    using enum OrderType;
    for (const auto& [type, stop, limit] :
         std::vector<std::tuple<OrderType, std::optional<double>, std::optional<double>>>{
             {Limit, {}, {}},
             {Limit, {}, nan},
             {Limit, {}, inf},
             {LOC, {}, {}},
             {Stop, {}, {}},
             {Stop, nan, {}},
             {StopLimit, 100.0, {}},
             {StopLimit, {}, 100.0},
             {StopLimit, 100.0, nan},
             {Market, {}, nan}}) {
        EXPECT_EQ(status(type, stop, limit), OrderStatus::Rejected) << static_cast<int>(type);
    }
    EXPECT_EQ(status(Market, {}, {}), OrderStatus::Working);
    EXPECT_EQ(status(MOC, {}, {}), OrderStatus::Working);
    EXPECT_EQ(status(Limit, {}, 100.0), OrderStatus::Working);
    EXPECT_EQ(status(StopLimit, 100.0, 101.0), OrderStatus::Working);
}

TEST(TradingTest, UnsupportedTimeInForceIsRejected) {
    BacktestExecutionEngine eng;
    for (const auto tif : {TimeInForce::GTD, TimeInForce::OPG}) {
        Order order = make_market_order("SPY", OrderSide::Buy, 10.0);
        order.tif = tif;
        const auto stored = eng.get_order(eng.submit_order(order));
        EXPECT_EQ(stored->status, OrderStatus::Rejected);
        EXPECT_TRUE(stored->rejection_reason.has_value());
    }
    EXPECT_TRUE(eng.get_open_orders().empty());
}

TEST(TradingTest, ModifyWithABadPriceChangesNothing) {
    BacktestExecutionEngine eng;
    const OrderId id = eng.submit_order(make_limit_order("SPY", OrderSide::Buy, 10.0, 50.0));
    EXPECT_FALSE(eng.modify_order(id, 20.0, std::numeric_limits<double>::quiet_NaN()));
    EXPECT_DOUBLE_EQ(*eng.get_order(id)->limit_price, 50.0);
    EXPECT_DOUBLE_EQ(eng.get_order(id)->quantity, 10.0);
}

// ============================================================================
// Bars without usable prices fill nothing (#47 H3)
// ============================================================================

TEST(TradingTest, NonFiniteBarPricesNeverFill) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    for (const bool next_open : {false, true}) {
        for (int field = 0; field < 4; ++field) {
            BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
            if (next_open) {
                eng.set_fill_model(std::make_unique<NextBarOpenFillModel>());
            }
            auto order = make_limit_order("SPY", OrderSide::Buy, 10.0, 95.0);
            order.tif = TimeInForce::GTC;
            const OrderId id = eng.submit_order(order);
            // Nothing here proves that 95 was reachable.
            double px[4] = {100.0, 101.0, 99.0, 100.0};
            px[field] = nan;
            eng.on_bar(make_bar("SPY", 2024, 1, 2, px[0], px[1], px[2], px[3]));
            EXPECT_TRUE(eng.get_pending_fills().empty()) << next_open << " field " << field;
            EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Working);
        }
    }
}

// A fill model of the user's own is held to the same standard.
TEST(TradingTest, NonFiniteFillsFromCustomModelsAreDiscarded) {
    BacktestExecutionEngine eng;
    eng.set_fill_model(std::make_unique<ChunkFillModel>(60.0)); // fills at bar.close
    const OrderId id = eng.submit_order(make_market_order("SPY", OrderSide::Buy, 10.0));
    const double nan = std::numeric_limits<double>::quiet_NaN();
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 10, 10, 10, nan));
    EXPECT_TRUE(eng.get_pending_fills().empty());
    EXPECT_EQ(eng.get_order(id)->status, OrderStatus::Working);
}

// ============================================================================
// Protective stops (#47 M1)
// ============================================================================

auto gtc_order(OrderType type, OrderSide side, double qty,
               std::optional<double> price = std::nullopt) -> Order {
    Order order = make_market_order("SPY", side, qty);
    order.type = type;
    order.tif = TimeInForce::GTC;
    (type == OrderType::Stop ? order.stop_price : order.limit_price) = price;
    return order;
}

/// An engine holding 100 SPY.
auto engine_holding_100() -> BacktestExecutionEngine {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Buy, 100.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100, 100, 100, 100));
    (void)eng.get_pending_fills();
    return eng;
}

TEST(TradingTest, StopIsProtectiveWhileItFitsAnOppositePosition) {
    auto eng = engine_holding_100();
    auto protective = [&](const Order& order) {
        return eng.get_order(eng.submit_order(order))->reduce_only;
    };
    EXPECT_TRUE(protective(gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 90.0)));
    EXPECT_FALSE(protective(gtc_order(OrderType::Stop, OrderSide::Sell, 101.0, 90.0)));
    EXPECT_FALSE(protective(gtc_order(OrderType::Stop, OrderSide::Buy, 10.0, 110.0)));
    EXPECT_FALSE(protective(gtc_order(OrderType::Limit, OrderSide::Sell, 10.0, 110.0)));
    auto claimed = gtc_order(OrderType::Market, OrderSide::Buy, 10.0);
    claimed.reduce_only = true; // engine-owned: a caller's value is ignored
    EXPECT_FALSE(protective(claimed));
}

TEST(TradingTest, StopSubmittedWithItsEntryBecomesProtectiveOnTheFill) {
    BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
    (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Buy, 100.0));
    const OrderId stop = eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 90.0));
    EXPECT_FALSE(eng.get_order(stop)->reduce_only);
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100, 100, 100, 100));
    EXPECT_TRUE(eng.get_order(stop)->reduce_only);
}

// After a protective stop has filled, the other exits claim what is left of the
// position in the order they were submitted; only what finds none is cut.
TEST(TradingTest, ExitsClaimWhatAStopLeavesOldestFirst) {
    auto eng = engine_holding_100();
    const OrderId stop = eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 60.0, 90.0));
    const OrderId first =
        eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Sell, 30.0, 120.0));
    const OrderId second =
        eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Sell, 30.0, 130.0));
    const OrderId third =
        eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Sell, 40.0, 140.0));
    const OrderId entry = eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Buy, 50.0, 80.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 85, 95));
    EXPECT_EQ(eng.get_order(stop)->status, OrderStatus::Filled);
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 40.0);
    EXPECT_DOUBLE_EQ(eng.get_order(first)->quantity, 30.0);
    EXPECT_DOUBLE_EQ(eng.get_order(second)->quantity, 10.0);
    EXPECT_EQ(eng.get_order(third)->status, OrderStatus::Cancelled);
    EXPECT_DOUBLE_EQ(eng.get_order(entry)->quantity, 50.0);
}

TEST(TradingTest, PartialStopKeepsATargetThatStillFits) {
    auto eng = engine_holding_100();
    (void)eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 50.0, 95.0));
    const OrderId lower = eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 50.0, 85.0));
    const OrderId target =
        eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Sell, 50.0, 110.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 94, 94, 94, 94));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 50.0);
    EXPECT_EQ(eng.get_order(target)->status, OrderStatus::Working);
    EXPECT_DOUBLE_EQ(eng.get_order(target)->quantity, 50.0);
    EXPECT_EQ(eng.get_order(lower)->status, OrderStatus::Working);
    eng.on_bar(make_bar("SPY", 2024, 1, 4, 112, 112, 112, 112));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 0.0);
    EXPECT_TRUE(eng.get_open_orders().empty());
}

// A stop too large to be protective shares the position once it is cut to it, so it
// must not push out an exit that still fits.
TEST(TradingTest, OversizedStopIsCutBeforeTheExitsNextToIt) {
    auto eng = engine_holding_100();
    (void)eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 60.0, 95.0));
    const OrderId large =
        eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 130.0, 80.0));
    const OrderId target =
        eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Sell, 20.0, 120.0));
    (void)eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Buy, 50.0, 94.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 94, 94, 94, 94));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 90.0);
    EXPECT_DOUBLE_EQ(eng.get_order(large)->quantity, 90.0);
    EXPECT_TRUE(eng.get_order(large)->reduce_only);
    EXPECT_EQ(eng.get_order(target)->status, OrderStatus::Working);
    EXPECT_DOUBLE_EQ(eng.get_order(target)->quantity, 20.0);
}

// An exit executable on the same bar as the stop gives way only where they overlap.
TEST(TradingTest, StopAndMarketExitOnOneBar) {
    struct Case {
        double stop, exit, left;
    };
    for (const auto& [stop, exit, left] : {Case{50, 50, 0}, Case{50, 30, 20}, Case{100, 100, 0},
                                           Case{60, 100, 0}, Case{100, 150, -50}}) {
        for (const bool stop_first : {true, false}) {
            auto eng = engine_holding_100();
            const auto stop_order = gtc_order(OrderType::Stop, OrderSide::Sell, stop, 95.0);
            const auto exit_order = gtc_order(OrderType::Market, OrderSide::Sell, exit);
            (void)eng.submit_order(stop_first ? stop_order : exit_order);
            (void)eng.submit_order(stop_first ? exit_order : stop_order);
            eng.on_bar(make_bar("SPY", 2024, 1, 3, 94, 94, 94, 94));
            EXPECT_DOUBLE_EQ(eng.position("SPY"), left) << stop << "/" << exit << stop_first;
            EXPECT_TRUE(eng.get_open_orders().empty()) << stop << "/" << exit << stop_first;
        }
    }
}

// Prices come in order within a bar: a market order trades at the open, before a resting
// stop can trigger, and an on-close order trades after it.
TEST(TradingTest, OrdersTradeInTheOrderOfTheBarsPrices) {
    const auto run = [](const std::vector<Order>& orders) {
        BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
        eng.set_fill_model(std::make_unique<NextBarOpenFillModel>());
        (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Buy, 100.0));
        eng.on_bar(make_bar("SPY", 2024, 1, 2, 100, 100, 100, 100));
        (void)eng.get_pending_fills();
        for (const auto& order : orders) {
            (void)eng.submit_order(order);
        }
        eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 90, 92));
        std::vector<std::pair<double, double>> fills;
        for (const auto& fill : eng.get_pending_fills()) {
            fills.emplace_back(fill.quantity, fill.price);
        }
        return fills;
    };
    using Fills = std::vector<std::pair<double, double>>;
    const auto stop = gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 95.0);
    const auto market = [](double qty) {
        return gtc_order(OrderType::Market, OrderSide::Sell, qty);
    };
    EXPECT_EQ(run({stop, market(100)}), (Fills{{100, 100}}));
    EXPECT_EQ(run({stop, market(50)}), (Fills{{50, 100}, {50, 95}}));
    EXPECT_EQ(run({stop, market(200)}), (Fills{{200, 100}})); // stop and reverse at the open
    EXPECT_EQ(run({gtc_order(OrderType::MOC, OrderSide::Sell, 100.0), stop}), (Fills{{100, 95}}));
    EXPECT_EQ(run({market(30), market(20)}), (Fills{{30, 100}, {20, 100}})); // then FIFO
}

// Its own stop and target may trade earlier in the bar, but not before the entry is in.
TEST(TradingTest, OnCloseEntryFillsBeforeItsExits) {
    const auto run = [](std::unique_ptr<IFillModel> model, OrderType entry, OrderSide side) {
        BacktestExecutionEngine eng{BacktestExecutionConfig{.default_slippage_bps = 0.0}};
        eng.set_fill_model(std::move(model));
        const bool buy = side == OrderSide::Buy;
        const OrderSide exit = buy ? OrderSide::Sell : OrderSide::Buy;
        (void)eng.submit_order(gtc_order(entry, side, 100.0, buy ? 200.0 : 1.0));
        (void)eng.submit_order(gtc_order(OrderType::Stop, exit, 100.0, buy ? 95.0 : 105.0));
        (void)eng.submit_order(gtc_order(OrderType::Limit, exit, 100.0, buy ? 110.0 : 90.0));
        eng.on_bar(make_bar("SPY", 2024, 1, 2, 100, 115, 85, 100)); // touches both exits
        EXPECT_DOUBLE_EQ(eng.position("SPY"), 0.0);
        eng.on_bar(make_bar("SPY", 2024, 1, 3, 112, 112, 112, 112));
        eng.on_bar(make_bar("SPY", 2024, 1, 4, 88, 88, 88, 88));
        EXPECT_DOUBLE_EQ(eng.position("SPY"), 0.0);
    };
    for (const auto entry : {OrderType::MOC, OrderType::LOC}) {
        for (const auto side : {OrderSide::Buy, OrderSide::Sell}) {
            run(std::make_unique<CloseFillModel>(), entry, side);
            run(std::make_unique<NextBarOpenFillModel>(), entry, side);
        }
    }
}

// The same when the entry comes with the exit from an opposite position, in one order or two.
TEST(TradingTest, OnCloseReversalFillsBeforeItsExits) {
    using Orders = std::vector<std::pair<OrderType, double>>;
    for (const auto& sells :
         {Orders{{OrderType::MOC, 200.0}}, Orders{{OrderType::MOC, 100.0}, {OrderType::MOC, 100.0}},
          Orders{{OrderType::Market, 100.0}, {OrderType::MOC, 100.0}}}) {
        auto eng = engine_holding_100();
        for (const auto& [type, qty] : sells) {
            (void)eng.submit_order(gtc_order(type, OrderSide::Sell, qty));
        }
        (void)eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Buy, 100.0, 105.0));
        (void)eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Buy, 100.0, 90.0));
        eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 106, 99, 100)); // touches the stop
        eng.on_bar(make_bar("SPY", 2024, 1, 4, 88, 88, 88, 88));
        EXPECT_DOUBLE_EQ(eng.position("SPY"), 0.0);
    }
}

// An exit and an unrelated re-entry on one close: the exit still gives way to the stop.
TEST(TradingTest, OnCloseExitDoesNotCloseAnOnCloseEntry) {
    auto eng = engine_holding_100();
    eng.set_fill_model(std::make_unique<NextBarOpenFillModel>());
    (void)eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 95.0));
    (void)eng.submit_order(gtc_order(OrderType::MOC, OrderSide::Sell, 100.0));
    (void)eng.submit_order(gtc_order(OrderType::MOC, OrderSide::Buy, 100.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 90, 92));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 100.0);
}

/// Fills at the close, at most 100 a bar.
class CappedFillModel : public CloseFillModel {
public:
    auto simulate_fill(const Order& order, const BarEvent& bar, double slippage_bps,
                       double half_spread_bps) -> std::optional<Fill> override {
        auto fill = CloseFillModel::simulate_fill(order, bar, slippage_bps, half_spread_bps);
        if (fill) {
            fill->quantity = std::min(fill->quantity, 100.0);
        }
        return fill;
    }
};

TEST(TradingTest, PartlyFilledOversizedStopIsCutOnce) {
    auto eng = engine_holding_100();
    eng.set_fill_model(std::make_unique<CappedFillModel>());
    (void)eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 20.0, 95.0));
    const OrderId large =
        eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 150.0, 94.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 90, 92));
    EXPECT_DOUBLE_EQ(eng.get_order(large)->quantity, 130.0);
    eng.on_bar(make_bar("SPY", 2024, 1, 4, 92, 92, 92, 92));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), -50.0);
}

// An oversized stop and an exit are cut separately even if one trades on the stop's own bar.
TEST(TradingTest, OversizedStopAndExitAreCutSeparatelyWithinABar) {
    auto eng = engine_holding_100();
    (void)eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 50.0, 95.0));
    (void)eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 120.0, 94.0));
    const OrderId target =
        eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Sell, 100.0, 120.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 90, 90));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), -20.0);
    EXPECT_DOUBLE_EQ(eng.get_order(target)->quantity, 50.0);

    auto other = engine_holding_100();
    (void)other.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 50.0, 95.0));
    const OrderId large =
        other.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 200.0, 88.0));
    (void)other.submit_order(gtc_order(OrderType::MOC, OrderSide::Sell, 100.0));
    other.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 90, 92));
    EXPECT_DOUBLE_EQ(other.position("SPY"), 0.0);
    EXPECT_DOUBLE_EQ(other.get_order(large)->quantity, 150.0);
}

// Cutting an oversized stop does not stand in for cutting an exit that no longer fits.
TEST(TradingTest, OversizedStopDoesNotShieldATargetThatNoLongerFits) {
    auto eng = engine_holding_100();
    (void)eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 50.0, 95.0));
    const OrderId large =
        eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 200.0, 88.0));
    const OrderId target =
        eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Sell, 100.0, 120.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 94, 94, 94, 94));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 50.0);
    EXPECT_DOUBLE_EQ(eng.get_order(target)->quantity, 50.0);
    EXPECT_DOUBLE_EQ(eng.get_order(large)->quantity, 150.0); // cut by what the stop closed
    eng.on_bar(make_bar("SPY", 2024, 1, 4, 121, 121, 121, 121));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 0.0);
}

// A target resting next to both is judged once the bar is over.
TEST(TradingTest, ExitThatFillsOnTheStopsBarIsNotCutForARestingTarget) {
    auto eng = engine_holding_100();
    const OrderId target =
        eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Sell, 50.0, 110.0));
    (void)eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 50.0, 95.0));
    (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Sell, 50.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 94, 94, 94, 94));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 0.0);
    EXPECT_EQ(eng.get_order(target)->status, OrderStatus::Cancelled);
}

TEST(TradingTest, StopSurvivesAPositionThatOnlyTouchesZero) {
    auto eng = engine_holding_100();
    const OrderId stop = eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 90.0));
    // Through zero and out on the other side, then back.
    (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Sell, 150.0));
    (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Buy, 150.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 100, 100));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 100.0);
    EXPECT_EQ(eng.get_order(stop)->status, OrderStatus::Working);
    eng.on_bar(make_bar("SPY", 2024, 1, 4, 89, 89, 89, 89));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 0.0);
}

TEST(TradingTest, StopThatFindsNoPositionNeitherFillsNorArms) {
    auto eng = engine_holding_100();
    (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Sell, 100.0));
    const OrderId stop = eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 90.0));
    (void)eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Buy, 100.0, 100.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 85, 100)); // touched while flat
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 100.0);
    eng.on_bar(make_bar("SPY", 2024, 1, 4, 100, 100, 100, 100));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 100.0); // guards the new position from scratch
    EXPECT_FALSE(eng.get_order(stop)->stop_triggered);
    EXPECT_DOUBLE_EQ(eng.get_order(stop)->quantity, 100.0);
    eng.on_bar(make_bar("SPY", 2024, 1, 5, 89, 89, 89, 89));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 0.0);
}

TEST(TradingTest, StopEndsWithItsPosition) {
    for (const double exit : {100.0, 130.0}) {
        auto eng = engine_holding_100();
        const OrderId stop =
            eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 90.0));
        (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Sell, exit));
        eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 100, 100));
        EXPECT_EQ(eng.get_order(stop)->status, OrderStatus::Cancelled) << exit;
    }
}

// A partly filled stop goes on covering whatever the position grows back to.
TEST(TradingTest, PartialFillDoesNotShrinkAStopsCover) {
    auto eng = engine_holding_100();
    const OrderId stop = eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 90.0));
    (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Sell, 60.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 100, 100));
    eng.set_fill_model(std::make_unique<ChunkFillModel>(10.0));
    eng.on_bar(make_bar("SPY", 2024, 1, 4, 89, 89, 89, 89));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 30.0);
    EXPECT_DOUBLE_EQ(eng.get_order(stop)->quantity, 100.0);
    EXPECT_DOUBLE_EQ(eng.get_order(stop)->filled_quantity, 10.0);
}

TEST(TradingTest, EnlargedStopIsNoLongerProtective) {
    auto eng = engine_holding_100();
    const OrderId stop = eng.submit_order(gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 90.0));
    ASSERT_TRUE(eng.modify_order(stop, 150.0, std::nullopt));
    EXPECT_FALSE(eng.get_order(stop)->reduce_only);
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 85, 95));
    EXPECT_DOUBLE_EQ(eng.position("SPY"), -50.0);
}

TEST(TradingTest, FokStopIsFilledForTheRemainingPosition) {
    auto eng = engine_holding_100();
    auto order = gtc_order(OrderType::Stop, OrderSide::Sell, 100.0, 100.0);
    order.tif = TimeInForce::FOK;
    (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Sell, 40.0));
    const OrderId stop = eng.submit_order(order);
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 100, 100));
    EXPECT_EQ(eng.get_order(stop)->status, OrderStatus::Filled);
    EXPECT_DOUBLE_EQ(eng.position("SPY"), 0.0);
}

TEST(TradingTest, ChangedSymbolsAreReportedOnceForEveryKindOfChange) {
    BacktestExecutionEngine eng;
    auto drain = [&] {
        std::vector<std::string> symbols;
        eng.drain_changed_symbols([&](const std::string& s) { symbols.push_back(s); });
        return symbols;
    };
    const std::vector<std::string> spy = {"SPY"};
    const OrderId id = eng.submit_order(gtc_order(OrderType::Limit, OrderSide::Buy, 10.0, 50.0));
    (void)eng.submit_order(make_limit_order("SPY", OrderSide::Buy, 10.0, 50.0)); // Day
    EXPECT_EQ(drain(), spy);
    EXPECT_TRUE(drain().empty());
    EXPECT_TRUE(eng.modify_order(id, 20.0, std::nullopt));
    EXPECT_EQ(drain(), spy);
    eng.on_bar(make_bar("SPY", 2024, 1, 2, 100, 100, 100, 100));
    EXPECT_TRUE(drain().empty());             // nothing traded
    eng.set_time(make_timestamp(2024, 1, 3)); // the Day order expires
    EXPECT_EQ(drain(), spy);
    EXPECT_TRUE(eng.cancel_order(id));
    EXPECT_EQ(drain(), spy);
    (void)eng.submit_order(gtc_order(OrderType::Market, OrderSide::Buy, 10.0));
    (void)drain();
    eng.on_bar(make_bar("SPY", 2024, 1, 3, 100, 100, 100, 100)); // fill
    EXPECT_EQ(drain(), spy);
    for (const TimeInForce tif : {TimeInForce::IOC, TimeInForce::FOK}) {
        Order order = make_limit_order("SPY", OrderSide::Buy, 10.0, 50.0);
        order.tif = tif;
        const OrderId killed = eng.submit_order(order);
        (void)drain();
        eng.on_bar(make_bar("SPY", 2024, 1, 4, 100, 100, 100, 100)); // killed without a fill
        EXPECT_EQ(eng.get_order(killed)->status, OrderStatus::Cancelled);
        EXPECT_EQ(drain(), spy);
    }
}

} // namespace
