/// @file risk-types.cppm
/// @brief Risk types - limits, breaches, events
///
/// Core types for risk management configuration and monitoring.

module;

#include <chrono>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

export module finkit.risk:types;

import finkit.types;
import finkit.trading;

export namespace finkit::risk {

using std::map;
using std::optional;
using std::string;
using std::vector;

using finkit::trading::Fill;
using finkit::trading::Order;
using finkit::trading::Timestamp;
using finkit::types::AssetClass;
using finkit::types::Currency;

/// Number of Currency enumerators, for flat per-currency tables.
inline constexpr std::size_t CURRENCY_COUNT = static_cast<std::size_t>(Currency::SEK) + 1;

[[nodiscard]] constexpr auto currency_index(Currency ccy) -> std::size_t {
    return static_cast<std::size_t>(ccy);
}

// ============================================================================
// Risk Check Results
// ============================================================================

enum class RiskDecision { Allow, Reduce, Reject };

/// Result of a pre-trade or post-trade risk check
struct RiskCheckResult {
    RiskDecision decision{RiskDecision::Allow};
    optional<double> adjusted_quantity; // For Reduce decision
    string reason;
    vector<string> violated_limits;
    bool conflicts_with_liquidation{false};
};

// ============================================================================
// Risk Events
// ============================================================================

/// Risk breach event
struct RiskBreachEvent {
    string limit_name;
    string symbol; // Empty for portfolio-level
    double current_value{0.0};
    double limit_value{0.0};
    double breach_amount{0.0};
    enum class Severity { Warning, Breach, Critical } severity{Severity::Breach};
    Timestamp timestamp;
};

/// Risk action event
struct RiskActionEvent {
    enum class Action { Alert, Reduce, Liquidate, Halt } action{Action::Alert};
    string limit_name;
    vector<string> affected_symbols;
    vector<Order> generated_orders;
    string reason;
    Timestamp timestamp;
    /// Orders accepted before the breach that could still open or enlarge a position
    /// must be cancelled. Implied by Liquidate and Halt, which cancel every order.
    bool cancel_risk_increasing{false};
};

// ============================================================================
// Limit Configuration
// ============================================================================

/// Per-symbol position limits. Orders that shrink a position without crossing
/// zero are never blocked by these. An order that crosses zero opens a new
/// position on the other side, which must be within the limits even if it is
/// smaller than the old one.
///
/// Limits on value need a price. While one applies, an order that adds risk in a
/// symbol without any observed price is rejected unless it is a buy with a limit
/// price: a sell limit is a floor, and a market order has no bound at all. The same
/// holds when NAV or the value of the rest of the book is unknown.
struct PositionLimits {
    double max_quantity{0};            // Max shares/contracts (0 = unlimited); orders are reduced
    double max_notional{0};            // Max value in portfolio base ccy (0 = unlimited)
    double max_concentration_pct{1.0}; // Max % of NAV in single position
};

/// Portfolio-level exposure limits, in portfolio base currency (0 = unlimited).
/// Orders that shrink a position without crossing zero are never blocked by these.
///
/// Working orders may or may not fill, so every measure is taken at the worst
/// outcome over them (see ProjectedBook): no combination of fills of accepted orders
/// takes the book past a limit. The exception is net exposure, which fills that close
/// a position can take past its limit by up to the value they close. Any other order
/// is rejected when, once filled, it could leave
///  - gross exposure or leverage above its limit;
///  - net exposure past its limit on the side the order trades towards (a buy:
///    net long; a sell: net short). Moving net back from the other side is allowed;
///  - long (buys) or short (sells) exposure above its limit.
struct PortfolioLimits {
    double max_gross_exposure{0}; // Sum of absolute notionals
    double max_net_exposure{0};   // |Long - Short|
    double max_leverage{0};       // Gross / NAV
    double max_long_exposure{0};  // Sum of long notionals
    double max_short_exposure{0}; // Sum of |short| notionals
};

/// P&L-based limits
struct PnLLimits {
    double max_drawdown_pct{1.0};      // From high-water mark (1.0 = 100%)
    double max_daily_loss_pct{1.0};    // Loss vs start-of-(UTC)-day NAV; once breached, working
                                       // orders that add risk are cancelled and only reducing
                                       // orders pass until the next day (1.0 = disabled)
    double max_trade_loss_pct{1.0};    // Per-trade stop loss. NOT ENFORCED by StandardRiskEngine
    double max_position_loss_pct{1.0}; // Per-position stop loss. NOT ENFORCED (as above)
};

/// Value at Risk limits. NOT ENFORCED by StandardRiskEngine: no return history
/// or covariance reaches the engine. Use finkit.risk:var and check externally.
struct VaRLimits {
    double max_var_1d_99{0};  // 1-day 99% VaR limit
    double max_var_10d_99{0}; // 10-day 99% VaR limit
    double max_expected_shortfall{0};
};

/// Greeks/sensitivity limits. NOT ENFORCED by StandardRiskEngine: positions
/// carry no Greeks.
struct GreeksLimits {
    double max_delta{0}; // Net delta
    double max_gamma{0};
    double max_vega{0};
    double max_theta{0};
    double max_dv01{0}; // Rate sensitivity
};

/// Static per-instrument reference data used by liquidity/concentration checks
/// and the stress framework. Keyed by symbol in RiskConfig::instrument_info.
struct InstrumentRiskInfo {
    AssetClass asset_class{AssetClass::Equity};
    Currency currency{Currency::USD}; // Denomination currency
    string sector;                    // For sector concentration; empty = unclassified
    double adv{0.0};                  // Average daily volume, shares/contracts (0 = unknown)
    double duration{0.0};             // Modified duration in years (for RateBp shocks)
};

/// ADV-based liquidity limits (0 = disabled)
struct LiquidityLimits {
    double max_adv_pct{0.0};       // Max |position| as fraction of ADV, e.g. 0.05
    double max_order_adv_pct{0.0}; // Max single-order quantity as fraction of ADV
};

/// Gross-exposure concentration limits as fraction of NAV (1.0 = disabled)
struct ConcentrationLimits {
    map<string, double> max_sector_pct;     // sector -> max gross/NAV
    double default_max_sector_pct{1.0};     // fallback for sectors not in the map
    map<Currency, double> max_currency_pct; // denomination ccy -> max gross/NAV
    double default_max_currency_pct{1.0};
};

/// Combined risk limits
struct RiskLimits {
    map<string, PositionLimits> position_limits; // Per-symbol or default
    PositionLimits default_position_limits;      // Fallback for unlisted symbols
    PortfolioLimits portfolio;
    PnLLimits pnl;
    VaRLimits var;
    GreeksLimits greeks;
    LiquidityLimits liquidity;
    ConcentrationLimits concentration;
};

// ============================================================================
// Breach Policies
// ============================================================================

enum class BreachPolicy {
    Continue,  // Log warning, allow
    Reject,    // Reject trade
    Reduce,    // Reduce to fit limit
    Liquidate, // Liquidate offending position(s)
    Halt       // Stop backtest/trading
};

/// Handler for a specific limit breach. NOT CONSULTED by StandardRiskEngine,
/// whose response to each limit is fixed (see PositionLimits / PortfolioLimits).
struct BreachHandler {
    string limit_name;
    BreachPolicy policy{BreachPolicy::Reject};
    optional<double> reduce_to_pct; // For Reduce: target % of limit
    bool notify_strategy{true};
};

// ============================================================================
// Risk Configuration
// ============================================================================

struct RiskConfig {
    RiskLimits limits;
    vector<BreachHandler> handlers;

    // Check timing. NOT CONSULTED: every order is checked before it is accepted and
    // the book is monitored after every batch of bars, whatever these say.
    bool check_pre_trade{true};
    bool check_post_trade{true};
    bool check_on_bar{true};
    int check_frequency_bars{1}; // Check every N bars

    map<string, InstrumentRiskInfo> instrument_info; // Per-symbol reference data
};

// ============================================================================
// Risk Metrics
// ============================================================================

/// Current portfolio risk metrics
struct RiskMetrics {
    double gross_exposure{0.0};
    double net_exposure{0.0};
    double long_exposure{0.0};
    double short_exposure{0.0};
    double leverage{0.0};     // Gross / NAV; infinite with exposure but no positive NAV
    double drawdown_pct{0.0}; // From the reference max_drawdown_pct is measured from
    double daily_pnl_pct{0.0};
    map<string, double> position_utilization; // Symbol -> % of limit
    double var_utilization_pct{0.0};
    double dv01_utilization_pct{0.0};
};

// ============================================================================
// Portfolio State
// ============================================================================

enum class PortfolioState {
    Normal,         // Normal trading
    RiskMonitoring, // Elevated monitoring, trading allowed
    Liquidating,    // Active liquidation in progress
    Halted          // No trading allowed
};

} // namespace finkit::risk
