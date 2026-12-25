/// @file risk-stress.cppm
/// @brief Scenario stress testing: shock definitions, application, predefined scenarios
///
/// First-order (linear) framework: each shock's P&L is computed against the
/// unshocked book and summed; cross terms (e.g. FX x price) are ignored.

module;

#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <vector>

export module finkit.risk:stress;

import :types;
import :engine; // IFXRateProvider
import finkit.types;
import finkit.trading;

export namespace finkit::risk {

using std::map;
using std::optional;
using std::string;
using std::vector;

using finkit::trading::Position;
using finkit::types::AssetClass;
using finkit::types::Currency;

// ============================================================================
// Types
// ============================================================================

enum class ShockType {
    PricePct, // value = fractional price move, e.g. -0.40 for -40%
    RateBp,   // value = parallel rate shift in basis points, e.g. +100.0
    FXPct     // value = fractional move of `currency` vs base, e.g. -0.10 = ccy weakens 10%
};

/// A single shock. Filter semantics:
///  - symbol set -> applies only to that symbol
///  - PricePct/RateBp without a symbol -> positions of asset_class, or ALL
///    positions if that is unset too
///  - FXPct -> positions denominated in `currency`; required unless a symbol is
///    set, in which case it defaults to that symbol's own currency. Base-currency
///    positions carry no FX risk and are never shocked, symbol set or not.
struct Shock {
    ShockType type{ShockType::PricePct};
    double value{0.0};
    optional<string> symbol;
    optional<AssetClass> asset_class;
    optional<Currency> currency; // FXPct only
};

/// A named collection of shocks applied jointly (additively)
struct Scenario {
    string name;
    string description;
    vector<Shock> shocks;
};

/// Per-position stress impact (base currency)
struct PositionImpact {
    string symbol;
    double base_value{0.0};    // signed pre-shock exposure, base ccy
    double shocked_value{0.0}; // base_value + pnl
    double pnl{0.0};
};

/// Result of applying one scenario
struct StressResult {
    string scenario_name;
    double total_pnl{0.0};          // base ccy; negative = loss
    double pnl_pct_of_nav{0.0};     // total_pnl / nav (0 if nav <= 0)
    vector<PositionImpact> impacts; // one per non-flat position, portfolio map order
};

} // namespace finkit::risk

// File-local helpers (not exported) — placed after the exported types they use.
// Same non-exported `detail` namespace idiom as risk-var.cppm.
namespace finkit::risk::detail {

/// The scenario-independent part of one open position.
struct StressExposure {
    const string* symbol; // Borrowed from the positions map
    AssetClass asset_class;
    Currency currency;
    double duration;
    double base_value; // Signed exposure, base ccy
};

[[nodiscard]] auto shock_matches(const Shock& shock, const StressExposure& e,
                                 Currency base) -> bool {
    if (shock.symbol && *shock.symbol != *e.symbol) {
        return false;
    }
    if (shock.type == ShockType::FXPct) {
        if (e.currency == base) {
            return false; // base vs itself -> no-op
        }
        // Without a currency only a symbol-scoped shock is well-formed.
        return shock.currency ? e.currency == *shock.currency : shock.symbol.has_value();
    }
    if (!shock.symbol && shock.asset_class) {
        return e.asset_class == *shock.asset_class;
    }
    return true; // symbol matched, or unfiltered PricePct/RateBp
}

[[nodiscard]] auto stress_exposures(const map<string, Position>& positions,
                                    const map<string, InstrumentRiskInfo>& info,
                                    const IFXRateProvider& fx,
                                    Currency base) -> vector<StressExposure> {
    vector<StressExposure> exposures;
    exposures.reserve(positions.size());
    for (const auto& [symbol, pos] : positions) {
        if (pos.is_flat()) {
            continue;
        }
        StressExposure e{.symbol = &symbol,
                         .asset_class = AssetClass::Equity,
                         .currency = pos.currency,
                         .duration = 0.0,
                         .base_value = 0.0};
        if (auto it = info.find(symbol); it != info.end()) {
            e.asset_class = it->second.asset_class;
            e.currency = it->second.currency;
            e.duration = it->second.duration;
        }
        e.base_value = fx.convert(pos.quantity * pos.market_price, e.currency, base);
        exposures.push_back(e);
    }
    return exposures;
}

/// Shocks are linear in exposure, so they apply directly to the base-ccy value.
[[nodiscard]] auto stress_book(const Scenario& scenario, const vector<StressExposure>& exposures,
                               double nav, Currency base) -> StressResult {
    StressResult result;
    result.scenario_name = scenario.name;
    result.impacts.reserve(exposures.size());

    for (const auto& e : exposures) {
        double pnl = 0.0;
        for (const auto& shock : scenario.shocks) {
            if (!shock_matches(shock, e, base)) {
                continue;
            }
            switch (shock.type) {
            case ShockType::PricePct:
            case ShockType::FXPct:
                pnl += e.base_value * shock.value;
                break;
            case ShockType::RateBp:
                pnl += -e.duration * (shock.value / 10000.0) * e.base_value;
                break;
            }
        }
        result.impacts.push_back(PositionImpact{.symbol = *e.symbol,
                                                .base_value = e.base_value,
                                                .shocked_value = e.base_value + pnl,
                                                .pnl = pnl});
        result.total_pnl += pnl;
    }

    result.pnl_pct_of_nav = nav > 0.0 ? result.total_pnl / nav : 0.0;
    return result;
}

[[nodiscard]] auto price_shock(double value, AssetClass ac) -> Shock {
    Shock s;
    s.type = ShockType::PricePct;
    s.value = value;
    s.asset_class = ac;
    return s;
}

[[nodiscard]] auto rate_shock(double bp) -> Shock {
    Shock s;
    s.type = ShockType::RateBp;
    s.value = bp;
    return s;
}

[[nodiscard]] auto fx_shock(double value, Currency c) -> Shock {
    Shock s;
    s.type = ShockType::FXPct;
    s.value = value;
    s.currency = c;
    return s;
}

// Every Currency enum value except USD, in enum order.
[[nodiscard]] auto non_usd_currencies() -> vector<Currency> {
    return {Currency::EUR, Currency::GBP, Currency::JPY, Currency::CHF, Currency::AUD,
            Currency::CAD, Currency::NZD, Currency::NOK, Currency::SEK};
}

} // namespace finkit::risk::detail

export namespace finkit::risk {

// ============================================================================
// Scenario application
// ============================================================================

/// Apply a scenario to a book of positions.
/// @param positions Book, e.g. IPortfolio::positions()
/// @param info      Per-symbol metadata (asset class / duration / currency); a symbol with
///                  no entry defaults to InstrumentRiskInfo{ .currency = position.currency }
///                  (i.e. AssetClass::Equity, duration 0, empty sector).
/// @param nav       Portfolio NAV in base ccy, used only for pnl_pct_of_nav
[[nodiscard]] auto apply_scenario(const Scenario& scenario, const map<string, Position>& positions,
                                  const map<string, InstrumentRiskInfo>& info,
                                  const IFXRateProvider& fx, double nav,
                                  Currency base = Currency::USD) -> StressResult {
    return detail::stress_book(scenario, detail::stress_exposures(positions, info, fx, base), nav,
                               base);
}

/// Apply each scenario in turn; results in input order.
[[nodiscard]] auto run_scenarios(const vector<Scenario>& scenarios,
                                 const map<string, Position>& positions,
                                 const map<string, InstrumentRiskInfo>& info,
                                 const IFXRateProvider& fx, double nav,
                                 Currency base = Currency::USD) -> vector<StressResult> {
    const auto exposures = detail::stress_exposures(positions, info, fx, base);
    vector<StressResult> results;
    results.reserve(scenarios.size());
    for (const auto& scenario : scenarios) {
        results.push_back(detail::stress_book(scenario, exposures, nav, base));
    }
    return results;
}

// ============================================================================
// Predefined scenarios
// ============================================================================

[[nodiscard]] auto scenario_2008_crisis() -> Scenario {
    Scenario s;
    s.name = "2008_crisis";
    s.description = "Equity -40%, rates +100bp, USD +10% vs G10";
    s.shocks.push_back(detail::price_shock(-0.40, AssetClass::Equity));
    s.shocks.push_back(detail::price_shock(-0.40, AssetClass::ETF));
    s.shocks.push_back(detail::rate_shock(100.0));
    for (auto c : detail::non_usd_currencies()) {
        s.shocks.push_back(detail::fx_shock(-0.10, c));
    }
    return s;
}

[[nodiscard]] auto scenario_black_monday_1987() -> Scenario {
    Scenario s;
    s.name = "black_monday_1987";
    s.description = "Equity -22.6% (Black Monday, Oct 19 1987)";
    s.shocks.push_back(detail::price_shock(-0.226, AssetClass::Equity));
    s.shocks.push_back(detail::price_shock(-0.226, AssetClass::ETF));
    return s;
}

[[nodiscard]] auto scenario_rates_up_100bp() -> Scenario {
    Scenario s;
    s.name = "rates_up_100bp";
    s.description = "Parallel rate shift +100bp";
    s.shocks.push_back(detail::rate_shock(100.0));
    return s;
}

[[nodiscard]] auto scenario_usd_rally_10pct() -> Scenario {
    Scenario s;
    s.name = "usd_rally_10pct";
    s.description = "USD +10% vs G10";
    for (auto c : detail::non_usd_currencies()) {
        s.shocks.push_back(detail::fx_shock(-0.10, c));
    }
    return s;
}

[[nodiscard]] auto predefined_scenarios() -> vector<Scenario> {
    return {scenario_2008_crisis(), scenario_black_monday_1987(), scenario_rates_up_100bp(),
            scenario_usd_rally_10pct()};
}

} // namespace finkit::risk
