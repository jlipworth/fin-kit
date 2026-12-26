/// @file stats-signals.cppm
/// @brief Signal analysis and quality metrics
///
/// Provides tools for analyzing trading signals, including signal quality
/// metrics, hit rates, and information coefficients. Statistics of data that
/// contains NaN are NaN.

module;

#include <Eigen/Dense>
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <span>
#include <string>
#include <vector>

export module finkit.stats:signals;

import :rolling;

// Module-internal helpers
namespace finkit::stats::detail {

/// Fractional ranks (1-based, ties share their average rank), written to `ranks`.
/// `order` is scratch space; both must have data's size.
/// @return false, leaving ranks unspecified, if data contains NaN (which has no
///         rank, and would break the strict weak ordering std::sort relies on)
inline auto rank_into(std::span<const double> data, std::span<size_t> order,
                      std::span<double> ranks) -> bool {
    if (std::ranges::any_of(data, [](double x) { return std::isnan(x); })) {
        return false;
    }

    std::iota(order.begin(), order.end(), size_t{0});
    std::sort(order.begin(), order.end(), [data](size_t a, size_t b) { return data[a] < data[b]; });

    const size_t n = data.size();
    for (size_t begin = 0; begin < n;) {
        size_t end = begin + 1;
        while (end < n && data[order[end]] == data[order[begin]]) {
            ++end;
        }
        // Positions begin..end-1 hold ranks begin+1..end
        const double average_rank = 0.5 * static_cast<double>(begin + 1 + end);
        for (size_t k = begin; k < end; ++k) {
            ranks[order[k]] = average_rank;
        }
        begin = end;
    }
    return true;
}

/// Spearman correlation with reusable buffers (allocation-free after construction)
class SpearmanWorkspace {
public:
    explicit SpearmanWorkspace(size_t size) : order_(size), ranks_x_(size), ranks_y_(size) {}

    /// x and y must have the size given at construction (>= 2).
    /// NaN if either contains NaN, 0 if either is constant.
    auto correlation(std::span<const double> x, std::span<const double> y) -> double {
        if (!rank_into(x, order_, ranks_x_) || !rank_into(y, order_, ranks_y_)) {
            return QUIET_NAN;
        }

        // Pearson correlation of the ranks. Average ranks preserve the rank sum, so
        // the mean is known exactly. (The 1 - 6*sum(d^2)/(n(n^2-1)) shortcut would be
        // wrong in the presence of ties.)
        const auto n = static_cast<Eigen::Index>(order_.size());
        const double mean_rank = 0.5 * static_cast<double>(n + 1);
        const Eigen::Map<const Eigen::ArrayXd> rx(ranks_x_.data(), n);
        const Eigen::Map<const Eigen::ArrayXd> ry(ranks_y_.data(), n);

        const double sxx = (rx - mean_rank).square().sum();
        const double syy = (ry - mean_rank).square().sum();
        if (sxx <= 0.0 || syy <= 0.0) {
            return 0.0; // All values tied
        }
        const double sxy = ((rx - mean_rank) * (ry - mean_rank)).sum();
        return std::clamp(sxy / std::sqrt(sxx * syy), -1.0, 1.0);
    }

private:
    std::vector<size_t> order_;
    std::vector<double> ranks_x_;
    std::vector<double> ranks_y_;
};

/// Autocorrelation at lag < data.size(), given the moments of data. 0 if data is constant,
/// NaN if it is not finite or its variance overflows.
inline auto autocorrelation(std::span<const double> data, size_t lag,
                            const CentralMoments& moments) -> double {
    if (is_negligible_variance(moments.m2 / static_cast<double>(data.size()), moments.mean())) {
        return 0.0;
    }
    if (!std::isfinite(moments.m2)) {
        return QUIET_NAN;
    }

    const auto n_pairs = static_cast<Eigen::Index>(data.size() - lag);
    const Eigen::Map<const Eigen::ArrayXd> x(data.data(), static_cast<Eigen::Index>(data.size()));

    // Covariance: sum of (x_t - mean) * (x_{t+lag} - mean) for t = 0 to n-lag-1
    const double cov = ((x.head(n_pairs) - moments.anchor - moments.mean_offset) *
                        (x.tail(n_pairs) - moments.anchor - moments.mean_offset))
                           .sum();

    return cov / moments.m2;
}

} // namespace finkit::stats::detail

export namespace finkit::stats {

using std::span;
using std::string;
using std::vector;

/// Signal quality metrics
struct SignalMetrics {
    double hit_rate{0.0};            // % of correct direction predictions
    double information_coef{0.0};    // IC: correlation between signal and returns
    double information_ratio{0.0};   // IC / std error of IC (signed t-stat; NaN if n < 3)
    double avg_signal_strength{0.0}; // Mean absolute signal value
    double signal_autocorr{0.0};     // First-order autocorrelation
    size_t observations{0};
    size_t correct_predictions{0};
    size_t total_predictions{0};
};

/// Signal decay analysis result
struct SignalDecay {
    vector<double> ic_by_horizon;     // IC at each forward horizon
    vector<double> cumulative_return; // Cumulative return by horizon
    vector<int> horizons;             // Forward periods (1, 2, 5, 10, ...), same length
};

/// Stationarity test result
struct StationarityResult {
    bool is_stationary{false};
    double adf_statistic{0.0}; // Augmented Dickey-Fuller statistic
    double critical_value_5pct{0.0};
    string interpretation;
};

namespace detail {

/// Helper: fractional ranks for Spearman correlation (1-based, ties share their
/// average rank). All NaN if data contains NaN.
inline auto calculate_ranks(span<const double> data) -> vector<double> {
    vector<size_t> order(data.size());
    vector<double> ranks(data.size());
    if (!rank_into(data, order, ranks)) {
        std::ranges::fill(ranks, QUIET_NAN);
    }
    return ranks;
}

} // namespace detail

/// Calculate Information Coefficient (Spearman rank correlation)
/// @return IC in [-1, 1]; 0 if either series is constant or the sizes are unusable,
///         NaN if either series contains NaN
auto calculate_ic(span<const double> signals, span<const double> returns) -> double {
    if (signals.size() != returns.size() || signals.size() < 2) {
        return 0.0;
    }

    return detail::SpearmanWorkspace(signals.size()).correlation(signals, returns);
}

/// Calculate autocorrelation at specified lag using Eigen
auto calculate_autocorrelation(span<const double> data, size_t lag) -> double {
    if (data.size() <= lag) {
        return std::numeric_limits<double>::quiet_NaN();
    }

    return detail::autocorrelation(data, lag, detail::central_moments<false>(data));
}

/// Analyze signal quality against subsequent returns
/// @param signals Signal values (positive = long, negative = short)
/// @param returns Forward returns (aligned with signals)
/// @return SignalMetrics with quality statistics. NaN in either series makes the hit rate
///         and IC statistics NaN; NaN in signals also the statistics of the signal alone.
auto analyze_signal(span<const double> signals, span<const double> returns) -> SignalMetrics {
    if (signals.size() != returns.size() || signals.empty()) {
        return SignalMetrics{};
    }

    const size_t n = signals.size();

    // Hit rate: signal direction matches return direction
    size_t correct = 0;
    size_t total = 0;
    double sum_abs_signal = 0.0;
    bool nan_signal = false;
    bool nan_return = false;

    for (size_t i = 0; i < n; ++i) {
        nan_signal = nan_signal || std::isnan(signals[i]);
        nan_return = nan_return || std::isnan(returns[i]);
        if (std::abs(signals[i]) > 1e-10) { // Non-zero signal
            ++total;
            if ((signals[i] > 0 && returns[i] > 0) || (signals[i] < 0 && returns[i] < 0)) {
                ++correct;
            }
            sum_abs_signal += std::abs(signals[i]);
        }
    }

    double hit_rate = total > 0 ? static_cast<double>(correct) / static_cast<double>(total) : 0.0;
    double avg_strength = total > 0 ? sum_abs_signal / static_cast<double>(total) : 0.0;
    if (nan_signal) {
        avg_strength = detail::QUIET_NAN;
    }
    if (nan_signal || nan_return) {
        hit_rate = detail::QUIET_NAN;
    }

    // Information Coefficient (Spearman rank correlation)
    double ic = calculate_ic(signals, returns);

    // Signal autocorrelation
    double autocorr = calculate_autocorrelation(signals, 1);

    // Information Ratio: IC over its standard error. A single sample offers no
    // distribution of ICs, so use the sampling error of a rank correlation, i.e. the
    // t-statistic. Keeps the sign of the IC; +/-inf for a perfect correlation.
    const double ir = n > 2 ? ic * std::sqrt(static_cast<double>(n - 2) / (1.0 - ic * ic))
                            : std::numeric_limits<double>::quiet_NaN();

    return SignalMetrics{.hit_rate = hit_rate,
                         .information_coef = ic,
                         .information_ratio = ir,
                         .avg_signal_strength = avg_strength,
                         .signal_autocorr = autocorr,
                         .observations = n,
                         .correct_predictions = correct,
                         .total_predictions = total};
}

/// Calculate rolling IC with specified window
/// @return NaN where the window is incomplete, contains NaN, or is < 2 long
auto rolling_ic(span<const double> signals, span<const double> returns,
                size_t window) -> vector<double> {
    if (signals.size() != returns.size()) {
        return {};
    }

    const size_t n = signals.size();
    vector<double> result(n, std::numeric_limits<double>::quiet_NaN());

    if (n < window || window < 2)
        return result;

    detail::SpearmanWorkspace workspace(window);
    for (size_t i = window - 1; i < n; ++i) {
        const size_t start = i + 1 - window;
        result[i] =
            workspace.correlation(signals.subspan(start, window), returns.subspan(start, window));
    }

    return result;
}

/// Analyze signal decay over multiple horizons
/// @param signals Signal values
/// @param returns_matrix Returns at each horizon: returns_matrix[horizon_idx][time_idx]
///        Rows may differ in length from signals: longer horizons naturally have fewer
///        forward returns. Both statistics then use the common prefix.
/// @param horizons Forward periods to analyze (e.g., {1, 2, 5, 10, 21})
/// @return One entry per horizon that has a row in returns_matrix; all vectors have
///         the same length. The IC is NaN if fewer than 2 signals have a return.
auto analyze_signal_decay(span<const double> signals, const vector<vector<double>>& returns_matrix,
                          span<const int> horizons) -> SignalDecay {
    SignalDecay result;

    const size_t n_horizons = std::min(horizons.size(), returns_matrix.size());
    for (size_t h = 0; h < n_horizons; ++h) {
        const auto& rets = returns_matrix[h];
        const size_t overlap = std::min(signals.size(), rets.size());
        result.horizons.push_back(horizons[h]);
        result.ic_by_horizon.push_back(
            overlap < 2 ? detail::QUIET_NAN
                        : calculate_ic(signals.first(overlap), span(rets).first(overlap)));

        // Calculate signal-weighted cumulative return
        double cum_ret = 0.0;
        for (size_t i = 0; i < overlap; ++i) {
            cum_ret += signals[i] * rets[i];
        }
        result.cumulative_return.push_back(cum_ret);
    }

    return result;
}

/// Calculate partial autocorrelation function (PACF)
/// @return max_lag + 1 values; NaN at lags >= data.size(), where it is undefined, and at
///         all lags if data contains non-finite values. Empty if max_lag is so large that
///         a vector cannot hold the result.
auto calculate_pacf(span<const double> data, size_t max_lag) -> vector<double> {
    if (max_lag >= vector<double>{}.max_size()) {
        return {};
    }

    vector<double> pacf(max_lag + 1, detail::QUIET_NAN);
    if (data.empty()) {
        return pacf;
    }

    const auto moments = detail::central_moments<false>(data);
    if (!std::isfinite(moments.m2)) {
        return pacf;
    }

    // Lag 0 is always 1
    pacf[0] = 1.0;
    const size_t last_lag = std::min(max_lag, data.size() - 1);

    // Calculate ACF first
    vector<double> acf(last_lag + 1);
    for (size_t k = 0; k <= last_lag; ++k) {
        acf[k] = detail::autocorrelation(data, k, moments);
    }

    // Durbin-Levinson recursion for PACF
    vector<double> phi(last_lag + 1, 0.0);
    vector<double> phi_prev(last_lag + 1, 0.0);

    for (size_t k = 1; k <= last_lag; ++k) {
        // Calculate phi[k][k]
        double num = acf[k];
        double denom = 1.0;
        for (size_t j = 1; j < k; ++j) {
            num -= phi[j] * acf[k - j];
            denom -= phi[j] * acf[j];
        }

        // Written so that NaN propagates
        const double phi_kk = denom <= 1e-10 ? 0.0 : num / denom;
        pacf[k] = phi_kk;

        // Update phi coefficients
        std::swap(phi, phi_prev);
        for (size_t j = 1; j < k; ++j) {
            phi[j] = phi_prev[j] - phi_kk * phi_prev[k - j];
        }
        phi[k] = phi_kk;
    }

    return pacf;
}

/// Test for stationarity using a simplified Dickey-Fuller regression
///
/// The statistic is -inf for a noise-free mean-reverting series (e.g. a pure
/// alternation), +inf for a noise-free explosive one, and 0 for series without
/// variation around a constant or a straight line, where the test is uninformative.
auto test_stationarity(span<const double> data) -> StationarityResult {
    // Simplified ADF test approximation
    // Full implementation would require lag selection

    // Critical value (approximate for n=100)
    constexpr double cv_5pct = -2.86;

    const auto non_stationary = [](double statistic, const char* interpretation) {
        return StationarityResult{.is_stationary = false,
                                  .adf_statistic = statistic,
                                  .critical_value_5pct = cv_5pct,
                                  .interpretation = interpretation};
    };

    if (data.size() < 20) {
        return non_stationary(0.0, "Insufficient data for stationarity test");
    }

    const Eigen::Map<const Eigen::ArrayXd> y(data.data(), static_cast<Eigen::Index>(data.size()));
    if (!y.isFinite().all()) {
        return non_stationary(std::numeric_limits<double>::quiet_NaN(),
                              "Series contains non-finite values");
    }

    const Eigen::Index n = y.size() - 1;
    const auto n_obs = static_cast<double>(n);

    // Simple regression: diff_t = alpha + beta * y_{t-1} + error, with
    // diff_t = y_t - y_{t-1}. Under null (unit root), beta = 0
    const auto lagged = detail::central_moments<false>(data.first(data.size() - 1));
    if (detail::is_negligible_variance(lagged.m2 / n_obs, lagged.mean())) {
        return non_stationary(0.0, "Series is constant; stationarity test not applicable");
    }

    // Lazy expressions over y, evaluated without temporaries
    const auto y_centered = y.head(n) - lagged.anchor - lagged.mean_offset;
    const auto diff = y.tail(n) - y.head(n);
    const double mean_diff = diff.mean();
    const auto diff_centered = diff - mean_diff;

    // Differences carry rounding error proportional to the level of the series
    const double level = y.abs().maxCoeff();
    if (detail::is_negligible_variance(diff_centered.square().sum() / n_obs, level)) {
        return non_stationary(0.0, "Series is a deterministic linear trend");
    }

    // Beta = cov(y_lag, diff) / var(y_lag)
    const double beta = (y_centered * diff_centered).sum() / lagged.m2;

    // Mean squared error of the fit
    const double mse = (diff_centered - beta * y_centered).square().sum() / (n_obs - 2.0);

    double adf_stat = 0.0;
    if (detail::is_negligible_variance(mse, level)) {
        // Perfect fit: zero standard error
        adf_stat = std::copysign(std::numeric_limits<double>::infinity(), beta);
    } else {
        adf_stat = beta / std::sqrt(mse / lagged.m2);
    }

    if (adf_stat < cv_5pct) {
        return StationarityResult{.is_stationary = true,
                                  .adf_statistic = adf_stat,
                                  .critical_value_5pct = cv_5pct,
                                  .interpretation = "Series appears stationary (reject unit root)"};
    }
    return non_stationary(adf_stat, "Series appears non-stationary (cannot reject unit root)");
}

} // namespace finkit::stats
