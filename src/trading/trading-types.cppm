/// @file trading-types.cppm
/// @brief Trading types - orders, fills, positions
///
/// Core types for order management and execution simulation.

module;

#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

export module finkit.trading:types;

import finkit.types;

export namespace finkit::trading {

using std::map;
using std::optional;
using std::string;
using std::vector;

using finkit::types::AssetClass;
using finkit::types::Currency;
using finkit::types::Timestamp;

// ============================================================================
// Time Helpers
// ============================================================================

/// UTC calendar day of a timestamp, as days since 1970-01-01. All day-boundary
/// logic (Day TIF, daily returns, borrow accrual, daily-loss limits) uses this
/// one definition, so results do not depend on the host timezone or DST.
[[nodiscard]] auto utc_day_number(Timestamp ts) -> int {
    return static_cast<int>(std::chrono::floor<std::chrono::days>(ts).time_since_epoch().count());
}

// ============================================================================
// Order Types
// ============================================================================

/// Unique order identifier
struct OrderId {
    uint64_t id{0};
    bool operator==(const OrderId&) const = default;
    auto operator<=>(const OrderId&) const = default;
};

enum class OrderSide { Buy, Sell };
enum class OrderType { Market, Limit, Stop, StopLimit, MOC, LOC };
enum class OrderStatus { Pending, Submitted, Working, PartialFill, Filled, Cancelled, Rejected };
enum class TimeInForce {
    Day,
    GTC,
    IOC,
    FOK,
    GTD, // Unsupported (Order carries no expiry date): rejected at submission
    OPG  // Unsupported (no opening auction is modelled): rejected at submission
};

/// Order specification
struct Order {
    OrderId id{};
    string symbol{};
    OrderSide side{OrderSide::Buy};
    OrderType type{OrderType::Market};
    double quantity{0.0};
    optional<double> limit_price{};
    optional<double> stop_price{};
    TimeInForce tif{TimeInForce::Day};
    string strategy_id{};
    map<string, string> metadata{};
    Timestamp created_at{};
    OrderStatus status{OrderStatus::Pending};

    // For partial fills
    double filled_quantity{0.0};
    double avg_fill_price{0.0};
    optional<string> rejection_reason{};

    /// Set only by a risk engine on the forced-liquidation orders it generates.
    /// The backtest engine clears it on every strategy-submitted order, so it
    /// cannot be used to opt out of risk checks.
    bool is_risk_liquidation{false};

    /// Day TIF bookkeeping owned by the execution engine: UTC day number (see
    /// utc_day_number) of the first session this order was eligible to trade.
    optional<int> day_order_date{};

    /// Stop-family bookkeeping owned by the execution engine: the trigger has been
    /// touched on an earlier bar. From then on the order behaves as its base
    /// (market/limit) type, even if the market moves back across the stop.
    bool stop_triggered{false};

    /// Protective-stop bookkeeping owned by the execution engine, which overwrites
    /// whatever a caller sets; see BacktestExecutionEngine. Such an order can
    /// close the position but never open one.
    bool reduce_only{false};
};

/// Whether the order type waits for a stop trigger before it can trade.
[[nodiscard]] auto is_stop_type(OrderType type) -> bool {
    return type == OrderType::Stop || type == OrderType::StopLimit;
}

/// Whether the order type carries a binding limit price (Limit, StopLimit
/// after its trigger, and Limit-On-Close).
[[nodiscard]] auto has_limit_semantics(OrderType type) -> bool {
    return type == OrderType::Limit || type == OrderType::StopLimit || type == OrderType::LOC;
}

/// Why an order can never be worked, or nullopt if it can. The one definition of
/// a well-formed order: quantity positive and finite, every price finite, the
/// prices its type needs present, and a supported time in force.
[[nodiscard]] auto order_error(const Order& order) -> optional<string> {
    if (!(std::isfinite(order.quantity) && order.quantity > 0.0)) {
        return "order quantity must be positive and finite";
    }
    if ((order.limit_price && !std::isfinite(*order.limit_price)) ||
        (order.stop_price && !std::isfinite(*order.stop_price))) {
        return "order prices must be finite";
    }
    if (has_limit_semantics(order.type) && !order.limit_price) {
        return "order type requires a limit price";
    }
    if (is_stop_type(order.type) && !order.stop_price) {
        return "order type requires a stop price";
    }
    if (order.tif == TimeInForce::GTD || order.tif == TimeInForce::OPG) {
        return "time in force GTD/OPG is not supported";
    }
    return std::nullopt;
}

/// Symbols touched since the last drain(), each reported once. Lets a derived view
/// refresh exactly what changed instead of being told by every caller.
class ChangedSymbols {
public:
    void add(const string& symbol) { symbols_.insert(symbol); }

    template <typename Visitor> void drain(Visitor&& visit) {
        for (const auto& symbol : symbols_) {
            visit(symbol);
        }
        symbols_.clear();
    }

private:
    std::unordered_set<string> symbols_;
};

/// Order creation helpers. These are pure: created_at is whatever the caller
/// passes (default epoch). The execution engine stamps it on submission.
auto make_market_order(string symbol, OrderSide side, double qty, string strategy_id = "",
                       Timestamp created_at = {}) -> Order {
    return Order{.symbol = std::move(symbol),
                 .side = side,
                 .type = OrderType::Market,
                 .quantity = qty,
                 .strategy_id = std::move(strategy_id),
                 .created_at = created_at};
}

auto make_limit_order(string symbol, OrderSide side, double qty, double price,
                      string strategy_id = "", Timestamp created_at = {}) -> Order {
    return Order{.symbol = std::move(symbol),
                 .side = side,
                 .type = OrderType::Limit,
                 .quantity = qty,
                 .limit_price = price,
                 .strategy_id = std::move(strategy_id),
                 .created_at = created_at};
}

// ============================================================================
// Fill Types
// ============================================================================

/// Execution fill
struct Fill {
    OrderId order_id;
    uint64_t fill_id{0};
    string symbol;
    OrderSide side{OrderSide::Buy};
    double quantity{0.0};
    double price{0.0};
    double commission{0.0};
    Timestamp fill_time;
    bool is_partial{false};
    double cumulative_filled{0.0};
};

// ============================================================================
// Position Types
// ============================================================================

/// Position in a single instrument
struct Position {
    string symbol;
    double quantity{0.0}; // Signed: positive = long, negative = short
    double avg_cost{0.0}; // In instrument's currency
    double market_price{0.0};
    Currency currency{Currency::USD};
    double realized_pnl{0.0}; // Gross of commissions
    Timestamp last_updated;
    double commissions_paid{0.0}; // Cumulative commissions on this symbol's fills

    /// 0 for an exactly flat position, whatever its last mark (0 * NaN is NaN).
    [[nodiscard]] auto notional() const -> double {
        return quantity == 0.0 ? 0.0 : std::abs(quantity * market_price);
    }

    [[nodiscard]] auto unrealized_pnl() const -> double {
        return quantity * (market_price - avg_cost);
    }

    [[nodiscard]] auto net_realized_pnl() const -> double {
        return realized_pnl - commissions_paid;
    }

    [[nodiscard]] auto is_long() const -> bool { return quantity > 0; }
    [[nodiscard]] auto is_short() const -> bool { return quantity < 0; }
    [[nodiscard]] auto is_flat() const -> bool { return std::abs(quantity) < 1e-10; }
};

// ============================================================================
// Market Data Events
// ============================================================================

/// OHLCV bar data
struct BarEvent {
    string symbol;
    Timestamp timestamp;
    double open{0.0};
    double high{0.0};
    double low{0.0};
    double close{0.0};
    double volume{0.0};
    optional<double> vwap;
    optional<int64_t> trade_count;
};

/// Tick data
struct TickEvent {
    string symbol;
    Timestamp timestamp;
    double bid{0.0};
    double ask{0.0};
    double last{0.0};
    double bid_size{0.0};
    double ask_size{0.0};
    double last_size{0.0};
    enum class TickType { Trade, Quote } tick_type{TickType::Quote};
};

// ============================================================================
// Order Book
// ============================================================================

/// Order book tracks orders and fills
class OrderBook {
public:
    void add_order(const Order& order) {
        // Ignore duplicate ids: silently overwriting would reset the stored
        // filled_quantity while fills_by_order_ keeps the old fills, letting
        // order state and fill history diverge.
        orders_.emplace(order.id, order);
    }

    void update_order(OrderId id, OrderStatus status) {
        if (auto it = orders_.find(id); it != orders_.end()) {
            it->second.status = status;
        }
    }

    void apply_fill(const Fill& fill) {
        // A non-positive (or NaN) quantity is not an execution.
        if (!(fill.quantity > 0.0)) {
            return;
        }

        // A terminal order accepts no fills: a late fill must not resurrect a
        // cancelled/rejected order, nor overfill one that is already complete.
        if (auto it = orders_.find(fill.order_id); it != orders_.end()) {
            if (it->second.status == OrderStatus::Cancelled ||
                it->second.status == OrderStatus::Rejected ||
                it->second.status == OrderStatus::Filled) {
                return;
            }
        }

        fills_by_order_[fill.order_id].push_back(fill);
        all_fills_.push_back(fill);

        // Update order
        if (auto it = orders_.find(fill.order_id); it != orders_.end()) {
            it->second.filled_quantity += fill.quantity;
            if (it->second.filled_quantity > 1e-10) {
                double old_value =
                    it->second.avg_fill_price * (it->second.filled_quantity - fill.quantity);
                double new_value = fill.price * fill.quantity;
                it->second.avg_fill_price = (old_value + new_value) / it->second.filled_quantity;
            }

            if (it->second.filled_quantity >= it->second.quantity - 1e-10) {
                it->second.status = OrderStatus::Filled;
            } else {
                it->second.status = OrderStatus::PartialFill;
            }
        }
    }

    [[nodiscard]] auto get_order(OrderId id) -> optional<Order> {
        if (auto it = orders_.find(id); it != orders_.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    [[nodiscard]] auto get_open_orders() -> vector<Order> {
        vector<Order> result;
        for (const auto& [id, order] : orders_) {
            if (order.status == OrderStatus::Working || order.status == OrderStatus::PartialFill ||
                order.status == OrderStatus::Submitted) {
                result.push_back(order);
            }
        }
        return result;
    }

    [[nodiscard]] auto get_fills_for_order(OrderId id) -> vector<Fill> {
        if (auto it = fills_by_order_.find(id); it != fills_by_order_.end()) {
            return it->second;
        }
        return {};
    }

    [[nodiscard]] auto get_all_fills() const -> const vector<Fill>& { return all_fills_; }

private:
    map<OrderId, Order> orders_;
    map<OrderId, vector<Fill>> fills_by_order_;
    vector<Fill> all_fills_;
};

// ============================================================================
// Instrument Abstraction
// ============================================================================

/// Abstract instrument interface
class IInstrument {
public:
    virtual ~IInstrument() = default;

    [[nodiscard]] virtual auto symbol() const -> string = 0;
    [[nodiscard]] virtual auto asset_class() const -> AssetClass = 0;
    [[nodiscard]] virtual auto currency() const -> Currency = 0;
    [[nodiscard]] virtual auto multiplier() const -> double = 0;
    [[nodiscard]] virtual auto tick_size() const -> double = 0;

    [[nodiscard]] virtual auto calculate_pnl(double entry_price, double exit_price,
                                             double quantity) const -> double = 0;
    [[nodiscard]] virtual auto notional_value(double price, double quantity) const -> double = 0;
};

/// Simple equity instrument
class EquityInstrument : public IInstrument {
public:
    explicit EquityInstrument(string sym, Currency ccy = Currency::USD)
        : symbol_(std::move(sym)), currency_(ccy) {}

    [[nodiscard]] auto symbol() const -> string override { return symbol_; }
    [[nodiscard]] auto asset_class() const -> AssetClass override { return AssetClass::Equity; }
    [[nodiscard]] auto currency() const -> Currency override { return currency_; }
    [[nodiscard]] auto multiplier() const -> double override { return 1.0; }
    [[nodiscard]] auto tick_size() const -> double override { return 0.01; }

    [[nodiscard]] auto calculate_pnl(double entry, double exit,
                                     double qty) const -> double override {
        return (exit - entry) * qty;
    }
    [[nodiscard]] auto notional_value(double price, double qty) const -> double override {
        return price * std::abs(qty);
    }

private:
    string symbol_;
    Currency currency_;
};

/// Futures instrument
class FuturesInstrument : public IInstrument {
public:
    FuturesInstrument(string sym, double mult, double tick, Currency ccy = Currency::USD)
        : symbol_(std::move(sym)), multiplier_(mult), tick_size_(tick), currency_(ccy) {}

    [[nodiscard]] auto symbol() const -> string override { return symbol_; }
    [[nodiscard]] auto asset_class() const -> AssetClass override { return AssetClass::Future; }
    [[nodiscard]] auto currency() const -> Currency override { return currency_; }
    [[nodiscard]] auto multiplier() const -> double override { return multiplier_; }
    [[nodiscard]] auto tick_size() const -> double override { return tick_size_; }

    [[nodiscard]] auto calculate_pnl(double entry, double exit,
                                     double qty) const -> double override {
        return (exit - entry) * qty * multiplier_;
    }
    [[nodiscard]] auto notional_value(double price, double qty) const -> double override {
        return price * std::abs(qty) * multiplier_;
    }

private:
    string symbol_;
    double multiplier_;
    double tick_size_;
    Currency currency_;
};

} // namespace finkit::trading
