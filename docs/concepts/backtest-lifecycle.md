# Backtest Lifecycle

This guide walks through the complete lifecycle of a backtest, from initialization to final statistics.

## Overview

The backtest engine orchestrates:
1. Data feeds (historical market data)
2. Strategy execution (user-defined trading logic)
3. Execution simulation (order matching and fills)
4. Risk management (pre-trade checks and active monitoring)
5. Portfolio tracking (positions, P&L, NAV)

## Lifecycle Stages

### 1. Initialization

```
BacktestConfig loaded
    ├── start_date, end_date
    ├── initial_capital, base_currency
    ├── execution config (slippage, commission)
    └── risk config (limits, policies)

Portfolio created
    └── initial cash deposited

Components connected
    ├── IDataFeed (historical data)
    ├── IFXRateProvider (currency conversion)
    ├── IRiskEngine (risk limits)
    └── IStrategy[] (trading strategies)

BacktestEngine.run() called
    ├── All state of an earlier run cleared
    ├── First bar read ahead (listing status for on_start() orders)
    └── Strategy.on_start() invoked for each strategy
```

`start_date` and `end_date` are UTC calendar dates and both inclusive. Bars dated
outside them are dropped and counted in `out_of_range_bars_dropped`, so give
indicators their warm-up by starting earlier. A null `ql::Date()` leaves that side
open.

No symbol has a price before the first batch. If a limit on value applies, orders
submitted from `on_start()` (or on the first `on_trading_day_start()`) are therefore
rejected unless they are buys with a limit price; see
[Unknown values](#unknown-values).

### 2. Main Loop (Per Batch)

Bars that share a timestamp are one market observation and are processed as one
batch, so nothing ever sees a half-updated book. A symbol repeated at the same
timestamp starts a new batch. Bars older than the last batch are dropped
(`out_of_order_bars_dropped`).

```
1. Clock set to the batch timestamp
   └── On a new UTC day, Day orders of earlier sessions expire (every symbol)

2. If this is the first batch or a new UTC day
   ├── Previous day's return sampled (not on the first batch)
   ├── RiskEngine.begin_trading_day(NAV)
   └── Overnight borrow fees charged on shorts, at the last mark

3. Delistings that are due
   └── Orders cancelled, position settled at the last mark, on_fill() called

4. Bars outside their symbol's listing window dropped
   └── Nothing left and no fee or settlement: on to the next batch

5. Strategy.on_trading_day_start(date), once per day, the first day included

6. Whole batch marked at bar.close, then matched against working orders

7. All fills booked, then Strategy.on_fill(fill) for each

8. NAV computed; it holds for the rest of the batch

9. RiskEngine.monitor_at_nav(...) → actions (see Risk Engine Modes)
   └── Strategy.on_risk_action(action) before each is carried out

10. Strategy.on_bar(bar) for every bar of the batch
    └── submit_order(): gates and pre-trade check run at once; an accepted order
        can fill from the symbol's next bar on

11. High-water mark and drawdown updated
```

A fill price is not a mark: positions are always valued at the last close, so the
cost of a fill (slippage and spread) is in NAV from the batch it happens in.

**Non-finite data.** A NaN or infinite close marks nothing, and a bar without the
prices its fill model needs fills nothing; the last finite price stays in force, also
for borrow fees and delistings. Strategies still receive the bar. Nothing else tells
that a price has gone stale: check `non_finite_closes` in the result, or
`Position::last_updated` during the run. An FX rate that is not positive and finite is
replaced by the last valid one the engine asked for, which may be older than the
provider's own last valid rate; a pair never asked for before its gap has no value, so
orders that need it are rejected.

### 3. Completion

```
Strategy.on_finish(ctx) called for each strategy

Calculate BacktestResult statistics:
    ├── Returns (total, annualized, CAGR)
    ├── Risk-adjusted (Sharpe, Sortino, Calmar)
    ├── Drawdown (max, avg, duration)
    ├── Trade stats (win rate, profit factor, avg P&L)
    ├── Risk stats (breaches, rejections, liquidations)
    └── Data stats (bars dropped, bars without a finite close, delistings, borrow fees)

Return BacktestResult
```

## Key Components

### StrategyContext

The context object passed to strategy callbacks:

```cpp
struct StrategyContext {
    const Portfolio& portfolio;        // Current portfolio state
    const IFXRateProvider& fx;         // FX rate provider
    Timestamp current_time;            // Current simulation time
    ql::Date current_date;             // Current date (QuantLib)

    // Order submission functions
    std::function<OrderId(Order)> submit_order;
    std::function<bool(OrderId)> cancel_order;
    std::function<vector<Order>()> get_open_orders;
};
```

### Strategy Callbacks

| Callback | When Called | Typical Use |
|----------|-------------|-------------|
| `on_start(ctx)` | Backtest start | Initialize state |
| `on_trading_day_start(date, ctx)` | First batch of each day | Daily rebalancing |
| `on_fill(fill, ctx)` | Order filled or position settled at delisting | Update internal state |
| `on_risk_action(event, ctx)` | Risk engine acts on a breach | Adjust |
| `on_bar(bar, ctx)` | Each bar | Analyze, submit orders |
| `on_finish(ctx)` | Backtest end | Cleanup, logging |

`IStrategy` also declares `on_init`, `on_tick`, `on_order_rejected`,
`on_order_cancelled`, `on_risk_breach` and `on_trading_day_end`. The engine never
calls these. A rejected order is reported by `submit_order()` returning `OrderId{0}`
and counted in `orders_rejected`.

### Order Flow

```
Strategy                    Risk                    Execution
   │                          │                          │
   ├── submit_order(order) ──►│                          │
   │                          ├── check_pre_trade()      │
   │◄── OrderId{0} ───────────│    [If rejected]         │
   │                          │                          │
   │                          │    [Allowed or reduced]  │
   │                          │────── submit() ─────────►│
   │◄── OrderId ──────────────│──────────────────────────│
   │                          │                          │
   │                          │    [On a later bar]      │
   │◄── on_fill(fill) ────────│──────────────────────────│
```

Before the risk check an order is rejected if it is malformed (quantity not positive
and finite, a price that is not finite, a Limit/LOC/StopLimit without a limit price, a
Stop/StopLimit without a stop price), if its time in force is `GTD` or `OPG` (not
supported), if its symbol is not listed, or if it would short a hard-to-borrow symbol.

### Order of Execution Within a Bar

A symbol's orders execute in three groups: market orders, then limit and stop orders, then
`MOC` and `LOC` exits. Within each group, the oldest goes first. With `NextBarOpenFillModel`, a
market exit therefore trades at the open even if an older stop triggers later in the bar.

This only approximates the order of prices within the bar:

- Limit and stop orders execute oldest first, even if a newer one could already trade at the
  open.
- `MOC` and `LOC` orders count as exits only if all of them together, buys and sells, do no
  more than close the position that the market orders leave. Otherwise they all belong to the second
  group, so that a stop and target submitted after the entry cannot trade before it. The stop
  and target can then trade on the entry's own bar, at prices from before the close. Submit
  them on the next bar to avoid that.
- Limit and stop orders are not considered in that decision. If a limit exit fills on the bar
  on which an on-close order was meant to close the same position, the on-close order opens the
  opposite one, and a stop and target submitted for it may trade first. If a limit order opens
  the position that an on-close order is to close on the same bar, submit the entry first, then
  the stop, then the on-close exit. Cancel the other exits of a position before reversing it.

### Protective Stops

A resting `Stop` or `StopLimit` order on the opposite side of the open position and no
larger than it is a *protective stop*. It becomes one at submission, or when the entry
it was submitted with fills. A protective stop can only close:

- It trades at most the position that is open at that moment. If there is none, it
  neither fills nor arms.
- It shares the position with every other exit. What it closes is taken off the other
  working orders on its side, but only where they no longer fit into the position. An
  exit that comes up for execution later on the same bar gives way at once. The rest are
  settled after the bar: exits claim the remaining position oldest first, and what finds
  none left is cut. A stop too large to be protective is cut separately, by what the
  other stop closed and never below the position. Once it fits, it is protective.
- It lasts as long as the position. After a bar that leaves no position on its side it
  is cancelled, without a callback; a position that only touches zero within a bar keeps
  its stops. **Re-submit the stop when you re-enter on a later bar.** The same goes for
  the second leg of a breakout straddle, which protects the first once that has filled.

For example, long 100 with a stop for 50 and targets for 50 and 30: after the stop has
filled, the first target still fits and stays, the second is cancelled.

Positions, and so protective stops, are **per symbol, not per strategy**. If one
strategy is long and another means to enter a short in the same symbol through a sell
stop, that stop protects the long instead, and what it closes can be taken off the first
strategy's exits. Trade a symbol from one strategy only if this matters.

So a stop never stands in the way of an exit, and neither stop plus exit nor stop plus
take-profit can open the opposite position, even when both are executable on one bar.

Everything else is an ordinary order that counts in full:

- A stop larger than the position (stop and reverse) counts as opening the excess.
- Two exits that are not stops, such as a resting take-profit and a market sell of the
  same shares, count as an exit and a new short. Cancel the first if a short limit
  leaves no room for the second.

### Risk Engine Modes

The risk engine operates in two modes simultaneously:

**Mode 1: Pre-Trade Approval (Passive)**
- Every order is checked before it is accepted: Allow, Reduce, or Reject
- An order that only shrinks a position is never blocked by an exposure or loss limit

**Mode 2: Active Monitoring (Active)**
- The risk engine sees the portfolio after every batch
- It can liquidate the book, halt trading, or have working orders cancelled

#### Working orders

A working order may or may not fill, so limits are checked against the worst outcome.
Each symbol counts as a range from `position - sells` to `position + buys`:

| Measure | Taken at |
|---------|----------|
| Gross, leverage, sector, currency | the end with the larger absolute value |
| Net | all upper ends (for a buy), all lower ends (for a sell); an end that merely closes a position counts at its current size |
| Long / short | upper ends above zero / lower ends below zero |

At unchanged prices no combination of fills, in any order, then takes gross, long, short,
sector or currency exposure past its limit. Protective stops need no room in any of
them, as they only close.

**Net exposure is different**, because closing orders are never blocked and closing one
leg of a hedge widens it. Each order is checked as if working orders that close a position do
not fill, so the limit holds for every fill that opens or enlarges a position until one of
them does. Fills that close one can take net past the limit, by no more than the value
they close: closing longs towards net short, closing shorts towards net long. Suppose
the book is long 90,000 and short 90,000 under a net limit of 20,000, and the stop on
the long leg fills. Net is then -90,000, and up to -110,000 if orders accepted earlier
fill as well. The engine does not trade to repair this. It rejects orders that would
push net further out and accepts those that bring it back. To keep a hedge balanced,
close the other leg in `on_fill()`.

#### Unknown values

Limits on value (notional, concentration, gross, net, long, short, leverage, sector,
currency) need a price. An order that adds risk is rejected while such a limit applies
and its symbol has never had a price, unless it is a buy with a limit price, which is
then valued at that limit. The same goes for an unknown NAV or an unknown value of the
rest of the book. Reducing orders still pass.

### Loss Limits

**Daily loss** (`max_daily_loss_pct`): NAV after a batch against NAV at the start of
the UTC day. On a breach the strategy gets an `Alert`, and only reducing orders are
accepted until the next day. Working orders are cut down to what can only close the open
positions: entries are cancelled, exits claim the position oldest first and are cut where
they exceed it, and a stop larger than the position (say, sized for an add-on that is now
cancelled) is reduced to it. Protective stops stay as they are.

**Drawdown** (`max_drawdown_pct`): the liquidation sequence.

```
1. Monitoring detects the breach and the risk engine enters the Liquidating state
2. Every symbol held is locked and a GTC market order generated to close it
3. Strategy notified via on_risk_action()
4. ALL other working orders are cancelled, in every symbol
5. The generated orders are submitted. They go through the pre-trade check too, but
   symbol locks and limits do not apply to them; strategies cannot cancel them
6. Until the end of the liquidation only orders that reduce a position in a symbol
   that is not locked are accepted
7. Once every locked symbol is flat the state returns to Normal, and drawdown is
   measured from the NAV at that point instead of the old high
```

Two special cases. If the book is already flat when the limit is breached, there is
nothing to liquidate: the strategy gets an `Alert` and drawdown restarts from the
current NAV. If NAV is not positive and the book is flat, trading halts for the rest of
the run and all working orders are cancelled.

## Multi-Currency Flow

For multi-currency portfolios:

```
1. Each position has a currency (Position.currency)
2. Cash held per currency (Portfolio.cash_by_currency())
3. Fills settle in instrument's currency
4. NAV calculation:
   └── Sum: fx.convert(position_value, pos.currency, base_currency)
5. Risk limits can be per-currency or in base currency
```

## Data Feed Considerations

For mixed-frequency data (e.g., 5-minute rates, daily equity):

- Events arrive ordered by timestamp across all symbols
- The engine does not track data freshness. Compare `ctx.current_time` with the
  timestamp of the last bar you saw for a symbol, or with `Position::last_updated`
- Stale data shouldn't drive trading decisions
- The engine does not advance the FX provider either: a provider with time-varying
  rates has to be told the time by its owner, e.g. from `on_bar()`

## Example Strategy

```cpp
class SimpleMAStrategy : public IStrategy {
public:
    auto name() const -> string override { return "SimpleMA"; }
    auto id() const -> string override { return "simple_ma"; }

    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        if (bar.symbol != target_symbol_) return;

        prices_.push_back(bar.close);
        if (prices_.size() < lookback_) return;

        double ma = calculate_ma();
        auto pos = ctx.portfolio.position(target_symbol_);
        double qty = pos ? pos->quantity : 0.0;

        if (bar.close > ma && qty == 0) {
            // Buy signal
            double shares = std::floor(ctx.portfolio.nav(ctx.fx) * 0.1 / bar.close);
            auto order = make_market_order(target_symbol_, OrderSide::Buy, shares, id());
            ctx.submit_order(order);
        } else if (bar.close < ma && qty > 0) {
            // Sell signal
            auto order = make_market_order(target_symbol_, OrderSide::Sell, qty, id());
            ctx.submit_order(order);
        }
    }

private:
    string target_symbol_;
    vector<double> prices_;
    size_t lookback_;
    // ...
};
```

## Performance Metrics Calculated

| Metric | Formula |
|--------|---------|
| Total Return | (final_nav - initial_nav) / initial_nav |
| Sharpe Ratio | mean(daily_returns) / std(daily_returns) * sqrt(252) |
| Max Drawdown | max((high_water_mark - nav) / high_water_mark) |
| Win Rate | winning_trades / total_trades |
| Profit Factor | sum(winners) / abs(sum(losers)) |
