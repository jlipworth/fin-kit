/// @file backtest-engine.cppm
/// @brief Backtest engine implementation
///
/// The main backtest engine that orchestrates data feed, strategy,
/// execution, and risk management.

module;

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <ql/quantlib.hpp>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <uuid/uuid.h>
#include <vector>

export module finkit.backtest:engine;

import :types;
import :strategy;
import finkit.types;
import finkit.trading;
import finkit.risk;
import finkit.stats;

export namespace finkit::backtest {

using std::make_unique;
using std::string;
using std::unique_ptr;
using std::vector;

namespace ql = QuantLib;
namespace stats = finkit::stats;

using finkit::risk::IFXRateProvider;
using finkit::risk::IRiskEngine;
using finkit::risk::LastValidFXProvider;
using finkit::risk::RiskDecision;
using finkit::risk::StandardRiskEngine;
using finkit::risk::StaticFXProvider;
using finkit::trading::BacktestExecutionConfig;
using finkit::trading::BacktestExecutionEngine;
using finkit::trading::BarEvent;
using finkit::trading::Fill;
using finkit::trading::IFillModel;
using finkit::trading::Order;
using finkit::trading::OrderId;
using finkit::trading::Position;
using finkit::trading::Timestamp;
using finkit::types::Currency;

// ============================================================================
// Data Feed Interface
// ============================================================================

class IDataFeed {
public:
    virtual ~IDataFeed() = default;

    [[nodiscard]] virtual auto next() -> std::optional<BarEvent> = 0;
    [[nodiscard]] virtual auto has_more() const -> bool = 0;
    [[nodiscard]] virtual auto current_time() const -> Timestamp = 0;
    virtual void reset() = 0;
};

/// Simple in-memory data feed for testing
class InMemoryDataFeed : public IDataFeed {
public:
    void add_bar(const BarEvent& bar) { bars_.push_back(bar); }

    void add_bars(const vector<BarEvent>& bars) {
        bars_.insert(bars_.end(), bars.begin(), bars.end());
    }

    [[nodiscard]] auto next() -> std::optional<BarEvent> override {
        if (index_ >= bars_.size())
            return std::nullopt;
        return bars_[index_++];
    }

    [[nodiscard]] auto has_more() const -> bool override { return index_ < bars_.size(); }

    [[nodiscard]] auto current_time() const -> Timestamp override {
        if (index_ > 0 && index_ <= bars_.size()) {
            return bars_[index_ - 1].timestamp;
        }
        return Timestamp{};
    }

    void reset() override { index_ = 0; }

private:
    vector<BarEvent> bars_;
    size_t index_{0};
};

} // namespace finkit::backtest

// Pre-trade view of the book (not exported).
namespace finkit::backtest::detail {

using std::map;
using std::optional;
using std::string;

using finkit::risk::IFXRateProvider;
using finkit::risk::IRiskEngine;
using finkit::risk::ProjectedBook;
using finkit::risk::SymbolExposure;
using finkit::trading::BacktestExecutionEngine;
using finkit::trading::Order;
using finkit::trading::OrderSide;
using finkit::trading::Position;
using finkit::types::Currency;

/// The positions, prices and working orders of a run as one ProjectedBook. Brought up
/// to date on demand from the symbols that the portfolio and the execution engine
/// report as changed, so it can neither go stale nor cost a pass over the book per
/// order. Runs without portfolio-level limits never build it.
class WorkingBook {
public:
    WorkingBook(Portfolio& portfolio, BacktestExecutionEngine& execution,
                const IRiskEngine& risk_engine,
                const map<string, finkit::risk::InstrumentRiskInfo>& instruments,
                ProjectedBook& book)
        : portfolio_(portfolio), execution_(execution), risk_engine_(risk_engine),
          instruments_(instruments), book_(book) {}

    /// What the working orders in `symbol` could make of its position.
    [[nodiscard]] auto exposure(const string& symbol) const -> SymbolExposure {
        SymbolExposure result;
        result.currency = currency(symbol);
        const Position* held = portfolio_.find_position(symbol);
        if (held != nullptr) {
            result.position = held->quantity;
        }
        double highest_limit = 0.0;
        bool capped = true; // every order is a buy with a limit price
        execution_.visit_open_orders(symbol, [&](const Order& open) {
            if (!open.reduce_only) {
                (open.side == OrderSide::Buy ? result.buys : result.sells) +=
                    open.quantity - open.filled_quantity;
            }
            capped = capped && open.side == OrderSide::Buy && open.limit_price.has_value();
            highest_limit = std::max(highest_limit, std::abs(open.limit_price.value_or(0.0)));
        });
        if (const double last = portfolio_.last_price(symbol); last != 0.0) {
            result.price = std::abs(last);
        } else if (held != nullptr && !held->is_flat()) {
            result.price = std::abs(held->market_price); // worthless, or never marked
        } else if (capped && highest_limit > 0.0) {
            result.price = highest_limit;
        }
        return result;
    }

    [[nodiscard]] auto projected() const -> const ProjectedBook& {
        auto refresh = [this](const string& symbol) {
            const auto* info = risk_engine_.instrument_info(symbol);
            SymbolExposure current = exposure(symbol);
            if (info != nullptr) {
                current.currency = info->currency;
            }
            book_.set(symbol, info != nullptr ? info->sector : string{}, current);
        };
        portfolio_.drain_changed_symbols(refresh);
        execution_.drain_changed_symbols(refresh);
        return book_;
    }

    [[nodiscard]] auto portfolio() const -> const Portfolio& { return portfolio_; }

private:
    [[nodiscard]] auto currency(const string& symbol) const -> Currency {
        auto it = instruments_.find(symbol);
        return it != instruments_.end() ? it->second.currency : portfolio_.base_currency();
    }

    Portfolio& portfolio_;
    BacktestExecutionEngine& execution_;
    const IRiskEngine& risk_engine_;
    const map<string, finkit::risk::InstrumentRiskInfo>& instruments_;
    ProjectedBook& book_;
};

/// The portfolio as it may stand once working orders have filled, for checking one
/// new order. Without it, orders submitted before any of them fills would each
/// pass the limits alone and exceed them together.
///
/// A working order may never fill, so it is only counted where it adds risk and never
/// relied on to make room. position() of the new order's symbol is the end of the
/// symbol's range that the order pushes further out: orders on the same side are
/// counted, opposite ones are not, so a second sell of the same shares is seen as a
/// new short. (A new protective stop can only close, and is judged against the actual
/// position.) projected_book() has the ranges of all other symbols.
///
/// Cash, NAV and prices are the current ones. Valid only while neither the portfolio
/// nor the working orders change.
class ProjectedPortfolio : public finkit::risk::IPortfolio {
public:
    ProjectedPortfolio(const WorkingBook& working, const Order& order, bool protective)
        : working_(working), actual_(working.portfolio()), order_(order), protective_(protective) {}

    [[nodiscard]] auto position(const string& symbol) const -> optional<Position> override {
        const SymbolExposure range = working_.exposure(symbol);
        const Position* held = actual_.find_position(symbol);
        Position projected;
        if (held != nullptr) {
            projected = *held;
        }
        projected.symbol = symbol;
        projected.currency = range.currency;
        projected.market_price = range.price.value_or(0.0);
        if (symbol != order_.symbol) {
            projected.quantity = larger_end(range);
        } else if (!protective_) {
            projected.quantity += order_.side == OrderSide::Buy ? range.buys : -range.sells;
        }
        // In a symbol never priced, only the order's own limit can cap what it pays; the
        // highest one working caps what all of them do.
        if (symbol == order_.symbol && actual_.last_price(symbol) == 0.0 &&
            projected.market_price != 0.0) {
            const bool capped = order_.side == OrderSide::Buy && order_.limit_price;
            projected.market_price =
                capped ? std::max(projected.market_price, std::abs(*order_.limit_price)) : 0.0;
        }
        return projected;
    }

    /// For risk engines that look at positions only: the order's symbol as position()
    /// has it, every other one at whichever end of its range is the larger |position|.
    /// Built on first use.
    [[nodiscard]] auto positions() const -> const map<string, Position>& override {
        if (!positions_) {
            positions_ = actual_.positions();
            working_.projected().visit([&](const string& symbol, const SymbolExposure& range) {
                Position& projected = (*positions_)[symbol];
                projected.symbol = symbol;
                projected.currency = range.currency;
                projected.market_price = range.price.value_or(0.0);
                projected.quantity = larger_end(range);
            });
            if (auto own = positions_->find(order_.symbol); own != positions_->end()) {
                own->second = *position(order_.symbol);
            }
        }
        return *positions_;
    }

    [[nodiscard]] auto projected_book() const -> const ProjectedBook* override {
        return &working_.projected();
    }

    [[nodiscard]] auto nav(const IFXRateProvider& fx) const -> double override {
        return actual_.nav(fx);
    }
    [[nodiscard]] auto cash(Currency ccy) const -> double override { return actual_.cash(ccy); }
    [[nodiscard]] auto high_water_mark() const -> double override {
        return actual_.high_water_mark();
    }
    [[nodiscard]] auto base_currency() const -> Currency override {
        return actual_.base_currency();
    }
    [[nodiscard]] auto last_price(const string& symbol) const -> double override {
        return actual_.last_price(symbol);
    }

private:
    [[nodiscard]] static auto larger_end(const SymbolExposure& range) -> double {
        const double upper = range.position + range.buys;
        const double lower = range.position - range.sells;
        return std::abs(lower) > std::abs(upper) ? lower : upper;
    }

    const WorkingBook& working_;
    const Portfolio& actual_;
    const Order& order_;
    bool protective_;
    mutable optional<map<string, Position>> positions_;
};

} // namespace finkit::backtest::detail

export namespace finkit::backtest {

// ============================================================================
// Backtest Engine
// ============================================================================

/// Event loop: bars sharing a timestamp are processed as one batch. The whole
/// batch is marked and matched against working orders before risk monitoring,
/// drawdown tracking and strategy callbacks run, so none of them ever sees a
/// half-updated book (e.g. one leg of a hedged pair repriced without the other).
/// A symbol repeated at the same timestamp starts a new batch.
///
/// Non-finite market data stops at the edge: a NaN or infinite price neither marks a
/// position nor fills an order, and an FX rate that is not positive and finite is
/// replaced by the last one that was. Strategies still receive such bars.
class BacktestEngine {
public:
    explicit BacktestEngine(BacktestConfig config)
        : config_(std::move(config)), portfolio_(config_.base_currency),
          fx_provider_(make_unique<LastValidFXProvider>(make_unique<StaticFXProvider>())),
          risk_engine_(make_unique<StandardRiskEngine>(config_.risk)),
          execution_engine_(
              BacktestExecutionConfig{.default_slippage_bps = config_.slippage_bps,
                                      .commission_per_share = config_.commission_per_share,
                                      .commission_pct = config_.commission_pct,
                                      .half_spread_bps = config_.half_spread_bps}) {
        fund_portfolio();
    }

    // Setup
    void set_data_feed(unique_ptr<IDataFeed> feed) { data_feed_ = std::move(feed); }

    void add_strategy(unique_ptr<IStrategy> strategy) {
        strategies_.push_back(std::move(strategy));
    }

    void set_fx_provider(unique_ptr<IFXRateProvider> fx) {
        fx_provider_ = make_unique<LastValidFXProvider>(std::move(fx));
    }

    void set_risk_engine(unique_ptr<IRiskEngine> risk) { risk_engine_ = std::move(risk); }

    /// How orders fill against bars (default: CloseFillModel).
    void set_fill_model(unique_ptr<IFillModel> model) {
        execution_engine_.set_fill_model(std::move(model));
    }

    /// Run the backtest. Every run starts from the configured initial capital with
    /// an empty book; strategies are told to start over through on_start().
    auto run() -> BacktestResult {
        reset_run_state();
        result_.run_id = generate_run_id();
        result_.start_date = config_.start_date;
        result_.end_date = config_.end_date;

        if (!data_feed_) {
            return result_;
        }

        // Initialize strategy context
        auto submit_order_fn = [this](Order order) -> OrderId {
            // Only the risk engine may mark an order as a forced liquidation.
            order.is_risk_liquidation = false;
            return submit_order(std::move(order));
        };
        auto cancel_order_fn = [this](OrderId id) -> bool {
            auto order = execution_engine_.get_order(id);
            if (order && order->is_risk_liquidation) {
                return false; // strategies cannot call off a forced liquidation
            }
            return execution_engine_.cancel_order(id);
        };
        auto get_open_orders_fn = [this]() -> vector<Order> {
            return execution_engine_.get_open_orders();
        };

        StrategyContext ctx{.portfolio = portfolio_,
                            .fx = *fx_provider_,
                            .current_time = Timestamp{},
                            .current_date = config_.start_date,
                            .submit_order = submit_order_fn,
                            .cancel_order = cancel_order_fn,
                            .get_open_orders = get_open_orders_fn};

        // Read ahead to the first bar: on_start() orders are judged by the listing
        // status at the time they first could trade.
        data_feed_->reset();
        pending_bar_ = next_bar_in_range();

        // Call strategy on_start
        for (auto& strategy : strategies_) {
            strategy->on_start(ctx);
        }

        // Initialize high water mark
        double initial_nav = portfolio_.nav(*fx_provider_);
        portfolio_.update_high_water_mark(initial_nav);

        // Daily-return sampling state: prev_nav is the NAV at the last sampled
        // day boundary; day_has_bars marks that at least one batch was processed
        // since, so the day contributes exactly one return sample. current_nav is
        // the NAV after the latest batch.
        double prev_nav = initial_nav;
        double current_nav = initial_nav;
        bool day_has_bars = false;

        // Main loop
        ql::Date prev_date = config_.start_date;
        bool first_batch = true;
        bool day_start_due = false; // on_trading_day_start not yet called for this day
        vector<BarEvent> batch;
        vector<Fill> fills;

        while (next_batch(batch)) {
            const Timestamp now = last_bar_time_;
            ctx.current_time = now;

            const ql::Date current_date = to_ql_date(now);
            ctx.current_date = current_date;
            // Also expires Day orders of earlier sessions, before anything below can
            // see them.
            execution_engine_.set_time(now);

            const bool new_day = current_date != prev_date;
            if (new_day && day_has_bars) {
                // Day boundary: the previous day's NAV is final, so record its
                // return. Returns are sampled per CALENDAR DAY (not per bar):
                // sampling every bar of a multi-symbol/intraday feed and then
                // annualizing with sqrt(252) systematically distorted Sharpe.
                sample_daily_return(prev_nav, current_nav);
                day_has_bars = false;
            }
            if (new_day || first_batch) {
                // Before accrual, so overnight fees count toward the new day's loss.
                risk_engine_->begin_trading_day(current_nav, now);
                first_batch = false;
                day_start_due = true;
            }

            // Account events that can move NAV without any tradeable bar.
            bool account_event = false;
            if (new_day) {
                // Accrue overnight borrow on short positions before marking the new
                // day, so fees use each short's last-marked (previous-day) value.
                account_event |= accrue_borrow_costs(prev_date, current_date);
                prev_date = current_date;
            }

            // Process delistings whose delist time engine time has now passed.
            account_event |= process_delistings(now, ctx);

            // Universe filter: drop bars for symbols outside their listing window.
            if (!config_.listing_windows.empty()) {
                result_.inactive_symbol_bars_dropped += static_cast<int>(std::erase_if(
                    batch, [&](const BarEvent& bar) { return !symbol_active(bar.symbol, now); }));
            }
            if (batch.empty() && !account_event) {
                continue;
            }

            // After delistings, so strategies plan the day on the book they really
            // have. A day without tradeable bars or account events never starts.
            if (std::exchange(day_start_due, false)) {
                for (auto& strategy : strategies_) {
                    strategy->on_trading_day_start(current_date, ctx);
                }
            }

            // Mark the whole batch, then match it against working orders.
            for (const auto& bar : batch) {
                result_.non_finite_closes += std::isfinite(bar.close) ? 0 : 1;
                portfolio_.mark_to_market(bar.symbol, bar.close, bar.timestamp);
            }
            for (const auto& bar : batch) {
                execution_engine_.on_bar(bar);
            }

            // Book every fill before telling strategies about any of them.
            fills = execution_engine_.get_pending_fills();
            for (const auto& fill : fills) {
                book_fill(fill);
            }
            for (const auto& fill : fills) {
                for (auto& strategy : strategies_) {
                    strategy->on_fill(fill, ctx);
                }
            }

            // Nothing below changes cash or positions, so this NAV holds for the
            // rest of the batch. Unknown only while a currency has never had a rate.
            if (const double nav = portfolio_.nav(*fx_provider_); std::isfinite(nav)) {
                current_nav = nav;
            }

            finish_liquidation_if_flat();
            monitor_risk(now, current_nav, ctx);

            for (const auto& bar : batch) {
                for (auto& strategy : strategies_) {
                    strategy->on_bar(bar, ctx);
                }
            }

            update_drawdown(current_nav, now);

            // This batch belongs to the current (still-open) day; its return is
            // sampled at the next day boundary (or the end-of-run flush).
            day_has_bars = true;
        }

        // Flush the final (never-closed) day's return.
        if (day_has_bars) {
            sample_daily_return(prev_nav, current_nav);
        }

        // Call strategy on_finish
        for (auto& strategy : strategies_) {
            strategy->on_finish(ctx);
        }

        // Calculate final statistics
        result_.final_nav = portfolio_.nav(*fx_provider_);
        // A return needs a positive base; with no starting capital it stays 0.
        if (initial_nav > 1e-12) {
            result_.total_return_pct = (result_.final_nav - initial_nav) / initial_nav;
        }

        // ------------------------------------------------------------------
        // Trade statistics
        // ------------------------------------------------------------------
        if (result_.total_trades > 0) {
            result_.win_rate = static_cast<double>(result_.winning_trades) /
                               static_cast<double>(result_.total_trades);
            // Mean per-fill realized P&L, net of commissions. Opening fills
            // contribute 0, matching the winner/loser classification.
            result_.avg_trade_pnl = sum_trade_pnl_ / static_cast<double>(result_.total_trades);
        }
        if (result_.winning_trades > 0) {
            result_.avg_winner = gross_profit_ / static_cast<double>(result_.winning_trades);
        }
        if (result_.losing_trades > 0) {
            // Stored as a negative number (loss), mirroring largest_loser.
            result_.avg_loser = -gross_loss_ / static_cast<double>(result_.losing_trades);
        }
        // Profit factor = gross profit / gross loss. Left at 0.0 when there are no
        // losing trades (ratio is otherwise undefined / infinite).
        if (gross_loss_ > 1e-10) {
            result_.profit_factor = gross_profit_ / gross_loss_;
        }
        // Average holding period over completed round trips (position flat -> non-flat
        // -> flat). 0.0 when no round trip completed (e.g. a position still open at the
        // end of the run).
        if (!holding_periods_days_.empty()) {
            double sum = 0.0;
            for (double d : holding_periods_days_) {
                sum += d;
            }
            result_.avg_holding_period_days =
                sum / static_cast<double>(holding_periods_days_.size());
        }

        // Average drawdown: mean of the per-timestamp drawdown series.
        if (dd_count_ > 0) {
            result_.avg_drawdown_pct = dd_sum_ / static_cast<double>(dd_count_);
        }

        // ------------------------------------------------------------------
        // Return-based risk metrics (finkit.stats; daily-bar convention, 252/yr).
        // The daily-return series is the same one used for Sharpe, so every ratio
        // shares the engine's leading-zero first-bar return and per-bar sampling.
        // ------------------------------------------------------------------
        const std::span<const double> returns_span{daily_returns_};
        // Sharpe: sample std dev (n-1), annualized sqrt(252) — identical convention to
        // the previous inline computation, so pinned expected values are preserved.
        result_.sharpe_ratio = stats::sharpe_ratio(returns_span);
        // Sortino: downside deviation (population divisor n over all obs), target 0.
        // Returns 0 when there are no sub-target observations.
        result_.sortino_ratio = stats::sortino_ratio(returns_span);
        // Calmar: geometric annualized return / max drawdown, both derived from the
        // return series (max drawdown here is the return-series drawdown, which may
        // differ marginally from the NAV-based max_drawdown_pct above).
        result_.calmar_ratio = stats::calmar_ratio(returns_span);

        if (daily_returns_.size() >= 2) {
            // CAGR: geometric compound annual growth rate (years = n / 252).
            if (std::any_of(daily_returns_.begin(), daily_returns_.end(),
                            [](double r) { return r <= -1.0; })) {
                // Capital was wiped out: the growth factor is <= 0 and its
                // fractional power is NaN. Report a total loss instead.
                result_.cagr = -1.0;
                result_.calmar_ratio = -1.0 / std::max(result_.max_drawdown_pct, 1.0);
            } else {
                result_.cagr = stats::calculate_return_metrics(returns_span).annualized_return;
            }
            // Annualized return (arithmetic): mean per-period return * periods/year.
            // Deliberately distinct from `cagr` (geometric) so the two fields carry
            // complementary information; stats owns the non-trivial statistics.
            double mean_return = 0.0;
            for (double r : daily_returns_) {
                mean_return += r;
            }
            mean_return /= static_cast<double>(daily_returns_.size());
            result_.annualized_return_pct = mean_return * 252.0;
        }

        return result_;
    }

    [[nodiscard]] auto get_portfolio() const -> const Portfolio& { return portfolio_; }

private:
    void fund_portfolio() {
        if (config_.initial_cash.empty()) {
            portfolio_.deposit(config_.initial_capital, config_.base_currency);
        } else {
            for (const auto& [ccy, amount] : config_.initial_cash) {
                portfolio_.deposit(amount, ccy);
            }
        }
    }

    /// Return the engine to its just-constructed state (keeping configuration,
    /// feed, strategies and providers) so that runs are independent.
    void reset_run_state() {
        result_ = BacktestResult{};
        portfolio_ = Portfolio(config_.base_currency);
        fund_portfolio();
        execution_engine_.reset();
        risk_engine_->reset();
        fx_provider_->reset();
        projected_book_ = {};
        liquidating_symbols_.clear();
        liquidation_active_ = false;

        last_bar_time_ = Timestamp::min();
        pending_bar_.reset();
        batch_of_symbol_.clear();
        batch_id_ = 0;

        // Delistings in the order they take effect; consumed by a cursor.
        delistings_.clear();
        next_delisting_ = 0;
        for (const auto& [symbol, window] : config_.listing_windows) {
            if (window.delisted_at) {
                delistings_.emplace_back(*window.delisted_at, symbol);
            }
        }
        std::sort(delistings_.begin(), delistings_.end());

        daily_returns_.clear();
        gross_profit_ = 0.0;
        gross_loss_ = 0.0;
        sum_trade_pnl_ = 0.0;
        holding_periods_days_.clear();
        open_time_.clear();
        open_commission_.clear();
        dd_sum_ = 0.0;
        dd_count_ = 0;
        peak_time_ = Timestamp{};
        have_peak_time_ = false;
        underwater_ = false;
    }

    /// Next bar of the feed dated within the configured run, or nullopt at its end.
    [[nodiscard]] auto next_bar_in_range() -> std::optional<BarEvent> {
        while (data_feed_->has_more()) {
            std::optional<BarEvent> bar = data_feed_->next();
            if (!bar) {
                break;
            }
            const int day = finkit::trading::utc_day_number(bar->timestamp);
            if ((config_.start_date != ql::Date() && day < day_number(config_.start_date)) ||
                (config_.end_date != ql::Date() && day > day_number(config_.end_date))) {
                result_.out_of_range_bars_dropped++;
                continue;
            }
            return bar;
        }
        return std::nullopt;
    }

    /// Collect the next run of same-timestamp bars with distinct symbols. Returns
    /// false at end of feed. last_bar_time_ is the batch timestamp afterwards.
    [[nodiscard]] auto next_batch(vector<BarEvent>& batch) -> bool {
        batch.clear();
        ++batch_id_;
        while (true) {
            std::optional<BarEvent> bar = std::exchange(pending_bar_, std::nullopt);
            if (!bar) {
                bar = next_bar_in_range();
            }
            if (!bar) {
                break;
            }
            // Look-ahead guard: reject bars whose timestamp is before the latest
            // bar time already delivered. Dropped bars never reach the portfolio,
            // execution engine, or strategies.
            if (bar->timestamp < last_bar_time_) {
                result_.out_of_order_bars_dropped++;
                continue;
            }
            std::uint64_t& seen_in = batch_of_symbol_[bar->symbol];
            if (!batch.empty() && (bar->timestamp != last_bar_time_ || seen_in == batch_id_)) {
                pending_bar_ = std::move(bar); // first bar of the next batch
                break;
            }
            seen_in = batch_id_;
            last_bar_time_ = bar->timestamp;
            batch.push_back(std::move(*bar));
        }
        return !batch.empty();
    }

    /// Apply one fill to the portfolio and to the trade statistics.
    void book_fill(const Fill& fill) {
        // Capture pre-fill position state: realized P&L and the open/close
        // lifecycle depend on the entry, which apply_fill may reset.
        const Position* pos = portfolio_.find_position(fill.symbol);
        const double qty_before = pos != nullptr ? pos->quantity : 0.0;
        const double avg_before = pos != nullptr ? pos->avg_cost : 0.0;

        const Currency ccy = instrument_currency(fill.symbol);
        portfolio_.apply_fill(fill, ccy);
        result_.total_trades++;

        const double pnl = net_realized_pnl(fill, qty_before, avg_before);
        record_trade_pnl(fx_provider_->convert(pnl, ccy, config_.base_currency));

        pos = portfolio_.find_position(fill.symbol);
        track_position_lifecycle(fill.symbol, std::abs(qty_before) < 1e-10, pos->is_flat(),
                                 fill.fill_time);
    }

    /// Run active risk monitoring and carry out the actions it requests.
    void monitor_risk(Timestamp now, double nav, StrategyContext& ctx) {
        const auto actions = risk_engine_->monitor_at_nav(portfolio_, *fx_provider_, now, nav);
        // Each action event emitted by active monitoring is a limit breach the
        // engine had to respond to (distinct from `orders_rejected`, which counts
        // pre-trade rejections).
        result_.risk_breaches += static_cast<int>(actions.size());
        using Action = finkit::risk::RiskActionEvent::Action;
        for (const auto& action : actions) {
            for (auto& strategy : strategies_) {
                strategy->on_risk_action(action, ctx);
            }
            if (action.action != Action::Liquidate && action.action != Action::Halt) {
                if (action.cancel_risk_increasing) {
                    cancel_risk_increasing_orders();
                }
                continue;
            }

            // Neither state admits new risk, but orders accepted earlier would still
            // fill: against a liquidated position they flip or re-open it, in any
            // other symbol they open a fresh one.
            for (const auto& open : execution_engine_.get_open_orders()) {
                if (!open.is_risk_liquidation) {
                    (void)execution_engine_.cancel_order(open.id);
                }
            }
            if (action.action == Action::Halt) {
                continue;
            }

            for (const auto& symbol : action.affected_symbols) {
                // Superseded by the liquidation order generated now.
                for (const auto& open : execution_engine_.get_open_orders(symbol)) {
                    (void)execution_engine_.cancel_order(open.id);
                }
                liquidating_symbols_.push_back(symbol);
                liquidation_active_ = true;
            }
            if (!action.generated_orders.empty()) {
                result_.forced_liquidations++;
            }
            for (const auto& order : action.generated_orders) {
                submit_order(order);
            }
        }
    }

    /// Cut working orders down to what can only close the open positions. The exits of
    /// a symbol claim its position oldest first, as they do after a protective stop has
    /// filled; what finds none left is cancelled. Stops all share the position, so each
    /// is only cut to its size, which makes it a protective one.
    void cancel_risk_increasing_orders() {
        std::unordered_map<string, double> unclaimed; // Signed position by symbol
        for (const auto& open : execution_engine_.get_open_orders()) {
            if (open.reduce_only || open.is_risk_liquidation) {
                continue;
            }
            const Position* pos = portfolio_.find_position(open.symbol);
            const double held = pos != nullptr ? pos->quantity : 0.0;
            double& left = unclaimed.try_emplace(open.symbol, held).first->second;
            const double sign = open.side == finkit::trading::OrderSide::Sell ? 1.0 : -1.0;
            const bool stop = finkit::trading::is_stop_type(open.type);
            const double unfilled = open.quantity - open.filled_quantity;
            const double keep = std::min(unfilled, sign * (stop ? held : left));
            if (keep <= 1e-10) {
                (void)execution_engine_.cancel_order(open.id);
                continue;
            }
            if (!stop) {
                left -= sign * keep;
            }
            if (keep < unfilled) {
                (void)execution_engine_.modify_order(open.id, open.filled_quantity + keep,
                                                     std::nullopt);
            }
        }
    }

    /// Release the risk engine's locks once everything it was liquidating is flat.
    void finish_liquidation_if_flat() {
        if (!liquidation_active_) {
            return;
        }
        for (const auto& symbol : liquidating_symbols_) {
            const Position* pos = portfolio_.find_position(symbol);
            if (pos != nullptr && !pos->is_flat()) {
                return;
            }
        }
        liquidating_symbols_.clear();
        liquidation_active_ = false;
        risk_engine_->reset_liquidation();
    }

    /// Fold the NAV after a batch into the high-water mark and drawdown statistics.
    void update_drawdown(double nav, Timestamp now) {
        // Drawdown-duration tracking (peak-to-recovery span, in days). Compared
        // against the high-water mark BEFORE it absorbs this NAV, to detect whether
        // we are at/above the prior peak (recovery / new high) or below it
        // (underwater). The longest peak-to-recovery span is the max drawdown
        // duration; an unrecovered drawdown contributes its peak-to-final span.
        if (!have_peak_time_) {
            peak_time_ = now;
            have_peak_time_ = true;
        }
        const bool below_peak = nav < portfolio_.high_water_mark();
        if (below_peak || underwater_) {
            result_.max_drawdown_duration_days =
                std::max(result_.max_drawdown_duration_days, days_between(peak_time_, now));
        }
        underwater_ = below_peak;
        if (!below_peak) {
            peak_time_ = now; // at/above prior peak: advance the peak time
        }

        portfolio_.update_high_water_mark(nav);
        const double hwm = portfolio_.high_water_mark();
        const double drawdown = hwm > 0.0 ? (hwm - nav) / hwm : 0.0;
        result_.max_drawdown_pct = std::max(result_.max_drawdown_pct, drawdown);
        dd_sum_ += drawdown;
        ++dd_count_;
    }

    auto submit_order(Order order) -> OrderId {
        order.filled_quantity = 0.0; // may be a filled order reused as a template
        if (order_error(order)) {
            result_.orders_rejected++;
            return OrderId{0};
        }

        // Universe gate: reject orders for symbols outside their listing window.
        const bool started = last_bar_time_ != Timestamp::min();
        if (!symbol_active(order.symbol,
                           !started && pending_bar_ ? pending_bar_->timestamp : last_bar_time_)) {
            result_.orders_rejected++;
            order.status = finkit::trading::OrderStatus::Rejected;
            order.rejection_reason = "symbol not tradeable: outside listing window";
            return OrderId{0};
        }

        const bool protective = execution_engine_.is_protective(order);
        const detail::WorkingBook working(portfolio_, execution_engine_, *risk_engine_,
                                          config_.risk.instrument_info, projected_book_);

        // Hard-to-borrow gate: reject sells that would create or increase a short.
        // A forced liquidation or protective stop only ever closes a long, so it needs
        // no borrow.
        if (order.side == finkit::trading::OrderSide::Sell && !order.is_risk_liquidation &&
            !protective) {
            auto it = config_.borrow.find(order.symbol);
            if (it != config_.borrow.end() && it->second.hard_to_borrow) {
                // Account for outstanding working sells: without this, several
                // sells submitted before any fills would each pass individually
                // and together push the position short.
                const auto range = working.exposure(order.symbol);
                if (range.position - range.sells - order.quantity < -1e-10) {
                    // resulting qty would be short
                    result_.orders_rejected++;
                    order.status = finkit::trading::OrderStatus::Rejected;
                    order.rejection_reason = "hard to borrow";
                    return OrderId{0};
                }
            }
        }

        // Pre-trade risk check, counting orders already working. A forced liquidation
        // is sized to the actual position and must be judged against exactly that.
        const detail::ProjectedPortfolio projected(working, order, protective);
        const finkit::risk::IPortfolio& book =
            order.is_risk_liquidation ? static_cast<const finkit::risk::IPortfolio&>(portfolio_)
                                      : projected;
        auto risk_result = risk_engine_->check_pre_trade(order, book, *fx_provider_);

        if (risk_result.decision == RiskDecision::Reject) {
            result_.orders_rejected++;
            order.status = finkit::trading::OrderStatus::Rejected;
            order.rejection_reason = risk_result.reason;
            return OrderId{0};
        }

        if (risk_result.decision == RiskDecision::Reduce && risk_result.adjusted_quantity) {
            order.quantity = *risk_result.adjusted_quantity;
        }

        return execution_engine_.submit_order(order);
    }

    /// Sample one daily return against the last day-boundary NAV and advance the
    /// boundary. Guards against a zero/negative base (e.g. initial_capital = 0):
    /// a return is only well-defined for a positive base, otherwise 0 is recorded
    /// instead of letting inf/NaN poison the Sharpe/Sortino inputs.
    void sample_daily_return(double& prev_nav, double current_nav) {
        // A negative base would flip the sign of the return (a recovery from -100
        // to -50 is not a loss of 50%).
        double ret = prev_nav > 1e-12 ? (current_nav - prev_nav) / prev_nav : 0.0;
        daily_returns_.push_back(ret);
        prev_nav = current_nav;
    }

    /// Denomination currency of an instrument: risk reference data when present
    /// (config_.risk.instrument_info), else the backtest base currency. Threaded
    /// into Portfolio::apply_fill so non-base-currency instruments move the right
    /// cash bucket and are FX-converted in NAV (previously hardcoded to USD).
    [[nodiscard]] auto instrument_currency(const string& symbol) const -> Currency {
        if (auto it = config_.risk.instrument_info.find(symbol);
            it != config_.risk.instrument_info.end()) {
            return it->second.currency;
        }
        return config_.base_currency;
    }

    /// Realized P&L of one fill in the instrument's currency, net of commissions.
    /// Only the part of a fill that closes a prior position realizes anything: a
    /// sell against a long, a buy against a short. It is charged its share of this
    /// fill's commission plus the entry commission on the quantity it closes; the
    /// opening part's commission is carried in open_commission_ until then.
    /// (Position::realized_pnl keeps the gross figure.)
    [[nodiscard]] auto net_realized_pnl(const Fill& fill, double qty_before,
                                        double avg_before) -> double {
        const bool is_sell = fill.side == finkit::trading::OrderSide::Sell;
        const bool closes = is_sell ? qty_before > 1e-10 : qty_before < -1e-10;
        const double held = std::abs(qty_before);
        const double closed = closes ? std::min(fill.quantity, held) : 0.0;

        double& carried = open_commission_[fill.symbol];
        const double entry_commission = closes ? carried * (closed / held) : 0.0;
        const double exit_commission =
            fill.quantity > 0.0 ? fill.commission * (closed / fill.quantity) : 0.0;
        carried += (fill.commission - exit_commission) - entry_commission;

        if (!closes) {
            return 0.0;
        }
        const double price_gain = is_sell ? fill.price - avg_before : avg_before - fill.price;
        return price_gain * closed - exit_commission - entry_commission;
    }

    /// Fold one fill's realized P&L into the trade-statistics accumulators and the
    /// winner/loser classification. Called for every fill (ordinary and forced).
    /// `pnl` is net of commissions, in base currency.
    void record_trade_pnl(double pnl) {
        sum_trade_pnl_ += pnl;
        if (pnl > 0) {
            result_.winning_trades++;
            result_.largest_winner = std::max(result_.largest_winner, pnl);
            gross_profit_ += pnl;
        } else if (pnl < 0) {
            result_.losing_trades++;
            result_.largest_loser = std::min(result_.largest_loser, pnl);
            gross_loss_ += -pnl;
        }
    }

    /// Track a symbol's position open/close transitions to accumulate holding periods.
    /// A holding period is recorded when a position returns to flat; the entry time is
    /// the fill that first took it away from flat. A sign flip (long<->short without
    /// passing through flat) keeps the original entry time (treated as one continuous
    /// holding), which is an intentional simplification.
    void track_position_lifecycle(const string& symbol, bool was_flat, bool is_flat,
                                  Timestamp fill_time) {
        if (was_flat && !is_flat) {
            open_time_[symbol] = fill_time;
        } else if (!was_flat && is_flat) {
            if (auto it = open_time_.find(symbol); it != open_time_.end()) {
                holding_periods_days_.push_back(days_between(it->second, fill_time));
                open_time_.erase(it);
            }
        }
    }

    /// Whole-and-fractional calendar days between two timestamps (t1 <= t2).
    [[nodiscard]] static auto days_between(Timestamp t1, Timestamp t2) -> double {
        return std::chrono::duration<double, std::ratio<86400>>(t2 - t1).count();
    }

    /// Whether a symbol is tradeable at engine time `ts` given its listing window.
    /// Listing boundary is inclusive (ts >= listed_from active); delisting boundary
    /// is exclusive (ts >= delisted_at inactive). Symbols with no window are always active.
    [[nodiscard]] auto symbol_active(const string& symbol, Timestamp ts) const -> bool {
        auto it = config_.listing_windows.find(symbol);
        if (it == config_.listing_windows.end())
            return true; // no window configured => always active
        const auto& w = it->second;
        if (w.listed_from && ts < *w.listed_from)
            return false;
        if (w.delisted_at && ts >= *w.delisted_at) // delist boundary is EXCLUSIVE:
            return false;                          // a bar exactly at delisted_at is dropped
        return true;
    }

    /// Force-liquidate and record any symbols whose delist time engine time has passed,
    /// once per symbol per run. Returns whether any position was closed.
    [[nodiscard]] auto process_delistings(Timestamp now, StrategyContext& ctx) -> bool {
        bool closed_any = false;
        while (next_delisting_ < delistings_.size() && delistings_[next_delisting_].first <= now) {
            const string& symbol = delistings_[next_delisting_++].second;

            DelistingEvent ev{.symbol = symbol, .timestamp = now};

            // 1. Cancel any open orders on the symbol.
            for (const auto& order : execution_engine_.get_open_orders(symbol)) {
                if (execution_engine_.cancel_order(order.id))
                    ev.orders_cancelled++;
            }

            // 2. Force-liquidate any open position at its last marked price via a
            //    synthetic fill (order_id 0, zero commission/slippage/spread — no more
            //    bars exist to fill against, so delisting settlements bypass execution).
            const Position* pos = portfolio_.find_position(symbol);
            if (pos != nullptr && !pos->is_flat()) {
                double qty = std::abs(pos->quantity);
                double price = pos->market_price;
                ev.liquidation_price = price;
                ev.quantity_closed = pos->quantity; // signed
                ev.realized_pnl = pos->quantity * (price - pos->avg_cost);

                Fill fill{.order_id = OrderId{0},
                          .fill_id = 0,
                          .symbol = symbol,
                          .side = (pos->quantity > 0) ? finkit::trading::OrderSide::Sell
                                                      : finkit::trading::OrderSide::Buy,
                          .quantity = qty,
                          .price = price,
                          .commission = 0.0,
                          .fill_time = now,
                          .is_partial = false,
                          .cumulative_filled = qty};
                book_fill(fill);
                result_.forced_liquidations++;
                closed_any = true;

                for (auto& strategy : strategies_) {
                    strategy->on_fill(fill, ctx);
                }
            }

            result_.delisting_events.push_back(ev); // recorded even when flat
        }
        return closed_any;
    }

    /// Accrue overnight short-borrow fees over the calendar-day gap between two
    /// trading days. ACT/360 basis; weekends/holidays accrue (3 days over Fri->Mon).
    /// No accrual after the final bar (fees charged only on observed day transitions).
    /// A symbol's accrual window is capped at its delisted_at date: the position is
    /// bought in at the delist boundary, so no borrow is owed past it.
    /// Fees are debited in the position's currency. Returns whether any were charged.
    [[nodiscard]] auto accrue_borrow_costs(const ql::Date& prev_date,
                                           const ql::Date& current_date) -> bool {
        if (config_.borrow.empty() || current_date <= prev_date)
            return false;
        bool charged = false;
        for (const auto& [symbol, pos] : portfolio_.positions()) {
            if (pos.quantity >= -1e-10)
                continue; // longs/flat: no borrow fee
            auto it = config_.borrow.find(symbol);
            if (it == config_.borrow.end() || it->second.borrow_rate_bps <= 0.0)
                continue;
            ql::Date end_date = current_date;
            if (auto w = config_.listing_windows.find(symbol);
                w != config_.listing_windows.end() && w->second.delisted_at) {
                ql::Date delist_date = to_ql_date(*w->second.delisted_at);
                if (delist_date < end_date)
                    end_date = delist_date;
            }
            auto days = static_cast<double>(end_date - prev_date); // ql::Date diff = days
            if (days <= 0.0)
                continue;
            double short_mv = std::abs(pos.quantity) * pos.market_price;
            double cost = short_mv * it->second.borrow_rate_bps / 10000.0 * days / 360.0;
            portfolio_.withdraw(cost, pos.currency);
            result_.borrow_cost_paid +=
                fx_provider_->convert(cost, pos.currency, config_.base_currency);
            charged = true;
        }
        return charged;
    }

    static constexpr int UNIX_EPOCH_SERIAL = 25569; // ql::Date serial of 1970-01-01

    /// UTC day number of a calendar date (inverse of to_ql_date).
    [[nodiscard]] static auto day_number(const ql::Date& date) -> int {
        return static_cast<int>(date.serialNumber()) - UNIX_EPOCH_SERIAL;
    }

    /// UTC calendar date of an engine timestamp. Consecutive bars mostly share a
    /// day, so the last conversion is cached.
    [[nodiscard]] auto to_ql_date(Timestamp ts) -> ql::Date {
        const int day = finkit::trading::utc_day_number(ts);
        if (cached_day_ != day) {
            cached_date_ = ql::Date(static_cast<ql::Date::serial_type>(day + UNIX_EPOCH_SERIAL));
            cached_day_ = day;
        }
        return cached_date_;
    }

    [[nodiscard]] static auto generate_run_id() -> string {
        uuid_t uuid;
        uuid_generate(uuid);
        char uuid_str[37];
        uuid_unparse_lower(uuid, uuid_str);
        return string(uuid_str);
    }

    BacktestConfig config_;
    Portfolio portfolio_;
    unique_ptr<IDataFeed> data_feed_;
    vector<unique_ptr<IStrategy>> strategies_;
    unique_ptr<LastValidFXProvider> fx_provider_;
    unique_ptr<IRiskEngine> risk_engine_;
    BacktestExecutionEngine execution_engine_;
    finkit::risk::ProjectedBook projected_book_; // Kept current by detail::WorkingBook
    BacktestResult result_;
    vector<double> daily_returns_;

    // Trade-statistics accumulators (reset each run()).
    double gross_profit_{0.0};                 // Sum of positive per-fill realized P&L
    double gross_loss_{0.0};                   // Sum of |negative| per-fill realized P&L
    double sum_trade_pnl_{0.0};                // Sum of all per-fill realized P&L
    vector<double> holding_periods_days_;      // One entry per completed round trip
    std::map<string, Timestamp> open_time_;    // Symbol -> entry time of the open position
    std::map<string, double> open_commission_; // Symbol -> entry commission not yet realized

    // Drawdown-series accumulators (reset each run()).
    double dd_sum_{0.0};    // Sum of per-batch drawdowns (for the average drawdown)
    int dd_count_{0};       // Number of per-batch drawdown samples
    Timestamp peak_time_{}; // Timestamp of the current high-water-mark peak
    bool have_peak_time_{false};
    bool underwater_{false}; // Whether NAV is currently below the prior peak

    // Batching state.
    Timestamp last_bar_time_{Timestamp::min()}; // Look-ahead guard: max bar time delivered so far
    std::optional<BarEvent> pending_bar_;       // Read from the feed but not yet delivered
    std::unordered_map<string, std::uint64_t> batch_of_symbol_; // Latest batch holding a symbol
    std::uint64_t batch_id_{0};

    vector<std::pair<Timestamp, string>> delistings_; // Sorted by (delisted_at, symbol)
    std::size_t next_delisting_{0};

    // Forced liquidation in progress.
    vector<string> liquidating_symbols_;
    bool liquidation_active_{false};

    // to_ql_date cache.
    std::optional<int> cached_day_;
    ql::Date cached_date_;
};

} // namespace finkit::backtest
