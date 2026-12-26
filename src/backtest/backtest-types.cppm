/// @file backtest-types.cppm
/// @brief Backtest types - configuration, results, portfolio
///
/// Core types for backtest simulation configuration and output.

module;

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <ql/quantlib.hpp>
#include <string>
#include <unordered_map>
#include <vector>

export module finkit.backtest:types;

import finkit.types;
import finkit.trading;
import finkit.risk;

export namespace finkit::backtest {

using std::map;
using std::optional;
using std::string;
using std::vector;

namespace ql = QuantLib;

using finkit::risk::IFXRateProvider;
using finkit::risk::RiskConfig;
using finkit::trading::Fill;
using finkit::trading::Order;
using finkit::trading::Position;
using finkit::trading::Timestamp;
using finkit::types::Currency;

// ============================================================================
// Realism Configuration (Phase 10)
// ============================================================================

/// Per-symbol listing/delisting window for dynamic-universe (survivorship-bias-free) backtests.
/// A bar for the symbol is delivered only when listed_from <= bar.timestamp < delisted_at.
struct ListingWindow {
    optional<Timestamp> listed_from; // nullopt = listed since the beginning of time
    optional<Timestamp> delisted_at; // nullopt = never delists; bars at ts >= delisted_at dropped
};

/// Per-symbol short-selling parameters.
struct BorrowConfig {
    double borrow_rate_bps{0.0}; // Annualized borrow fee in bps of short market value,
                                 // accrued on calendar-day changes with an ACT/360 basis
    bool hard_to_borrow{false};  // If true, any sell that would create or increase a
                                 // short position is rejected pre-trade
};

/// Record of a delisting processed by the engine.
struct DelistingEvent {
    string symbol;
    Timestamp timestamp;           // Engine time when the delisting was processed
    double liquidation_price{0.0}; // Last marked price used to flatten (0 if position was flat)
    double quantity_closed{0.0};   // Signed position quantity that was closed (0 if flat)
    double realized_pnl{0.0};      // P&L realized by the forced liquidation vs avg_cost, in the
                                   // instrument's currency, gross of entry commissions
    int orders_cancelled{0};       // Open orders on the symbol cancelled at delisting
};

// ============================================================================
// Backtest Configuration
// ============================================================================

struct BacktestConfig {
    // First and last UTC calendar date of the run, both inclusive. Bars outside are
    // dropped, so indicator warm-up needs an earlier start_date. An unset (null)
    // date leaves that side open.
    ql::Date start_date;
    ql::Date end_date;
    double initial_capital{1000000.0};
    Currency base_currency{Currency::USD};
    map<Currency, double> initial_cash; // Multi-currency starting cash

    // Execution config
    double slippage_bps{0.5};
    double commission_per_share{0.0};
    double commission_pct{0.0};

    // Execution config (continued)
    double half_spread_bps{0.0}; // Bid/ask half-spread, forwarded to execution engine

    // Dynamic universe: symbol -> listing window. Symbols absent from the map are
    // always active (legacy behavior).
    map<string, ListingWindow> listing_windows;

    // Short-selling: symbol -> borrow parameters. Symbols absent from the map borrow
    // for free and are never hard-to-borrow (legacy behavior).
    map<string, BorrowConfig> borrow;

    // Risk config
    RiskConfig risk;

    // Persistence
    bool persist_trades{true};
    bool persist_equity{true};
    bool persist_positions{true};
    int equity_snapshot_frequency_bars{1}; // Unused: returns are sampled per calendar
                                           // day (per-bar sampling distorted Sharpe
                                           // annualization on multi-bar days)
};

// ============================================================================
// Backtest Results
// ============================================================================

struct BacktestResult {
    string run_id;
    ql::Date start_date;
    ql::Date end_date;

    // Returns
    double total_return_pct{0.0};
    double annualized_return_pct{0.0};
    double cagr{0.0};

    // Risk-adjusted
    double sharpe_ratio{0.0};
    double sortino_ratio{0.0};
    double calmar_ratio{0.0};

    // Drawdown
    double max_drawdown_pct{0.0};
    double max_drawdown_duration_days{0.0};
    double avg_drawdown_pct{0.0};

    // Trade statistics. Counted per fill, in base currency. A closing fill's P&L is
    // net of its own commission and of the entry commission on the quantity it
    // closes; opening fills realize nothing and are neither winners nor losers.
    int total_trades{0};
    int winning_trades{0};
    int losing_trades{0};
    double win_rate{0.0};
    double profit_factor{0.0};
    double avg_trade_pnl{0.0};
    double avg_winner{0.0};
    double avg_loser{0.0};
    double largest_winner{0.0};
    double largest_loser{0.0};
    double avg_holding_period_days{0.0};

    // Risk statistics
    int risk_breaches{0};
    int orders_rejected{0};
    int forced_liquidations{0};

    // Realism statistics (Phase 10)
    int out_of_range_bars_dropped{0};    // Bars outside [start_date, end_date]
    int out_of_order_bars_dropped{0};    // Bars rejected by the look-ahead guard
    int inactive_symbol_bars_dropped{0}; // Bars dropped outside a symbol's listing window
    int non_finite_closes{0};            // Bars whose close was NaN or infinite; the last
                                         // finite one stayed in force
    vector<DelistingEvent> delisting_events;
    double borrow_cost_paid{0.0}; // Total short-borrow fees debited, in base currency

    // Final state
    double final_nav{0.0};
};

// ============================================================================
// Portfolio Implementation
// ============================================================================

/// Cash and positions in multiple currencies.
///
/// Position market value is totalled per currency as marks and fills arrive, so
/// nav() costs one FX conversion per currency however many positions are held.
///
/// Positions are valued at the last finite price observed through mark_to_market().
/// A non-finite price is no observation and a fill price is not a mark, so neither
/// can move the value of shares already held. Until a symbol has been marked, its
/// fills are all there is to go by.
class Portfolio : public finkit::risk::IPortfolio {
public:
    explicit Portfolio(Currency base_ccy = Currency::USD) : base_currency_(base_ccy) {}

    // Cash management
    void deposit(double amount, Currency ccy = Currency::USD) { cash_[ccy] += amount; }

    void withdraw(double amount, Currency ccy = Currency::USD) { cash_[ccy] -= amount; }

    [[nodiscard]] auto cash(Currency ccy) const -> double override {
        auto it = cash_.find(ccy);
        return it != cash_.end() ? it->second : 0.0;
    }

    [[nodiscard]] auto cash_by_currency() const -> const map<Currency, double>& { return cash_; }

    [[nodiscard]] auto base_currency() const -> Currency override { return base_currency_; }

    // Position management
    [[nodiscard]] auto position(const string& symbol) const -> optional<Position> override {
        auto it = positions_.find(symbol);
        return it != positions_.end() ? optional{it->second} : std::nullopt;
    }

    [[nodiscard]] auto positions() const -> const map<string, Position>& override {
        return positions_;
    }

    /// Non-owning lookup; nullptr if the symbol was never traded. Invalidated by
    /// nothing short of destroying the portfolio (positions are never erased).
    [[nodiscard]] auto find_position(const string& symbol) const -> const Position* {
        auto it = positions_.find(symbol);
        return it != positions_.end() ? &it->second : nullptr;
    }

    [[nodiscard]] auto last_price(const string& symbol) const -> double override {
        auto it = quotes_.find(symbol);
        return it != quotes_.end() ? it->second.price.value_or(0.0) : 0.0;
    }

    /// Record an observed price; ignored unless finite. Prices of symbols not held
    /// are remembered too, so that risk checks can value the first order in a symbol.
    void mark_to_market(const string& symbol, double price, Timestamp ts) {
        if (!std::isfinite(price)) {
            return;
        }
        Quote& quote = quotes_[symbol];
        quote.price = price;
        report_change(symbol, quote);
        if (auto it = positions_.find(symbol); it != positions_.end()) {
            Position& pos = it->second;
            const double old_value = market_value(pos);
            pos.market_price = price;
            pos.last_updated = ts;
            update_market_value(pos.currency, market_value(pos) - old_value);
        }
    }

    void apply_fill(const Fill& fill, Currency instrument_ccy = Currency::USD) {
        auto& pos = positions_[fill.symbol];
        const double old_value = market_value(pos);
        const Currency old_ccy = pos.currency;
        pos.symbol = fill.symbol;
        pos.currency = instrument_ccy;

        double fill_value = fill.price * fill.quantity;

        if (fill.side == finkit::trading::OrderSide::Buy) {
            // Buying: increase position, decrease cash
            double old_qty = pos.quantity;

            if (old_qty < -1e-10) {
                // Covering (part of) a short: realize P&L vs the short entry avg_cost
                double covered = std::min(fill.quantity, -old_qty);
                pos.realized_pnl += (pos.avg_cost - fill.price) * covered;
                pos.quantity = old_qty + fill.quantity;
                if (pos.quantity > 1e-10) {
                    pos.avg_cost = fill.price; // buy crossed through zero: long entry
                }
            } else {
                // Opening/increasing a long: weighted-average entry cost
                double old_cost = pos.avg_cost * old_qty;
                pos.quantity += fill.quantity;
                if (std::abs(pos.quantity) > 1e-10) {
                    pos.avg_cost = (old_cost + fill_value) / pos.quantity;
                }
            }

            cash_[instrument_ccy] -= fill_value + fill.commission;
        } else {
            // Selling: decrease position, increase cash
            double old_qty = pos.quantity;

            if (old_qty > 1e-10) {
                // Closing (part of) a long: realize P&L on the closed portion
                double closed = std::min(fill.quantity, old_qty);
                pos.realized_pnl += (fill.price - pos.avg_cost) * closed;
                pos.quantity = old_qty - fill.quantity;
                if (pos.quantity < -1e-10) {
                    pos.avg_cost = fill.price; // sell crossed through zero: short entry
                }
            } else {
                // Opening/increasing a short: weighted-average entry price, no
                // realized P&L (nothing is closed by a short open)
                double old_abs = -old_qty; // >= 0
                pos.quantity = old_qty - fill.quantity;
                pos.avg_cost = (old_abs * pos.avg_cost + fill.quantity * fill.price) /
                               (old_abs + fill.quantity);
            }

            cash_[instrument_ccy] += fill_value - fill.commission;
        }

        // If flat, reset avg cost
        if (std::abs(pos.quantity) < 1e-10) {
            pos.quantity = 0.0;
            pos.avg_cost = 0.0;
        }

        Quote& quote = quotes_[fill.symbol];
        pos.market_price = quote.price.value_or(fill.price);
        report_change(fill.symbol, quote);
        pos.last_updated = fill.fill_time;
        pos.commissions_paid += fill.commission;

        if (old_ccy == instrument_ccy) {
            update_market_value(instrument_ccy, market_value(pos) - old_value);
        } else {
            update_market_value(old_ccy, -old_value);
            update_market_value(instrument_ccy, market_value(pos));
        }
    }

    // Aggregates
    [[nodiscard]] auto nav(const IFXRateProvider& fx) const -> double override {
        double total = 0.0;

        // Sum cash in base currency
        for (const auto& [ccy, amt] : cash_) {
            total += fx.convert(amt, ccy, base_currency_);
        }

        // Sum position values in base currency
        for (std::size_t i = 0; i < market_values_.size(); ++i) {
            if (market_values_[i] != 0.0) {
                total += fx.convert(market_values_[i], static_cast<Currency>(i), base_currency_);
            }
        }

        return total;
    }

    [[nodiscard]] auto gross_exposure(const IFXRateProvider& fx) const -> double {
        double total = 0.0;
        for (const auto& [symbol, pos] : positions_) {
            double notional = pos.notional();
            total += fx.convert(notional, pos.currency, base_currency_);
        }
        return total;
    }

    [[nodiscard]] auto net_exposure(const IFXRateProvider& fx) const -> double {
        double total = 0.0;
        for (const auto& [symbol, pos] : positions_) {
            total += fx.convert(market_value(pos), pos.currency, base_currency_);
        }
        return std::abs(total);
    }

    // High-water mark
    [[nodiscard]] auto high_water_mark() const -> double override { return high_water_mark_; }

    [[nodiscard]] auto drawdown(const IFXRateProvider& fx) const -> double {
        double current_nav = nav(fx);
        if (high_water_mark_ <= 0)
            return 0.0;
        return (high_water_mark_ - current_nav) / high_water_mark_;
    }

    void update_high_water_mark(double nav_value) {
        if (std::isfinite(nav_value) && nav_value > high_water_mark_) {
            high_water_mark_ = nav_value;
        }
    }

    /// Visit each symbol whose position or price changed since the last call.
    template <typename Visitor> void drain_changed_symbols(Visitor&& visit) {
        for (const auto& symbol : changed_) {
            quotes_.at(symbol).change_reported = false;
            visit(symbol);
        }
        changed_.clear();
    }

private:
    struct Quote {
        optional<double> price; // Last finite mark (nullopt = traded but never marked)
        bool change_reported{false};
    };

    /// Queue a symbol for drain_changed_symbols(), once. The flag sits next to the
    /// price because this runs for every bar, and a run without portfolio limits
    /// never drains.
    void report_change(const string& symbol, Quote& quote) {
        if (!quote.change_reported) {
            quote.change_reported = true;
            changed_.push_back(symbol);
        }
    }

    /// Updates between exact re-summations of a currency's market value. Bounds
    /// accumulated floating-point drift at negligible amortized cost.
    static constexpr int RESUM_INTERVAL = 4096;

    /// A closed position is worth exactly 0, whatever its last mark.
    [[nodiscard]] static auto market_value(const Position& pos) -> double {
        return pos.quantity == 0.0 ? 0.0 : pos.quantity * pos.market_price;
    }

    /// Apply a change that has already been made to a position in `ccy`.
    void update_market_value(Currency ccy, double delta) {
        const std::size_t i = finkit::risk::currency_index(ccy);
        market_values_[i] += delta;
        // An overflow poisons the running total: deltas cannot remove it once the
        // price recovers, so rebuild from the positions.
        if (++updates_[i] >= RESUM_INTERVAL || !std::isfinite(market_values_[i])) {
            updates_[i] = 0;
            market_values_[i] = 0.0;
            for (const auto& [symbol, pos] : positions_) {
                if (pos.currency == ccy) {
                    market_values_[i] += market_value(pos);
                }
            }
        }
    }

    Currency base_currency_;
    map<Currency, double> cash_;
    map<string, Position> positions_;
    std::unordered_map<string, Quote> quotes_;
    vector<string> changed_; // Symbols whose quote has change_reported set
    std::array<double, finkit::risk::CURRENCY_COUNT> market_values_{}; // By position currency
    std::array<int, finkit::risk::CURRENCY_COUNT> updates_{};          // Since last re-sum
    double high_water_mark_{0.0};
};

// ============================================================================
// Equity Curve Point
// ============================================================================

struct EquityPoint {
    Timestamp timestamp;
    double nav{0.0};
    double gross_exposure{0.0};
    double net_exposure{0.0};
    double drawdown_pct{0.0};
    double daily_return{0.0};
};

} // namespace finkit::backtest
