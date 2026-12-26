/// @file trading-engine.cppm
/// @brief Execution engine interface and backtest implementation
///
/// Provides the swappable execution engine abstraction for backtesting
/// and future live trading integration.

module;

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

export module finkit.trading:engine;

import :types;

export namespace finkit::trading {

using std::optional;
using std::string;
using std::unique_ptr;
using std::unordered_map;
using std::vector;

// ============================================================================
// Fill Model Interface
// ============================================================================

/// Interface for simulating order fills
class IFillModel {
public:
    virtual ~IFillModel() = default;

    /// Simulate a fill given order and market data. The returned price is final:
    /// it includes slippage and the bid/ask half-spread, and honours the order's
    /// limit after both. Only the model knows which bar prices were attainable,
    /// so callers must not adjust the price afterwards.
    [[nodiscard]] virtual auto simulate_fill(const Order& order, const BarEvent& bar,
                                             double slippage_bps,
                                             double half_spread_bps = 0.0) -> optional<Fill> = 0;
};

/// `price` moved against the trader by `bps`: up for a buy, down for a sell.
[[nodiscard]] auto adverse_price(double price, OrderSide side, double bps) -> double {
    const double adjustment = price * bps / 10000.0;
    return side == OrderSide::Buy ? price + adjustment : price - adjustment;
}

/// Whether a stop-family order's trigger has been touched, by this bar or an
/// earlier one (Order::stop_triggered).
/// Buy stops arm when the market trades up to the stop (bar.high >= stop);
/// sell stops arm when it trades down to it (bar.low <= stop); a NaN high or low
/// arms nothing. The engine rejects stop orders without a stop price; a model
/// called directly with one treats it as its base (market/limit) type.
[[nodiscard]] auto stop_triggered(const Order& order, const BarEvent& bar) -> bool {
    if (!is_stop_type(order.type)) {
        return true; // not a stop-family order
    }
    if (order.stop_triggered) {
        return true; // triggered on an earlier bar: a trigger is never undone
    }
    if (!order.stop_price) {
        return true; // no trigger configured: degrade to the base type
    }
    return order.side == OrderSide::Buy ? bar.high >= *order.stop_price
                                        : bar.low <= *order.stop_price;
}

/// Fill at bar close price. The close is the only price this model trades at, so
/// a limit order fills only if the close, after slippage and spread, is within it.
/// A bar without a finite close fills nothing.
class CloseFillModel : public IFillModel {
public:
    [[nodiscard]] auto simulate_fill(const Order& order, const BarEvent& bar, double slippage_bps,
                                     double half_spread_bps = 0.0) -> optional<Fill> override {
        if (order.symbol != bar.symbol || !std::isfinite(bar.close)) {
            return std::nullopt;
        }

        // Stop / StopLimit orders rest until the bar touches the trigger.
        if (!stop_triggered(order, bar)) {
            return std::nullopt;
        }

        const double fill_price = adverse_price(adverse_price(bar.close, order.side, slippage_bps),
                                                order.side, half_spread_bps);

        // Check limit-constrained orders (Limit, triggered StopLimit, LOC)
        if (has_limit_semantics(order.type) && order.limit_price) {
            if (order.side == OrderSide::Buy && fill_price > *order.limit_price) {
                return std::nullopt; // Price too high for buy limit
            }
            if (order.side == OrderSide::Sell && fill_price < *order.limit_price) {
                return std::nullopt; // Price too low for sell limit
            }
        }

        return Fill{.order_id = order.id,
                    .fill_id = 0, // Will be assigned by engine
                    .symbol = order.symbol,
                    .side = order.side,
                    .quantity = order.quantity - order.filled_quantity,
                    .price = fill_price,
                    .commission = 0.0, // Will be calculated by engine
                    .fill_time = bar.timestamp,
                    .is_partial = false,
                    .cumulative_filled = order.quantity};
    }
};

/// Fill at next bar open (more realistic for market orders).
///
/// Order types that cannot execute at the open use the earliest price that is
/// actually attainable:
///  - Stop / StopLimit: the open if the bar gapped through the stop, else the
///    stop itself (filling an intra-bar trigger at the open would be look-ahead)
///  - MOC / LOC: the bar close
///
/// Bar prices are mids: a limit is reached once the price plus (buy) or minus
/// (sell) the half-spread is within it. Slippage affects the fill price but never
/// pushes a limit order that was reached through its limit. All four prices are
/// evidence of what was attainable, so a bar missing any of them fills nothing.
class NextBarOpenFillModel : public IFillModel {
public:
    [[nodiscard]] auto simulate_fill(const Order& order, const BarEvent& bar, double slippage_bps,
                                     double half_spread_bps = 0.0) -> optional<Fill> override {
        if (order.symbol != bar.symbol || !(std::isfinite(bar.open) && std::isfinite(bar.high) &&
                                            std::isfinite(bar.low) && std::isfinite(bar.close))) {
            return std::nullopt;
        }

        // Stop / StopLimit orders rest until the bar touches the trigger.
        if (!stop_triggered(order, bar)) {
            return std::nullopt;
        }

        const bool is_buy = order.side == OrderSide::Buy;
        const bool on_close = order.type == OrderType::MOC || order.type == OrderType::LOC;
        // A stop triggered on an earlier bar has been live since this bar's open.
        const bool has_stop =
            is_stop_type(order.type) && order.stop_price.has_value() && !order.stop_triggered;

        double base_price = bar.open;
        if (on_close) {
            base_price = bar.close;
        } else if (has_stop) {
            base_price = is_buy ? std::max(bar.open, *order.stop_price)
                                : std::min(bar.open, *order.stop_price);
        }

        double fill_price = adverse_price(adverse_price(base_price, order.side, slippage_bps),
                                          order.side, half_spread_bps);

        if (has_limit_semantics(order.type) && order.limit_price) {
            const double limit = *order.limit_price;
            auto through_limit = [&](double price) {
                return is_buy ? price > limit : price < limit;
            };
            // The side of the quote this order would trade against.
            auto quote = [&](double mid) {
                return adverse_price(mid, order.side, half_spread_bps);
            };
            if (on_close) {
                // Trades only at the close: no intra-bar price can rescue it.
                if (through_limit(fill_price)) {
                    return std::nullopt;
                }
            } else {
                if (through_limit(quote(base_price))) {
                    // Not marketable when it went live; was the limit reached
                    // later in the bar? The bar's extreme proves that only if
                    // the order was live from the open. For an intra-bar stop
                    // trigger the extreme may precede the trigger, so only the
                    // close is known to come after it.
                    const bool triggered_intrabar =
                        has_stop &&
                        (is_buy ? bar.open < *order.stop_price : bar.open > *order.stop_price);
                    const double extreme = is_buy ? bar.low : bar.high;
                    if (through_limit(quote(triggered_intrabar ? bar.close : extreme))) {
                        return std::nullopt;
                    }
                }
                fill_price = is_buy ? std::min(fill_price, limit) : std::max(fill_price, limit);
            }
        }

        return Fill{.order_id = order.id,
                    .symbol = order.symbol,
                    .side = order.side,
                    .quantity = order.quantity - order.filled_quantity,
                    .price = fill_price,
                    .fill_time = bar.timestamp};
    }
};

// ============================================================================
// Execution Engine Interface
// ============================================================================

/// Abstract execution engine - swappable for backtest/paper/live
class IExecutionEngine {
public:
    virtual ~IExecutionEngine() = default;

    // Order management
    [[nodiscard]] virtual auto submit_order(const Order& order) -> OrderId = 0;
    [[nodiscard]] virtual auto cancel_order(OrderId id) -> bool = 0;
    [[nodiscard]] virtual auto modify_order(OrderId id, optional<double> new_qty,
                                            optional<double> new_price) -> bool = 0;

    // Order state
    [[nodiscard]] virtual auto get_order(OrderId id) -> optional<Order> = 0;
    [[nodiscard]] virtual auto get_open_orders() -> vector<Order> = 0;
    [[nodiscard]] virtual auto get_open_orders(const string& symbol) -> vector<Order> = 0;
    [[nodiscard]] virtual auto get_fills(OrderId id) -> vector<Fill> = 0;

    // Engine state
    [[nodiscard]] virtual auto is_connected() -> bool = 0;

    // Backtest-specific (called by backtest engine)
    virtual void on_bar(const BarEvent& bar) = 0;
    virtual void set_time(Timestamp ts) = 0;
    [[nodiscard]] virtual auto get_pending_fills() -> vector<Fill> = 0;
};

// ============================================================================
// Backtest Execution Configuration
// ============================================================================

struct BacktestExecutionConfig {
    double default_slippage_bps{0.5};
    double commission_per_share{0.0};
    double commission_per_contract{0.0};
    double commission_pct{0.0};
    double min_commission{0.0};
    bool allow_partial_fills{false};
    double half_spread_bps{0.0}; // Bid/ask half-spread in bps of fill price; buys pay
                                 // mid + half-spread, sells receive mid - half-spread.
                                 // 0 = disabled (legacy behavior).
};

// ============================================================================
// Backtest Execution Engine
// ============================================================================

/// Matches working orders against bars, within a symbol roughly in the order of the bar's
/// prices: market orders, then all others, then on-close exits, each first in first out.
/// See arrange_queue() for which on-close orders count as exits.
///
/// Protective stops. A resting Stop or StopLimit order on the opposite side of the
/// open position and no larger than it is a protective stop (Order::reduce_only),
/// from submission or from the fill that opened the position:
///  - It closes at most the position that is open when it trades. If there is none, it
///    neither fills nor arms.
///  - It shares the position with the other exits (all other working orders on its
///    side). What it closed is taken off them, but only where they no longer fit: from
///    an exit that comes up for execution later on the same bar at once, from the rest
///    after the bar, when they claim the remaining position oldest first. (A stop that
///    was too large to be protective is cut to the position at most.)
///  - It lasts as long as the position: after a bar that leaves none on its side it is
///    cancelled. A position that touches zero within a bar keeps its stops.
/// So neither an exit placed next to its stop nor a stop and take-profit pair can
/// ever open the opposite position. A stop larger than the position (stop and
/// reverse) is an ordinary order, as is any order that is not a stop. Positions are
/// per symbol: orders of different strategies are not told apart.
class BacktestExecutionEngine : public IExecutionEngine {
public:
    explicit BacktestExecutionEngine(BacktestExecutionConfig config = {})
        : config_(std::move(config)), fill_model_(std::make_unique<CloseFillModel>()) {}

    void set_fill_model(unique_ptr<IFillModel> model) { fill_model_ = std::move(model); }

    [[nodiscard]] auto submit_order(const Order& order) -> OrderId override {
        Order new_order = order;
        new_order.id = OrderId{next_order_id_++};
        new_order.created_at = current_time_;
        // A submitted order starts with a clean fill history even when the
        // caller reused a previously (partially) filled Order as a template;
        // stale filled_quantity would otherwise shrink or zero the next fill.
        new_order.filled_quantity = 0.0;
        new_order.avg_fill_price = 0.0;
        new_order.day_order_date = std::nullopt;
        new_order.stop_triggered = false;
        new_order.reduce_only = is_protective(new_order);

        // E.g. a non-positive or NaN quantity would produce a zero-share "fill"
        // with avg_fill_price = 0/0, and a NaN limit would constrain nothing.
        new_order.rejection_reason = order_error(new_order);
        if (new_order.rejection_reason) {
            new_order.status = OrderStatus::Rejected;
        } else {
            new_order.status = OrderStatus::Working;
            working_by_symbol_[new_order.symbol].push_back(new_order.id);
            changed_.add(new_order.symbol);
        }

        const OrderId id = new_order.id;
        orders_.push_back(std::move(new_order)); // index == id - 1
        fills_by_order_.emplace_back();
        return id;
    }

    [[nodiscard]] auto cancel_order(OrderId id) -> bool override {
        Order* order = find_order(id);
        if (order == nullptr || !is_live(*order)) {
            return false;
        }
        order->status = OrderStatus::Cancelled;
        remove_from_working(*order);
        return true;
    }

    [[nodiscard]] auto modify_order(OrderId id, optional<double> new_qty,
                                    optional<double> new_price) -> bool override {
        // Working AND partially filled orders are live and modifiable (cancel
        // already accepts both; refusing PartialFill here made a partially
        // filled order impossible to reprice).
        Order* order = find_order(id);
        if (order == nullptr || !is_live(*order)) {
            return false;
        }

        Order modified = *order;
        if (new_qty) {
            modified.quantity = *new_qty;
        }
        if (new_price) {
            // Route the price to the field the order type actually consults:
            // a plain Stop has no limit price, so new_price moves its trigger.
            (order->type == OrderType::Stop ? modified.stop_price : modified.limit_price) =
                *new_price;
        }
        // All or nothing: same validation as submit_order, and the quantity cannot
        // shrink below what has already executed.
        if (order_error(modified) || modified.quantity < order->filled_quantity - 1e-10) {
            return false;
        }
        *order = std::move(modified);
        if (new_qty) {
            order->reduce_only = is_protective(*order); // e.g. enlarged to a stop and reverse
        }
        changed_.add(order->symbol);

        // Shrinking to exactly the executed quantity completes the order; left
        // working it would have nothing to fill and never leave the book.
        if (order->filled_quantity > 1e-10 && order->quantity <= order->filled_quantity + 1e-10) {
            order->status = OrderStatus::Filled;
            remove_from_working(*order);
        }

        return true;
    }

    [[nodiscard]] auto get_order(OrderId id) -> optional<Order> override {
        const Order* order = find_order(id);
        return order != nullptr ? optional{*order} : std::nullopt;
    }

    /// All open orders in submission order.
    [[nodiscard]] auto get_open_orders() -> vector<Order> override {
        vector<OrderId> ids;
        for (const auto& [symbol, bucket] : working_by_symbol_) {
            ids.insert(ids.end(), bucket.begin(), bucket.end());
        }
        std::sort(ids.begin(), ids.end()); // ids are assigned in submission order
        return collect(ids);
    }

    [[nodiscard]] auto get_open_orders(const string& symbol) -> vector<Order> override {
        auto it = working_by_symbol_.find(symbol);
        return it != working_by_symbol_.end() ? collect(it->second) : vector<Order>{};
    }

    [[nodiscard]] auto get_fills(OrderId id) -> vector<Fill> override {
        return find_order(id) != nullptr ? fills_by_order_[id.id - 1] : vector<Fill>{};
    }

    /// Call `visit(order)` for every open order, without copying any. Orders of
    /// one symbol come in submission order; symbols come in no particular order.
    /// `visit` must not submit or cancel.
    template <typename Visitor> void visit_open_orders(Visitor&& visit) const {
        for (const auto& [symbol, bucket] : working_by_symbol_) {
            for (const auto& id : bucket) {
                visit(orders_[id.id - 1]);
            }
        }
    }

    /// visit_open_orders() restricted to one symbol.
    template <typename Visitor>
    void visit_open_orders(const string& symbol, Visitor&& visit) const {
        if (auto it = working_by_symbol_.find(symbol); it != working_by_symbol_.end()) {
            for (const auto& id : it->second) {
                visit(orders_[id.id - 1]);
            }
        }
    }

    /// Net quantity filled so far in a symbol.
    [[nodiscard]] auto position(const string& symbol) const -> double {
        auto it = positions_.find(symbol);
        return it != positions_.end() ? it->second : 0.0;
    }

    /// Whether the order would be a protective stop if it were working now.
    [[nodiscard]] auto is_protective(const Order& order) const -> bool {
        return is_stop_type(order.type) && fits_opposite(order, position(order.symbol));
    }

    /// Visit each symbol whose working orders changed since the last call, whether
    /// by submission, modification, fill, cancellation or expiry.
    template <typename Visitor> void drain_changed_symbols(Visitor&& visit) {
        changed_.drain(std::forward<Visitor>(visit));
    }

    /// Drop all orders, fills and ids; configuration and fill model are kept.
    void reset() {
        next_order_id_ = 1;
        next_fill_id_ = 1;
        current_time_ = Timestamp{};
        current_day_.reset();
        orders_.clear();
        working_by_symbol_.clear();
        fills_by_order_.clear();
        pending_fills_.clear();
        positions_.clear();
        changed_ = {};
    }

    [[nodiscard]] auto is_connected() -> bool override {
        return true; // Backtest engine is always "connected"
    }

    void on_bar(const BarEvent& bar) override {
        set_time(bar.timestamp);

        // Only this symbol's working orders can trade on (or have their
        // time-in-force consumed by) this bar.
        auto bucket_it = working_by_symbol_.find(bar.symbol);
        if (bucket_it == working_by_symbol_.end() || bucket_it->second.empty()) {
            return;
        }
        auto& bucket = bucket_it->second;
        const int bar_date = utc_day_number(bar.timestamp);
        bool any_changed = false;
        double held = position(bar.symbol);
        stop_cuts_.clear();
        StoppedQuantity stopped_buys;
        StoppedQuantity stopped_sells;
        auto stopped = [&](OrderSide side) -> StoppedQuantity& {
            return side == OrderSide::Buy ? stopped_buys : stopped_sells;
        };

        arrange_queue(bucket, held);
        for (const auto& id : queue_) {
            Order& order = orders_[id.id - 1];
            const double room = closable(order.side, held);

            // Day orders live for the bars of ONE calendar date — the first
            // date on which they are eligible to trade (for daily-bar feeds,
            // an order submitted intraday works the next session). set_time()
            // expires them once the clock reaches a later date.
            if (order.tif == TimeInForce::Day && !order.day_order_date) {
                order.day_order_date = bar_date;
            }

            optional<Fill> fill_opt;
            if (!order.reduce_only || room > 0.0) {
                fill_opt = fill_model_->simulate_fill(order, bar, config_.default_slippage_bps,
                                                      std::max(config_.half_spread_bps, 0.0));
                // Latch only after the model has run: it prices a trigger on this bar
                // differently from one on an earlier bar.
                if (is_stop_type(order.type) && stop_triggered(order, bar)) {
                    order.stop_triggered = true;
                }
            }

            // Whatever the model, a price that is not a number is not an execution.
            if (fill_opt &&
                !(std::isfinite(fill_opt->price) && std::isfinite(fill_opt->quantity))) {
                fill_opt = std::nullopt;
            }

            if (fill_opt && order.reduce_only) {
                // Closing everything there is completes a protective stop.
                if (fill_opt->quantity >= room) {
                    fill_opt->quantity = room;
                    order.quantity = order.filled_quantity + room;
                }
            } else if (fill_opt) {
                // An exit does not close again what a stop just closed.
                StoppedQuantity& closed = stopped(order.side);
                const bool is_stop = is_stop_type(order.type);
                const double available = is_stop ? closed.total : closed.unclaimed;
                if (const double cut = std::min(available, fill_opt->quantity - room);
                    cut > 1e-10) {
                    if (is_stop) {
                        stop_cuts_.emplace_back(id, cut);
                    } else {
                        closed.unclaimed -= cut;
                    }
                    fill_opt->quantity -= cut;
                    give_up(order, cut);
                    any_changed = true;
                }
            }

            // Fill-or-Kill is all-or-none: discard a fill that would not
            // complete the order (then the kill below cancels the order).
            if (fill_opt && order.tif == TimeInForce::FOK &&
                fill_opt->quantity < order.quantity - order.filled_quantity - 1e-10) {
                fill_opt = std::nullopt;
            }

            if (fill_opt && fill_opt->quantity > 1e-10) {
                Fill& fill = *fill_opt;
                fill.fill_id = next_fill_id_++;
                fill.commission = calculate_commission(fill);

                // Update order
                order.filled_quantity += fill.quantity;
                double old_value = order.avg_fill_price * (order.filled_quantity - fill.quantity);
                double new_value = fill.price * fill.quantity;
                order.avg_fill_price = (old_value + new_value) / order.filled_quantity;

                if (order.filled_quantity >= order.quantity - 1e-10) {
                    order.status = OrderStatus::Filled;
                } else {
                    order.status = OrderStatus::PartialFill;
                    fill.is_partial = true;
                }

                fill.cumulative_filled = order.filled_quantity;

                fills_by_order_[id.id - 1].push_back(fill);
                pending_fills_.push_back(fill);

                any_changed = true;
                held = apply_to_position(fill);
                if (order.reduce_only) {
                    stopped(order.side).total += fill.quantity;
                    stopped(order.side).unclaimed += fill.quantity;
                }
                adopt_protective_stops(bucket, held);
            }

            // Immediate-or-Cancel / Fill-or-Kill: whatever is left after the
            // first eligible bar's attempt is cancelled, never rested.
            if ((order.tif == TimeInForce::IOC || order.tif == TimeInForce::FOK) &&
                order.status != OrderStatus::Filled) {
                order.status = OrderStatus::Cancelled;
                any_changed = true;
            }
        }

        if (any_changed) {
            adopt_protective_stops(bucket, held);
            settle_exits(bucket, OrderSide::Buy, held, stopped_buys);
            settle_exits(bucket, OrderSide::Sell, held, stopped_sells);
            // Single stable pass: survivors keep their FIFO priority.
            std::erase_if(bucket, [this](OrderId id) { return !is_live(orders_[id.id - 1]); });
            changed_.add(bar.symbol);
        }
    }

    /// Advance the clock. Entering a new UTC day expires the Day orders of every
    /// earlier session, whether or not their own symbol trades on the new day.
    void set_time(Timestamp ts) override {
        current_time_ = ts;
        if (const int day = utc_day_number(ts); current_day_ != day) {
            current_day_ = day;
            expire_day_orders(day);
        }
    }

    [[nodiscard]] auto get_pending_fills() -> vector<Fill> override {
        vector<Fill> result = std::move(pending_fills_);
        pending_fills_.clear();
        return result;
    }

private:
    [[nodiscard]] static auto is_live(const Order& order) -> bool {
        return order.status == OrderStatus::Working || order.status == OrderStatus::PartialFill;
    }

    /// What protective stops on one side closed on a bar. Each oversized stop is cut by up to
    /// `total` on its own account; the other exits share `unclaimed`, which shrinks as they
    /// give it up.
    struct StoppedQuantity {
        double total{0.0};
        double unclaimed{0.0};
    };

    /// How much of `position` an order on `side` can close.
    [[nodiscard]] static auto closable(OrderSide side, double position) -> double {
        return std::max(side == OrderSide::Sell ? position : -position, 0.0);
    }

    /// Whether the order's unfilled part lies within an opposite `position`.
    [[nodiscard]] static auto fits_opposite(const Order& order, double position) -> bool {
        const double room = closable(order.side, position);
        return room > 1e-10 && order.quantity - order.filled_quantity <= room + 1e-10;
    }

    /// Fill `queue_` with the orders in execution order, each group oldest first: market
    /// orders, then the rest, then on-close exits. On-close orders are exits if together, buys
    /// and sells, they do no more than close what the market orders leave of `position`. If not,
    /// there is an entry among them, and they stay with the rest: its own stop and target must not
    /// trade before it.
    void arrange_queue(const vector<OrderId>& bucket, double position) {
        const auto is_on_close = [](const Order& order) {
            return order.type == OrderType::MOC || order.type == OrderType::LOC;
        };
        double buys = 0.0; // on close
        double sells = 0.0;
        for (const auto& id : bucket) {
            const Order& order = orders_[id.id - 1];
            const double unfilled = order.quantity - order.filled_quantity;
            if (order.type == OrderType::Market) {
                position += order.side == OrderSide::Buy ? unfilled : -unfilled;
            } else if (is_on_close(order)) {
                (order.side == OrderSide::Buy ? buys : sells) += unfilled;
            }
        }
        const bool exits_only = buys <= closable(OrderSide::Buy, position) + 1e-10 &&
                                sells <= closable(OrderSide::Sell, position) + 1e-10;
        const auto group = [&](OrderId id) {
            const Order& order = orders_[id.id - 1];
            if (order.type == OrderType::Market) {
                return 0;
            }
            return exits_only && is_on_close(order) ? 2 : 1;
        };
        queue_.assign(bucket.begin(), bucket.end());
        if (!std::ranges::is_sorted(queue_, {}, group)) {
            std::ranges::stable_sort(queue_, {}, group);
        }
    }

    /// Returns the new position.
    auto apply_to_position(const Fill& fill) -> double {
        double& position = positions_[fill.symbol];
        position += fill.side == OrderSide::Buy ? fill.quantity : -fill.quantity;
        if (std::abs(position) < 1e-10) {
            position = 0.0;
        }
        return position;
    }

    /// Make every working stop that fits an opposite `position` a protective one.
    void adopt_protective_stops(const vector<OrderId>& bucket, double position) {
        for (const auto& id : bucket) {
            Order& order = orders_[id.id - 1];
            if (is_live(order) && !order.reduce_only && is_stop_type(order.type)) {
                order.reduce_only = fits_opposite(order, position);
            }
        }
    }

    /// Reduce an exit by quantity that a protective stop has closed in its place.
    static void give_up(Order& order, double quantity) {
        order.quantity -= quantity;
        if (order.quantity <= order.filled_quantity + 1e-10) {
            order.status = OrderStatus::Cancelled;
            order.rejection_reason = "Position closed by protective stop";
        }
    }

    /// What an oversized stop gave up when it filled on the current bar.
    [[nodiscard]] auto cut_within_bar(OrderId id) const -> double {
        const auto it = std::ranges::find_if(
            stop_cuts_, [id](const auto& entry) { return entry.first.id == id.id; });
        return it != stop_cuts_.end() ? it->second : 0.0;
    }

    /// Settle the working orders on `side` once a bar's fills are in and have left
    /// `position`. Protective stops without a position end. If any filled, the other
    /// orders give up what they exceed the position by, but no more than `stopped`:
    /// - a stop larger than the position is cut on its own account. It becomes protective,
    ///   and shares the position, once it fits;
    /// - other exits claim the position together, so they are cut together, newest first.
    void settle_exits(const vector<OrderId>& bucket, OrderSide side, double position,
                      const StoppedQuantity& stopped) {
        const double room = closable(side, position);
        double excess = -room; // of the exits that are not stops
        for (const auto& id : bucket) {
            Order& order = orders_[id.id - 1];
            if (!is_live(order) || order.side != side) {
                continue;
            }
            const double unfilled = order.quantity - order.filled_quantity;
            if (order.reduce_only) {
                if (room <= 0.0) {
                    order.status = OrderStatus::Cancelled;
                    order.rejection_reason = "Protected position closed";
                }
            } else if (!is_stop_type(order.type)) {
                excess += unfilled;
            } else if (const double cut =
                           std::min(stopped.total - cut_within_bar(id), unfilled - room);
                       cut > 1e-10) {
                give_up(order, cut);
                order.reduce_only = is_live(order) && fits_opposite(order, position);
            }
        }

        double to_cut = std::min(stopped.unclaimed, excess);
        for (auto it = bucket.rbegin(); it != bucket.rend() && to_cut > 1e-10; ++it) {
            Order& order = orders_[it->id - 1];
            if (!is_live(order) || order.side != side || is_stop_type(order.type)) {
                continue;
            }
            const double cut = std::min(to_cut, order.quantity - order.filled_quantity);
            give_up(order, cut);
            to_cut -= cut;
        }
    }

    void expire_day_orders(int today) {
        for (auto& [symbol, bucket] : working_by_symbol_) {
            std::erase_if(bucket, [&](OrderId id) {
                Order& order = orders_[id.id - 1];
                if (order.tif != TimeInForce::Day || !order.day_order_date ||
                    *order.day_order_date >= today) {
                    return false;
                }
                order.status = OrderStatus::Cancelled;
                order.rejection_reason = "Day order expired";
                changed_.add(symbol);
                return true;
            });
        }
    }

    [[nodiscard]] auto find_order(OrderId id) -> Order* {
        return id.id >= 1 && id.id <= orders_.size() ? &orders_[id.id - 1] : nullptr;
    }

    [[nodiscard]] auto collect(const vector<OrderId>& ids) const -> vector<Order> {
        vector<Order> result;
        result.reserve(ids.size());
        for (const auto& id : ids) {
            result.push_back(orders_[id.id - 1]);
        }
        return result;
    }

    void remove_from_working(const Order& order) {
        if (auto it = working_by_symbol_.find(order.symbol); it != working_by_symbol_.end()) {
            std::erase(it->second, order.id);
        }
        changed_.add(order.symbol);
    }

    /// Configured commission components are additive (e.g. a per-share fee plus
    /// an ad-valorem tax), with min_commission as a floor on the total.
    [[nodiscard]] auto calculate_commission(const Fill& fill) const -> double {
        const double per_unit = config_.commission_per_share + config_.commission_per_contract;
        const double comm = per_unit * std::abs(fill.quantity) +
                            config_.commission_pct * std::abs(fill.quantity * fill.price);
        return std::max(comm, config_.min_commission);
    }

    BacktestExecutionConfig config_;
    unique_ptr<IFillModel> fill_model_;

    uint64_t next_order_id_{1};
    uint64_t next_fill_id_{1};
    Timestamp current_time_;
    optional<int> current_day_; // UTC day of current_time_ (nullopt = clock never set)

    // Order ids are dense and start at 1, so id - 1 indexes both vectors.
    vector<Order> orders_;
    vector<vector<Fill>> fills_by_order_;
    unordered_map<string, vector<OrderId>> working_by_symbol_; // FIFO within each symbol
    // Scratch for on_bar: one symbol's orders in execution order, and what its oversized
    // stops gave up when they filled
    vector<OrderId> queue_;
    vector<std::pair<OrderId, double>> stop_cuts_;
    vector<Fill> pending_fills_;
    unordered_map<string, double> positions_; // Net filled quantity by symbol
    ChangedSymbols changed_;
};

} // namespace finkit::trading
