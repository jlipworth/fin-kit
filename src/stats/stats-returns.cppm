/// @file stats-returns.cppm
/// @brief Return-based performance metrics
///
/// Provides Sharpe ratio, Sortino ratio, Calmar ratio, and other
/// common return statistics.
///
/// Conventions, shared by all functions:
/// - Statistics that cannot be computed (fewer than 2 observations, zero risk in a
///   denominator, periods_per_year not a finite positive number) are 0.
/// - NaN in the returns propagates to every statistic (given at least 2 observations).
/// - Wealth at or below 0 is a total loss: nothing compounds from there, so later returns
///   change neither the total return nor the drawdown.

module;

#include <algorithm>
#include <cmath>
#include <span>
#include <vector>

export module finkit.stats:returns;

import :rolling;

// Module-internal helpers
namespace finkit::stats::detail {

/// Per-period risk below this is treated as zero
constexpr double MIN_RISK = 1e-10;

/// reward / risk, 0 if there is no risk; NaN propagates, and overflowed risk is NaN
inline auto risk_ratio(double reward, double risk) -> double {
    if (std::isnan(reward) || !std::isfinite(risk)) {
        return QUIET_NAN;
    }
    return risk < MIN_RISK ? 0.0 : reward / risk;
}

/// Annualization needs a finite, positive number of periods
inline auto is_valid_frequency(double periods_per_year) -> bool {
    return std::isfinite(periods_per_year) && periods_per_year > 0.0;
}

/// Sample standard deviation (n - 1) from moments of count >= 2 observations
inline auto sample_std(const CentralMoments& moments, size_t count) -> double {
    return std::sqrt(moments.m2 / static_cast<double>(count - 1));
}

/// Root mean square shortfall below target, over all observations (not just those
/// below target)
inline auto downside_deviation(std::span<const double> returns, double target) -> double {
    double sum_sq = 0.0;
    for (const double ret : returns) {
        const double shortfall = ret - target;
        if (!(shortfall >= 0.0)) { // Includes NaN
            sum_sq += shortfall * shortfall;
        }
    }
    return std::sqrt(sum_sq / static_cast<double>(returns.size()));
}

/// Wealth after another period. Once it is lost, only undefined returns still matter;
/// compounding would let two losses beyond -100% multiply to a gain.
inline auto compound(double wealth, double ret) -> double {
    if (wealth > 0.0) {
        return wealth * (1.0 + ret);
    }
    return std::isfinite(ret) ? wealth : QUIET_NAN;
}

/// Final wealth per unit invested
inline auto compound_growth(std::span<const double> returns) -> double {
    double growth = 1.0;
    for (const double ret : returns) {
        growth = compound(growth, ret);
    }
    return growth;
}

/// Compound annual growth rate; a total loss (or worse) is -100%
inline auto annualize_growth(double growth, size_t count, double periods_per_year) -> double {
    if (growth <= 0.0) {
        return -1.0;
    }
    const double years = static_cast<double>(count) / periods_per_year;
    return std::pow(growth, 1.0 / years) - 1.0;
}

} // namespace finkit::stats::detail

export namespace finkit::stats {

using std::span;
using std::vector;

/// Performance metrics result
struct ReturnMetrics {
    double total_return{0.0};      // Cumulative return
    double annualized_return{0.0}; // CAGR
    double sharpe_ratio{0.0};      // Risk-adjusted return (vs risk-free)
    double sortino_ratio{0.0};     // Downside risk-adjusted return
    double calmar_ratio{0.0};      // Return / max drawdown
    double volatility{0.0};        // Annualized std dev
    double downside_vol{0.0};      // Annualized downside deviation below risk-free
    double max_drawdown{0.0};      // Maximum peak-to-trough decline
    double skewness{0.0};          // Bias-adjusted sample skewness (0 if n < 3)
    double kurtosis{0.0};          // Bias-adjusted sample excess kurtosis (0 if n < 4)
    size_t observations{0};
};

/// Calculate Sharpe ratio from returns
/// @param returns Period returns (e.g., daily)
/// @param risk_free_rate Risk-free rate per period (default 0)
/// @param periods_per_year Number of periods per year (252 for daily)
/// @return Annualized Sharpe ratio
auto sharpe_ratio(span<const double> returns, double risk_free_rate = 0.0,
                  double periods_per_year = 252.0) -> double {
    if (returns.size() < 2 || !detail::is_valid_frequency(periods_per_year)) {
        return 0.0;
    }

    const auto moments = detail::central_moments<false>(returns);
    // Sample std dev (n-1) for consistency with annualized_volatility
    const double std_dev = detail::sample_std(moments, returns.size());

    return detail::risk_ratio(moments.mean() - risk_free_rate, std_dev) *
           std::sqrt(periods_per_year);
}

/// Calculate Sortino ratio from returns (downside deviation only)
/// @param returns Period returns
/// @param target_return Minimum acceptable return per period (default 0)
/// @param periods_per_year Number of periods per year
/// @return Annualized Sortino ratio
auto sortino_ratio(span<const double> returns, double target_return = 0.0,
                   double periods_per_year = 252.0) -> double {
    if (returns.size() < 2 || !detail::is_valid_frequency(periods_per_year)) {
        return 0.0;
    }

    const double mean_return = detail::central_moments<false>(returns).mean();
    const double downside_std = detail::downside_deviation(returns, target_return);

    return detail::risk_ratio(mean_return - target_return, downside_std) *
           std::sqrt(periods_per_year);
}

/// Calculate maximum drawdown from returns
/// @param returns Period returns
/// @return Maximum drawdown as positive decimal (e.g., 0.20 = 20%); NaN if wealth is ever
///         non-finite, as no drawdown can be measured from there
auto max_drawdown(span<const double> returns) -> double {
    if (returns.empty()) {
        return 0.0;
    }

    double peak = 1.0;
    double current = 1.0;
    double max_dd = 0.0;

    for (const double ret : returns) {
        current = detail::compound(current, ret);
        if (!std::isfinite(current)) {
            return detail::QUIET_NAN;
        }
        peak = std::max(peak, current);
        double dd = (peak - current) / peak;
        max_dd = std::max(max_dd, dd);
    }

    return max_dd;
}

/// Calculate Calmar ratio (annualized return / max drawdown)
/// @param returns Period returns
/// @param periods_per_year Number of periods per year
/// @return Calmar ratio
auto calmar_ratio(span<const double> returns, double periods_per_year = 252.0) -> double {
    if (returns.size() < 2 || !detail::is_valid_frequency(periods_per_year)) {
        return 0.0;
    }

    const double cagr = detail::annualize_growth(detail::compound_growth(returns), returns.size(),
                                                 periods_per_year);

    return detail::risk_ratio(cagr, max_drawdown(returns));
}

/// Calculate annualized volatility from returns
/// @param returns Period returns
/// @param periods_per_year Number of periods per year
/// @return Annualized volatility
auto annualized_volatility(span<const double> returns, double periods_per_year = 252.0) -> double {
    if (returns.size() < 2 || !detail::is_valid_frequency(periods_per_year)) {
        return 0.0;
    }

    const auto moments = detail::central_moments<false>(returns);
    return detail::sample_std(moments, returns.size()) * std::sqrt(periods_per_year);
}

/// Calculate comprehensive return metrics
/// @param returns Period returns
/// @param risk_free_rate Risk-free rate per period; also the target below which returns
///                       count as downside
/// @param periods_per_year Number of periods per year
/// @return ReturnMetrics with all statistics
auto calculate_return_metrics(span<const double> returns, double risk_free_rate = 0.0,
                              double periods_per_year = 252.0) -> ReturnMetrics {
    ReturnMetrics result;
    result.observations = returns.size();

    if (returns.size() < 2) {
        return result;
    }

    const size_t n = returns.size();
    const auto moments = detail::central_moments<true>(returns);
    const double mean = moments.mean();
    const double period_std = detail::sample_std(moments, n);

    // Total return and drawdown
    const double growth = detail::compound_growth(returns);
    result.total_return = growth - 1.0;
    result.max_drawdown = max_drawdown(returns);

    // Distribution shape (stays 0 when undefined, NaN when the data is)
    if (!std::isfinite(period_std)) {
        result.skewness = detail::QUIET_NAN;
        result.kurtosis = detail::QUIET_NAN;
    } else if (period_std >= detail::MIN_RISK) {
        if (n >= 3) {
            result.skewness = detail::sample_skewness(n, moments.m2, moments.m3);
        }
        if (n >= 4) {
            result.kurtosis = detail::sample_excess_kurtosis(n, moments.m2, moments.m4);
        }
    }

    if (!detail::is_valid_frequency(periods_per_year)) {
        return result; // Nothing can be annualized
    }
    const double annualization = std::sqrt(periods_per_year);

    result.annualized_return = detail::annualize_growth(growth, n, periods_per_year);
    result.volatility = period_std * annualization;
    result.sharpe_ratio = detail::risk_ratio(mean - risk_free_rate, period_std) * annualization;

    const double downside_std = detail::downside_deviation(returns, risk_free_rate);
    result.downside_vol = downside_std * annualization;
    result.sortino_ratio = detail::risk_ratio(mean - risk_free_rate, downside_std) * annualization;

    result.calmar_ratio = detail::risk_ratio(result.annualized_return, result.max_drawdown);

    return result;
}

} // namespace finkit::stats
