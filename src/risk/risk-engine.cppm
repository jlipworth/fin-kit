/// @file risk-engine.cppm
/// @brief Risk engine interface and standard implementation
///
/// Provides pre-trade approval, post-trade checks, and active monitoring.

module;

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

export module finkit.risk:engine;

import :types;
import finkit.types;
import finkit.trading;

export namespace finkit::risk {

using std::map;
using std::optional;
using std::set;
using std::string;
using std::unique_ptr;
using std::vector;

using finkit::trading::Fill;
using finkit::trading::Order;
using finkit::trading::OrderSide;
using finkit::trading::Position;
using finkit::trading::Timestamp;
using finkit::types::Currency;
using finkit::types::currency_to_string;

/// Number of Currency enumerators, for flat per-currency tables.
inline constexpr std::size_t CURRENCY_COUNT = static_cast<std::size_t>(Currency::SEK) + 1;

[[nodiscard]] constexpr auto currency_index(Currency ccy) -> std::size_t {
    return static_cast<std::size_t>(ccy);
}

// ============================================================================
// FX Rate Provider Interface (for multi-currency)
// ============================================================================

class IFXRateProvider {
public:
    virtual ~IFXRateProvider() = default;

    [[nodiscard]] virtual auto rate(Currency from, Currency to) const -> double = 0;
    [[nodiscard]] virtual auto convert(double amount, Currency from,
                                       Currency to) const -> double = 0;
};

/// Simple static FX rate provider. Unset pairs convert at 1.0.
class StaticFXProvider : public IFXRateProvider {
public:
    StaticFXProvider() {
        for (auto& row : rates_) {
            row.fill(1.0);
        }
    }

    void set_rate(Currency from, Currency to, double rate) {
        rates_[currency_index(from)][currency_index(to)] = rate;
        rates_[currency_index(to)][currency_index(from)] = 1.0 / rate;
    }

    [[nodiscard]] auto rate(Currency from, Currency to) const -> double override {
        return from == to ? 1.0 : rates_[currency_index(from)][currency_index(to)];
    }

    [[nodiscard]] auto convert(double amount, Currency from, Currency to) const -> double override {
        return amount * rate(from, to);
    }

private:
    std::array<std::array<double, CURRENCY_COUNT>, CURRENCY_COUNT> rates_{};
};

// ============================================================================
// Portfolio Interface (for risk calculations)
// ============================================================================

class IPortfolio {
public:
    virtual ~IPortfolio() = default;

    [[nodiscard]] virtual auto positions() const -> const map<string, Position>& = 0;
    [[nodiscard]] virtual auto position(const string& symbol) const -> optional<Position> = 0;
    [[nodiscard]] virtual auto nav(const IFXRateProvider& fx) const -> double = 0;
    [[nodiscard]] virtual auto cash(Currency ccy) const -> double = 0;
    [[nodiscard]] virtual auto high_water_mark() const -> double = 0;

    /// Currency that nav() is expressed in; every exposure is converted to it.
    [[nodiscard]] virtual auto base_currency() const -> Currency { return Currency::USD; }

    /// Last observed market price of a symbol, held or not (0 = never observed).
    /// Lets notional limits price the first order in a symbol.
    [[nodiscard]] virtual auto last_price(const string& symbol) const -> double {
        const auto& book = positions();
        auto it = book.find(symbol);
        return it != book.end() ? it->second.market_price : 0.0;
    }
};

// ============================================================================
// Risk Engine Interface
// ============================================================================

class IRiskEngine {
public:
    virtual ~IRiskEngine() = default;

    // Mode 1: Pre/Post Trade Checks (Synchronous)
    [[nodiscard]] virtual auto check_pre_trade(const Order& order, const IPortfolio& portfolio,
                                               const IFXRateProvider& fx) -> RiskCheckResult = 0;

    [[nodiscard]] virtual auto check_post_trade(const Fill& fill, const IPortfolio& portfolio,
                                                const IFXRateProvider& fx) -> RiskCheckResult = 0;

    // Mode 2: Active Monitoring (Asynchronous)
    [[nodiscard]] virtual auto monitor(const IPortfolio& portfolio, const IFXRateProvider& fx,
                                       Timestamp now) -> vector<RiskActionEvent> = 0;

    /// monitor() for callers that have already computed portfolio.nav(fx).
    [[nodiscard]] virtual auto monitor_at_nav(const IPortfolio& portfolio,
                                              const IFXRateProvider& fx, Timestamp now,
                                              double /*nav*/) -> vector<RiskActionEvent> {
        return monitor(portfolio, fx, now);
    }

    /// Start a trading day for daily-loss tracking; `start_nav` is the previous
    /// close. Called before any of the day's orders are submitted.
    virtual void begin_trading_day(double /*start_nav*/, Timestamp /*now*/) {}

    // Configuration
    virtual void update_limits(const RiskLimits& limits) = 0;
    [[nodiscard]] virtual auto get_limits() const -> const RiskLimits& = 0;

    // Analytics
    [[nodiscard]] virtual auto get_metrics(const IPortfolio& portfolio,
                                           const IFXRateProvider& fx) const -> RiskMetrics = 0;

    // State
    [[nodiscard]] virtual auto get_state() const -> PortfolioState = 0;
    [[nodiscard]] virtual auto is_symbol_locked(const string& symbol) const -> bool = 0;

    /// Re-arm after a completed liquidation: clears the liquidation state and
    /// any symbol locks. On the interface so callers that own the engine via
    /// IRiskEngine (e.g. the backtest engine) can actually reach it — without
    /// this, locks leak for the remainder of the run.
    virtual void reset_liquidation() {}

    /// Forget all run state (keeping configuration) so the engine can be reused
    /// for an independent run.
    virtual void reset() { reset_liquidation(); }
};

// ============================================================================
// Standard Risk Engine Implementation
// ============================================================================

class StandardRiskEngine : public IRiskEngine {
public:
    explicit StandardRiskEngine(RiskConfig config = {}) : config_(std::move(config)) {}

    [[nodiscard]] auto check_pre_trade(const Order& order, const IPortfolio& portfolio,
                                       const IFXRateProvider& fx) -> RiskCheckResult override {
        RiskCheckResult result;

        // NaN compares false with every limit below and a negative quantity trades
        // the opposite side, so neither may reach the limit checks.
        if (!(std::isfinite(order.quantity) && order.quantity > 0.0)) {
            result.decision = RiskDecision::Reject;
            result.reason = "Order quantity must be positive and finite";
            return result;
        }

        // Check if we're in liquidation mode
        if (state_ == PortfolioState::Liquidating) {
            auto pos = portfolio.position(order.symbol);
            // "Reducing" means moving |position| toward zero WITHOUT crossing:
            // the order must be opposite-side and no larger than the open
            // quantity (a buy of 1000 against a 10-share short is not reducing,
            // it flips the book long).
            bool is_reducing = pos.has_value() &&
                               ((pos->quantity > 0 && order.side == OrderSide::Sell) ||
                                (pos->quantity < 0 && order.side == OrderSide::Buy)) &&
                               order.quantity <= std::abs(pos->quantity) + 1e-9;

            if (!is_reducing) {
                result.decision = RiskDecision::Reject;
                result.reason = "Portfolio in liquidation mode - only reducing orders allowed";
                result.conflicts_with_liquidation = true;
                return result;
            }
        }

        // The engine's own liquidation orders must bypass the symbol locks (which
        // exist to keep OTHER order flow away from positions being liquidated)
        // and the limit checks — otherwise forced liquidation deadlocks on its
        // own lock. The bypass holds only for a symbol this engine is currently
        // liquidating, and the gate above has already established that the order
        // purely reduces the position.
        if (order.is_risk_liquidation && state_ == PortfolioState::Liquidating &&
            locked_symbols_.contains(order.symbol)) {
            return result; // Allow
        }

        // Check if symbol is locked
        if (locked_symbols_.contains(order.symbol)) {
            result.decision = RiskDecision::Reject;
            result.reason = "Symbol " + order.symbol + " is locked for liquidation";
            result.conflicts_with_liquidation = true;
            return result;
        }

        // Check halted state
        if (state_ == PortfolioState::Halted) {
            result.decision = RiskDecision::Reject;
            result.reason = "Trading halted";
            return result;
        }

        const Exposure exp = make_exposure(order, portfolio, fx);

        // 1. Sizing limits: each can only shrink the order. Every later check
        //    sees the already-reduced quantity.
        double qty = order.quantity;
        check_quantity_limit(exp, position_limits(order.symbol).max_quantity, qty, result);
        check_liquidity_limits(exp, qty, result);
        if (result.decision == RiskDecision::Reject) {
            result.adjusted_quantity.reset();
            return result;
        }

        // 2. Exposure limits: pass/fail on the final quantity. An order that only
        //    shrinks the position is never blocked, even if the book is still
        //    over a limit afterwards.
        if (!exp.is_reducing(qty)) {
            check_exposure_limits(order, exp, qty, portfolio, fx, result);
        }
        if (result.decision == RiskDecision::Reject) {
            result.adjusted_quantity.reset();
        } else if (result.decision == RiskDecision::Reduce) {
            result.adjusted_quantity = qty;
        }
        return result;
    }

    [[nodiscard]] auto check_post_trade(const Fill& /*fill*/, const IPortfolio& /*portfolio*/,
                                        const IFXRateProvider& /*fx*/
                                        ) -> RiskCheckResult override {
        // Post-trade checks are primarily for logging/alerting
        // The trade has already executed
        RiskCheckResult result;
        return result;
    }

    [[nodiscard]] auto monitor(const IPortfolio& portfolio, const IFXRateProvider& fx,
                               Timestamp now) -> vector<RiskActionEvent> override {
        return monitor_at_nav(portfolio, fx, now, portfolio.nav(fx));
    }

    [[nodiscard]] auto monitor_at_nav(const IPortfolio& portfolio, const IFXRateProvider& /*fx*/,
                                      Timestamp now,
                                      double nav) -> vector<RiskActionEvent> override {
        vector<RiskActionEvent> actions;

        // After a completed liquidation the drawdown limit is measured from the
        // NAV at re-arm. Measuring it from the portfolio's all-time high would
        // leave the breach permanently in force, and any new position would be
        // liquidated on the very next call.
        if (rearm_pending_) {
            if (nav > 0.0) {
                drawdown_reference_ = nav;
                rearm_pending_ = false;
            } else if (is_flat(portfolio)) {
                // Insolvent with nothing left to liquidate: trading cannot resume.
                rearm_pending_ = false;
                halt_insolvent("NAV is not positive after liquidation", now, actions);
            }
            // else: insolvent with open risk; the portfolio high re-triggers below
        } else if (drawdown_reference_) {
            drawdown_reference_ = std::max(*drawdown_reference_, nav);
        }

        // Check drawdown limit. NOTE: nav <= 0 must NOT short-circuit here —
        // a wiped-out (or negative) NAV is a drawdown of >= 100% and is exactly
        // when liquidation matters most. The state latch below ensures the
        // Liquidate event fires once per breach, not on every monitor() call.
        const double hwm = drawdown_reference_.value_or(portfolio.high_water_mark());
        if (hwm > 0 && state_ != PortfolioState::Liquidating && state_ != PortfolioState::Halted) {
            double drawdown = (hwm - nav) / hwm;

            const bool breached = drawdown > config_.limits.pnl.max_drawdown_pct;
            if (breached && is_flat(portfolio)) {
                // Nothing to liquidate, so there is no liquidation to wait for: go
                // straight to where a completed one would end up.
                if (nav > 0.0) {
                    drawdown_reference_ = nav;
                    RiskActionEvent event;
                    event.action = RiskActionEvent::Action::Alert;
                    event.limit_name = "max_drawdown";
                    event.reason = drawdown_reason(drawdown) + " with no open positions";
                    event.timestamp = now;
                    actions.push_back(std::move(event));
                } else {
                    halt_insolvent("NAV is not positive and no positions are open", now, actions);
                }
            } else if (breached) {
                state_ = PortfolioState::Liquidating;
                active_liquidation_reason_ = drawdown_reason(drawdown);

                RiskActionEvent event;
                event.action = RiskActionEvent::Action::Liquidate;
                event.limit_name = "max_drawdown";
                event.reason = active_liquidation_reason_;
                event.timestamp = now;

                for (const auto& [symbol, pos] : portfolio.positions()) {
                    if (!pos.is_flat()) {
                        locked_symbols_.insert(symbol);
                        event.affected_symbols.push_back(symbol);

                        // Generate liquidation order
                        Order liq_order;
                        liq_order.symbol = symbol;
                        liq_order.side = pos.is_long() ? OrderSide::Sell : OrderSide::Buy;
                        liq_order.quantity = std::abs(pos.quantity);
                        // Must rest until done: an expired liquidation order would
                        // leave the symbol locked with the position still open.
                        liq_order.tif = finkit::trading::TimeInForce::GTC;
                        liq_order.is_risk_liquidation = true;
                        liq_order.metadata["source"] = "risk_liquidation"; // informational only
                        event.generated_orders.push_back(liq_order);
                    }
                }

                actions.push_back(std::move(event));
            }
        }

        // Check daily loss limit. Callers that do not announce days through
        // begin_trading_day() get them inferred from the UTC date of `now`.
        if (const int day = finkit::trading::utc_day_number(now); trading_day_ != day) {
            begin_trading_day(last_nav_.value_or(nav), now);
        }
        last_nav_ = nav;
        if (!daily_loss_breached_ && daily_loss_exceeded(nav)) {
            daily_loss_breached_ = true;
            RiskActionEvent event;
            event.action = RiskActionEvent::Action::Alert;
            event.limit_name = "max_daily_loss";
            event.reason = "Daily loss " + std::to_string(-daily_pnl_pct(nav) * 100.0) +
                           "% exceeds limit " +
                           std::to_string(config_.limits.pnl.max_daily_loss_pct * 100.0) + "%";
            event.timestamp = now;
            actions.push_back(std::move(event));
        }

        return actions;
    }

    void begin_trading_day(double start_nav, Timestamp now) override {
        trading_day_ = finkit::trading::utc_day_number(now);
        day_start_nav_ = start_nav;
        daily_loss_breached_ = false;
    }

    void update_limits(const RiskLimits& limits) override { config_.limits = limits; }

    [[nodiscard]] auto get_limits() const -> const RiskLimits& override { return config_.limits; }

    [[nodiscard]] auto get_metrics(const IPortfolio& portfolio,
                                   const IFXRateProvider& fx) const -> RiskMetrics override {
        RiskMetrics metrics;

        double nav = portfolio.nav(fx);
        const Currency base = portfolio.base_currency();

        for (const auto& [symbol, pos] : portfolio.positions()) {
            double notional = fx.convert(
                pos.notional(), denomination_currency(lookup_info(symbol), &pos, base), base);

            metrics.gross_exposure += notional;
            if (pos.is_long()) {
                metrics.long_exposure += notional;
                metrics.net_exposure += notional;
            } else {
                metrics.short_exposure += notional;
                metrics.net_exposure -= notional;
            }
        }

        metrics.net_exposure = std::abs(metrics.net_exposure);
        metrics.leverage = nav > 0 ? metrics.gross_exposure / nav : 0.0;

        double hwm = portfolio.high_water_mark();
        if (hwm > 0) {
            metrics.drawdown_pct = (hwm - nav) / hwm;
        }
        metrics.daily_pnl_pct = daily_pnl_pct(nav);

        return metrics;
    }

    [[nodiscard]] auto get_state() const -> PortfolioState override { return state_; }

    [[nodiscard]] auto is_symbol_locked(const string& symbol) const -> bool override {
        return locked_symbols_.contains(symbol);
    }

    /// Clears the liquidation state and locks. If a liquidation was in progress,
    /// the next monitor() call restarts drawdown measurement from its NAV.
    void reset_liquidation() override {
        rearm_pending_ = rearm_pending_ || state_ == PortfolioState::Liquidating;
        state_ = PortfolioState::Normal;
        locked_symbols_.clear();
        active_liquidation_reason_.clear();
    }

    void reset() override {
        state_ = PortfolioState::Normal;
        locked_symbols_.clear();
        active_liquidation_reason_.clear();
        rearm_pending_ = false;
        drawdown_reference_.reset();
        trading_day_.reset();
        day_start_nav_ = 0.0;
        last_nav_.reset();
        daily_loss_breached_ = false;
    }

private:
    static constexpr double QTY_EPS = 1e-10;

    /// The order's symbol: current position, price and reference data, gathered
    /// once per check_pre_trade and shared by every limit check.
    struct Exposure {
        const InstrumentRiskInfo* info{nullptr}; // nullptr = no reference data
        Currency currency{Currency::USD};        // Denomination currency
        Currency base{Currency::USD};            // Portfolio base currency
        double direction{1.0};                   // +1 buy, -1 sell
        double current_qty{0.0};
        double unit_value{0.0}; // Base-currency value of one unit (0 = no price known)

        [[nodiscard]] auto qty_after(double order_qty) const -> double {
            return current_qty + direction * order_qty;
        }
        /// |position| grows.
        [[nodiscard]] auto is_increasing(double order_qty) const -> bool {
            return std::abs(qty_after(order_qty)) > std::abs(current_qty);
        }
        /// The position changes sign: the old one is closed and a new one opened.
        [[nodiscard]] auto crosses_zero(double order_qty) const -> bool {
            const double after = qty_after(order_qty);
            return std::abs(after) > QTY_EPS && after * current_qty < 0.0;
        }
        /// |position| does not grow and the position does not change sign.
        [[nodiscard]] auto is_reducing(double order_qty) const -> bool {
            return !crosses_zero(order_qty) && !is_increasing(order_qty);
        }
        /// Largest order that keeps |position| <= cap. SIGNED: a buy may add up to
        /// (cap - current), a sell up to (cap + current) — e.g. a 50-share short
        /// with cap 100 leaves a buy headroom of 150 (final position +100).
        [[nodiscard]] auto headroom(double cap) const -> double {
            return cap - direction * current_qty;
        }
    };

    /// Base-currency exposure of the rest of the book (the order's own symbol
    /// excluded), collected in a single pass over the positions.
    struct BookTotals {
        double long_exposure{0.0};
        double short_exposure{0.0};
        double sector_gross{0.0};   // Same sector as the order's symbol
        double currency_gross{0.0}; // Same denomination currency
    };

    [[nodiscard]] auto lookup_info(const string& symbol) const -> const InstrumentRiskInfo* {
        auto it = config_.instrument_info.find(symbol);
        return it != config_.instrument_info.end() ? &it->second : nullptr;
    }

    [[nodiscard]] auto position_limits(const string& symbol) const -> const PositionLimits& {
        auto it = config_.limits.position_limits.find(symbol);
        return it != config_.limits.position_limits.end() ? it->second
                                                          : config_.limits.default_position_limits;
    }

    [[nodiscard]] static auto is_flat(const IPortfolio& portfolio) -> bool {
        const auto& book = portfolio.positions();
        return std::all_of(book.begin(), book.end(),
                           [](const auto& entry) { return entry.second.is_flat(); });
    }

    /// Denomination currency of a symbol: reference data, else the live position
    /// (nullptr = none), else the portfolio base currency.
    [[nodiscard]] static auto denomination_currency(const InstrumentRiskInfo* info,
                                                    const Position* pos,
                                                    Currency base) -> Currency {
        return info != nullptr ? info->currency : pos != nullptr ? pos->currency : base;
    }

    [[nodiscard]] auto drawdown_reason(double drawdown) const -> string {
        return "Drawdown " + std::to_string(drawdown * 100.0) + "% exceeds limit " +
               std::to_string(config_.limits.pnl.max_drawdown_pct * 100.0) + "%";
    }

    /// Stop trading for good: no capital is left and there is nothing to liquidate.
    void halt_insolvent(string reason, Timestamp now, vector<RiskActionEvent>& actions) {
        state_ = PortfolioState::Halted;
        RiskActionEvent event;
        event.action = RiskActionEvent::Action::Halt;
        event.limit_name = "insolvent";
        event.reason = std::move(reason);
        event.timestamp = now;
        actions.push_back(std::move(event));
    }

    [[nodiscard]] auto make_exposure(const Order& order, const IPortfolio& portfolio,
                                     const IFXRateProvider& fx) const -> Exposure {
        // One symbol only: positions() may be costly for a derived portfolio view.
        const optional<Position> held = portfolio.position(order.symbol);
        const Position* pos = held ? &*held : nullptr;

        Exposure exp;
        exp.info = lookup_info(order.symbol);
        exp.base = portfolio.base_currency();
        exp.currency = denomination_currency(exp.info, pos, exp.base);
        exp.direction = order.side == OrderSide::Buy ? 1.0 : -1.0;
        exp.current_qty = pos != nullptr ? pos->quantity : 0.0;

        // Best available mark: the position's price, else the last price observed
        // for the symbol, else the order's own limit. A market order in a symbol
        // never seen has no price; its own notional then counts as 0.
        double price = pos != nullptr ? pos->market_price : 0.0;
        if (!(price > 0.0)) {
            price = portfolio.last_price(order.symbol);
        }
        if (!(price > 0.0)) {
            price = order.limit_price.value_or(0.0);
        }
        exp.unit_value = price > 0.0 ? fx.convert(price, exp.currency, exp.base) : 0.0;
        return exp;
    }

    /// Shrink `qty` to `max_qty` because of `limit_name`, or reject if nothing
    /// may be traded.
    static void cap_quantity(double& qty, double max_qty, const char* limit_name,
                             const char* reduce_reason, const char* reject_reason,
                             RiskCheckResult& result) {
        result.violated_limits.emplace_back(limit_name);
        if (max_qty > QTY_EPS) {
            qty = std::min(qty, max_qty);
            if (result.decision == RiskDecision::Allow) {
                result.decision = RiskDecision::Reduce;
                result.reason = reduce_reason;
            }
        } else if (result.decision != RiskDecision::Reject) {
            result.decision = RiskDecision::Reject;
            result.reason = reject_reason;
        }
    }

    static void reject(string reason, string limit_name, RiskCheckResult& result) {
        if (result.decision != RiskDecision::Reject) {
            result.decision = RiskDecision::Reject;
            result.reason = std::move(reason);
        }
        result.violated_limits.push_back(std::move(limit_name));
    }

    static void check_quantity_limit(const Exposure& exp, double cap, double& qty,
                                     RiskCheckResult& result) {
        if (cap > 0.0 && !exp.is_reducing(qty) && std::abs(exp.qty_after(qty)) > cap) {
            cap_quantity(qty, exp.headroom(cap), "position.max_quantity",
                         "Exceeds max quantity limit", "Exceeds max quantity limit", result);
        }
    }

    void check_liquidity_limits(const Exposure& exp, double& qty, RiskCheckResult& result) const {
        const auto& lim = config_.limits.liquidity;
        const double adv = exp.info != nullptr ? exp.info->adv : 0.0;
        if (adv <= 0.0) {
            return; // unknown liquidity -> not enforced
        }
        constexpr const char* REDUCED = "Order reduced to satisfy liquidity limits";
        constexpr const char* REJECTED = "Exceeds liquidity (ADV) limits";

        // (a) single-order participation cap (applies to buys AND sells - market impact)
        if (const double cap = lim.max_order_adv_pct * adv; cap > 0.0 && qty > cap) {
            cap_quantity(qty, cap, "liquidity.max_order_adv_pct", REDUCED, REJECTED, result);
        }
        // (b) resulting-position cap
        if (const double cap = lim.max_adv_pct * adv;
            cap > 0.0 && !exp.is_reducing(qty) && std::abs(exp.qty_after(qty)) > cap) {
            cap_quantity(qty, exp.headroom(cap), "liquidity.max_adv_pct", REDUCED, REJECTED,
                         result);
        }
    }

    [[nodiscard]] auto book_totals(const string& symbol, const Exposure& exp,
                                   const IPortfolio& portfolio, const IFXRateProvider& fx,
                                   bool by_sector, bool by_currency) const -> BookTotals {
        BookTotals totals;
        const string& sector = sector_of(exp.info);
        for (const auto& [sym, p] : portfolio.positions()) {
            if (p.is_flat() || sym == symbol) {
                continue;
            }
            const InstrumentRiskInfo* info = lookup_info(sym);
            const Currency currency = denomination_currency(info, &p, exp.base);
            const double notional = fx.convert(p.notional(), currency, exp.base);
            (p.is_long() ? totals.long_exposure : totals.short_exposure) += notional;
            if (by_sector && sector_of(info) == sector) {
                totals.sector_gross += notional;
            }
            if (by_currency && currency == exp.currency) {
                totals.currency_gross += notional;
            }
        }
        return totals;
    }

    [[nodiscard]] static auto sector_of(const InstrumentRiskInfo* info) -> const string& {
        static const string UNCLASSIFIED;
        return info != nullptr ? info->sector : UNCLASSIFIED;
    }

    /// Whether `exposure` is more than `limit` times NAV. Without positive NAV there
    /// is no capital to support any exposure, so all of it is over the limit.
    [[nodiscard]] static auto exceeds_nav_multiple(double exposure, double nav,
                                                   double limit) -> bool {
        return nav > 0.0 ? exposure / nav > limit : exposure > 0.0;
    }

    /// Pass/fail limits on the position and book that `qty` would produce. Only
    /// called for orders that are not purely reducing.
    void check_exposure_limits(const Order& order, const Exposure& exp, double qty,
                               const IPortfolio& portfolio, const IFXRateProvider& fx,
                               RiskCheckResult& result) const {
        const PositionLimits& pos_lim = position_limits(order.symbol);
        const PortfolioLimits& pf_lim = config_.limits.portfolio;
        const ConcentrationLimits& conc = config_.limits.concentration;

        const string& sector = sector_of(exp.info);
        double sector_limit = conc.default_max_sector_pct;
        if (auto it = conc.max_sector_pct.find(sector); it != conc.max_sector_pct.end()) {
            sector_limit = it->second;
        }
        double currency_limit = conc.default_max_currency_pct;
        if (auto it = conc.max_currency_pct.find(exp.currency); it != conc.max_currency_pct.end()) {
            currency_limit = it->second;
        }
        const bool by_sector = sector_limit < 1.0;
        const bool by_currency = currency_limit < 1.0;
        const bool by_daily_loss = config_.limits.pnl.max_daily_loss_pct < 1.0;

        // Compute each aggregate at most once, and only if some limit needs it.
        const bool needs_nav = pos_lim.max_concentration_pct < 1.0 || pf_lim.max_leverage > 0.0 ||
                               by_sector || by_currency || by_daily_loss;
        const bool needs_book = pf_lim.max_gross_exposure > 0.0 || pf_lim.max_leverage > 0.0 ||
                                pf_lim.max_net_exposure > 0.0 || pf_lim.max_long_exposure > 0.0 ||
                                pf_lim.max_short_exposure > 0.0 || by_sector || by_currency;
        const double nav = needs_nav ? portfolio.nav(fx) : 0.0;
        const BookTotals rest =
            needs_book ? book_totals(order.symbol, exp, portfolio, fx, by_sector, by_currency)
                       : BookTotals{};

        const double old_value = exp.current_qty * exp.unit_value; // signed
        const double new_value = exp.qty_after(qty) * exp.unit_value;
        const double new_notional = std::abs(new_value);

        if (by_daily_loss && (daily_loss_breached_ || daily_loss_exceeded(nav))) {
            reject("Daily loss limit reached - only reducing orders allowed",
                   "pnl.max_daily_loss_pct", result);
        }

        // Limits on absolute exposure. These also bind when the order flips the
        // position to a smaller one on the other side: that is new exposure.
        if (pos_lim.max_notional > 0.0 && new_notional > pos_lim.max_notional) {
            reject("Exceeds max notional limit", "position.max_notional", result);
        }
        if (pos_lim.max_concentration_pct < 1.0 &&
            exceeds_nav_multiple(new_notional, nav, pos_lim.max_concentration_pct)) {
            reject("Exceeds concentration limit", "position.max_concentration", result);
        }
        if (by_sector &&
            exceeds_nav_multiple(rest.sector_gross + new_notional, nav, sector_limit)) {
            reject("Exceeds sector concentration limit",
                   "concentration.sector." + (sector.empty() ? string("UNCLASSIFIED") : sector),
                   result);
        }
        if (by_currency &&
            exceeds_nav_multiple(rest.currency_gross + new_notional, nav, currency_limit)) {
            reject("Exceeds currency concentration limit",
                   "concentration.currency." + currency_to_string(exp.currency), result);
        }

        const double new_gross = rest.long_exposure + rest.short_exposure + new_notional;
        if (pf_lim.max_gross_exposure > 0.0 && new_gross > pf_lim.max_gross_exposure) {
            reject("Exceeds max gross exposure", "portfolio.max_gross_exposure", result);
        }
        if (pf_lim.max_leverage > 0.0 &&
            exceeds_nav_multiple(new_gross, nav, pf_lim.max_leverage)) {
            reject("Exceeds max leverage", "portfolio.max_leverage", result);
        }

        // Directional limits: only an order that worsens the measure is blocked.
        auto worsens = [](double before, double after, double limit) {
            return limit > 0.0 && after > limit && after > before;
        };
        const double rest_net = rest.long_exposure - rest.short_exposure;
        double net_before = std::abs(rest_net + old_value);
        if (exp.crosses_zero(qty)) {
            // Closing the old position is always allowed, so the opening leg must
            // also stand on its own, measured from the book with the symbol flat.
            net_before = std::min(net_before, std::abs(rest_net));
        }
        if (worsens(net_before, std::abs(rest_net + new_value), pf_lim.max_net_exposure)) {
            reject("Exceeds max net exposure", "portfolio.max_net_exposure", result);
        }
        if (worsens(rest.long_exposure + std::max(old_value, 0.0),
                    rest.long_exposure + std::max(new_value, 0.0), pf_lim.max_long_exposure)) {
            reject("Exceeds max long exposure", "portfolio.max_long_exposure", result);
        }
        if (worsens(rest.short_exposure + std::max(-old_value, 0.0),
                    rest.short_exposure + std::max(-new_value, 0.0), pf_lim.max_short_exposure)) {
            reject("Exceeds max short exposure", "portfolio.max_short_exposure", result);
        }
    }

    /// P&L since the start of the trading day as a fraction of starting NAV
    /// (0 until a day with a positive starting NAV has begun).
    [[nodiscard]] auto daily_pnl_pct(double nav) const -> double {
        return trading_day_ && day_start_nav_ > 0.0 ? (nav - day_start_nav_) / day_start_nav_ : 0.0;
    }

    [[nodiscard]] auto daily_loss_exceeded(double nav) const -> bool {
        const double limit = config_.limits.pnl.max_daily_loss_pct;
        return limit < 1.0 && -daily_pnl_pct(nav) > limit;
    }

    RiskConfig config_;
    PortfolioState state_{PortfolioState::Normal};
    set<string> locked_symbols_;
    string active_liquidation_reason_;

    // Drawdown re-arm after a completed liquidation.
    bool rearm_pending_{false};           // Next monitor() rebases the reference
    optional<double> drawdown_reference_; // Overrides the portfolio high once rebased

    // Daily-loss tracking.
    optional<int> trading_day_; // UTC day number
    double day_start_nav_{0.0};
    optional<double> last_nav_;
    bool daily_loss_breached_{false}; // Latched for the rest of the day
};

} // namespace finkit::risk
