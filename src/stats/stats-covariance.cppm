/// @file stats-covariance.cppm
/// @brief Covariance and correlation matrix calculations
///
/// Provides covariance matrix estimation, correlation analysis, and
/// related linear algebra operations for portfolio risk calculations.
/// Uses Eigen for numerical stability and performance.
///
/// Conventions:
/// - Malformed input (ragged rows, label/row count mismatch, non-square matrix,
///   out-of-range parameter) yields an empty result (size() == 0).
/// - Correlation and beta are 0 when a series has no variation, and NaN when the
///   input contains non-finite values or a variance they depend on overflows.
///   Correlations lie in [-1, 1].

module;

#include <Eigen/Dense>
#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

export module finkit.stats:covariance;

import :rolling;

// Module-internal helpers
namespace finkit::stats::detail {

/// Centered second-order sums of a pair of series. Means are stored relative to
/// per-series anchors so that a large common offset costs no precision.
struct PairMoments {
    double anchor_x{0.0};
    double anchor_y{0.0};
    double mean_offset_x{0.0}; // mean(x) - anchor_x
    double mean_offset_y{0.0};
    double sxx{0.0};
    double syy{0.0};
    double sxy{0.0};
    size_t count{0};

    [[nodiscard]] auto x_is_constant() const -> bool {
        return is_negligible_variance(sxx / static_cast<double>(count - 1),
                                      anchor_x + mean_offset_x);
    }

    [[nodiscard]] auto y_is_constant() const -> bool {
        return is_negligible_variance(syy / static_cast<double>(count - 1),
                                      anchor_y + mean_offset_y);
    }

    [[nodiscard]] auto correlation() const -> double {
        if (!std::isfinite(sxx) || !std::isfinite(syy) || !std::isfinite(sxy)) {
            return QUIET_NAN;
        }
        if (x_is_constant() || y_is_constant()) {
            return 0.0;
        }
        return std::clamp(sxy / (std::sqrt(sxx) * std::sqrt(syy)), -1.0, 1.0);
    }

    /// Slope of y on x
    [[nodiscard]] auto beta() const -> double {
        if (!std::isfinite(sxx) || !std::isfinite(sxy)) {
            return QUIET_NAN;
        }
        return x_is_constant() ? 0.0 : sxy / sxx;
    }
};

/// Exact (two-pass, allocation-free) moments of two equally long series (size >= 2)
inline auto pair_moments(std::span<const double> x, std::span<const double> y) -> PairMoments {
    const auto n = static_cast<Eigen::Index>(x.size());
    const Eigen::Map<const Eigen::ArrayXd> vx(x.data(), n);
    const Eigen::Map<const Eigen::ArrayXd> vy(y.data(), n);

    PairMoments m{.anchor_x = x.front(), .anchor_y = y.front(), .count = x.size()};
    m.mean_offset_x = (vx - m.anchor_x).mean();
    m.mean_offset_y = (vy - m.anchor_y).mean();
    m.sxx = (vx - m.anchor_x - m.mean_offset_x).square().sum();
    m.syy = (vy - m.anchor_y - m.mean_offset_y).square().sum();
    m.sxy = ((vx - m.anchor_x - m.mean_offset_x) * (vy - m.anchor_y - m.mean_offset_y)).sum();
    return m;
}

/// Move the anchor to the mean, keeping the rounding remainder as the offset
inline void recenter(double& anchor, double& mean_offset) {
    const double mean = anchor + mean_offset;
    if (std::isfinite(mean)) {
        mean_offset -= mean - anchor;
        anchor = mean;
    }
}

/// O(1) replacement of one observation pair in a window's moments
inline void slide_pair(PairMoments& m, double x_old, double y_old, double x_new, double y_new) {
    const auto n = static_cast<double>(m.count);
    // Deviations from the outgoing window's means
    const double dx_old = x_old - m.anchor_x - m.mean_offset_x;
    const double dy_old = y_old - m.anchor_y - m.mean_offset_y;
    const double dx_new = x_new - m.anchor_x - m.mean_offset_x;
    const double dy_new = y_new - m.anchor_y - m.mean_offset_y;
    const double shift_x = (dx_new - dx_old) / n;
    const double shift_y = (dy_new - dy_old) / n;

    m.sxx += dx_new * dx_new - dx_old * dx_old - n * shift_x * shift_x;
    m.syy += dy_new * dy_new - dy_old * dy_old - n * shift_y * shift_y;
    m.sxy += dx_new * dy_new - dx_old * dy_old - n * shift_x * shift_y;
    m.mean_offset_x += shift_x;
    m.mean_offset_y += shift_y;
}

/// Apply statistic(PairMoments) to every complete window; NaN where the window is
/// incomplete or contains a non-finite value. Amortized O(1) per element, with
/// exact recomputation periodically and whenever cancellation would cost precision.
template <typename Statistic>
auto rolling_pair_statistic(std::span<const double> x, std::span<const double> y, size_t window,
                            Statistic statistic) -> std::vector<double> {
    const size_t n = x.size();
    std::vector<double> result(n, QUIET_NAN);

    if (n < window || window < 2)
        return result;

    const auto is_finite_pair = [x, y](size_t i) {
        return std::isfinite(x[i]) && std::isfinite(y[i]);
    };

    PairMoments m;
    size_t nonfinite = 0; // Pairs in the window with a non-finite value
    size_t updates = 0;
    double peak_sxx = 0.0;
    double peak_syy = 0.0;
    bool stale = true; // m does not reflect the current window

    for (size_t i = 0; i < n; ++i) {
        if (!is_finite_pair(i)) {
            ++nonfinite;
        }
        if (i >= window && !is_finite_pair(i - window)) {
            --nonfinite;
        }
        if (i + 1 < window) {
            continue;
        }
        if (nonfinite > 0) {
            stale = true;
            continue;
        }

        if (!stale) {
            slide_pair(m, x[i - window], y[i - window], x[i], y[i]);
            peak_sxx = std::max(peak_sxx, m.sxx);
            peak_syy = std::max(peak_syy, m.syy);
            ++updates;
        }
        if (stale || updates >= resync_interval(window) || !std::isfinite(m.sxy) ||
            has_lost_precision(m.sxx, peak_sxx, m.mean_offset_x, window) ||
            has_lost_precision(m.syy, peak_syy, m.mean_offset_y, window)) {
            const size_t start = i + 1 - window;
            m = pair_moments(x.subspan(start, window), y.subspan(start, window));
            // Anchor at the means: an outlying first value would count as drift
            recenter(m.anchor_x, m.mean_offset_x);
            recenter(m.anchor_y, m.mean_offset_y);
            peak_sxx = m.sxx;
            peak_syy = m.syy;
            updates = 0;
            stale = false;
        }
        result[i] = statistic(m);
    }

    return result;
}

/// True if returns is a non-empty rectangular (assets x observations) table with one
/// label per asset and at least 2 observations
inline auto is_valid_return_table(const std::vector<std::vector<double>>& returns,
                                  const std::vector<std::string>& symbols) -> bool {
    if (returns.empty() || symbols.size() != returns.size() || returns.front().size() < 2) {
        return false;
    }
    const size_t n_obs = returns.front().size();
    return std::ranges::all_of(returns, [n_obs](const auto& row) { return row.size() == n_obs; });
}

inline auto is_square(const std::vector<std::vector<double>>& matrix) -> bool {
    return std::ranges::all_of(matrix,
                               [&matrix](const auto& row) { return row.size() == matrix.size(); });
}

/// scale * X' * X for column-per-asset X, computing only one triangle
inline auto scaled_gram(const Eigen::MatrixXd& columns,
                        double scale) -> std::vector<std::vector<double>> {
    const Eigen::Index n = columns.cols();
    Eigen::MatrixXd gram = Eigen::MatrixXd::Zero(n, n);
    gram.selfadjointView<Eigen::Lower>().rankUpdate(columns.transpose(), scale);

    std::vector<std::vector<double>> result(static_cast<size_t>(n),
                                            std::vector<double>(static_cast<size_t>(n)));
    for (Eigen::Index j = 0; j < n; ++j) {
        for (Eigen::Index i = j; i < n; ++i) {
            const double value = gram(i, j);
            result[static_cast<size_t>(i)][static_cast<size_t>(j)] = value;
            result[static_cast<size_t>(j)][static_cast<size_t>(i)] = value;
        }
    }
    return result;
}

} // namespace finkit::stats::detail

export namespace finkit::stats {

using std::optional;
using std::span;
using std::string;
using std::vector;

/// Covariance matrix result with metadata
struct CovarianceMatrix {
    vector<vector<double>> matrix;
    vector<string> symbols;
    size_t observations{0};
    optional<size_t> lookback_days;

    [[nodiscard]] auto size() const -> size_t { return matrix.size(); }

    [[nodiscard]] auto get(size_t i, size_t j) const -> double { return matrix[i][j]; }

    [[nodiscard]] auto variance(size_t i) const -> double { return matrix[i][i]; }

    [[nodiscard]] auto std_dev(size_t i) const -> double { return std::sqrt(matrix[i][i]); }
};

/// Correlation matrix result
struct CorrelationMatrix {
    vector<vector<double>> matrix;
    vector<string> symbols;
    size_t observations{0};

    [[nodiscard]] auto size() const -> size_t { return matrix.size(); }

    [[nodiscard]] auto get(size_t i, size_t j) const -> double { return matrix[i][j]; }
};

/// Calculate sample covariance between two series
auto covariance(span<const double> x, span<const double> y) -> double {
    if (x.size() != y.size() || x.size() < 2) {
        return std::numeric_limits<double>::quiet_NaN();
    }

    const auto n = static_cast<Eigen::Index>(x.size());
    const Eigen::Map<const Eigen::ArrayXd> vx(x.data(), n);
    const Eigen::Map<const Eigen::ArrayXd> vy(y.data(), n);

    // Center lazily (no temporaries), relative to the first element for precision
    const double x0 = x.front();
    const double y0 = y.front();
    const double mean_x = (vx - x0).mean();
    const double mean_y = (vy - y0).mean();

    return ((vx - x0 - mean_x) * (vy - y0 - mean_y)).sum() / static_cast<double>(n - 1);
}

/// Calculate Pearson correlation between two series
auto correlation(span<const double> x, span<const double> y) -> double {
    if (x.size() != y.size() || x.size() < 2) {
        return std::numeric_limits<double>::quiet_NaN();
    }

    return detail::pair_moments(x, y).correlation();
}

/// Calculate covariance matrix from return series
/// @param returns Matrix of returns: returns[symbol_idx][time_idx]
/// @param symbols Symbol names for labeling (one per row of returns)
/// @return CovarianceMatrix with sample covariances; empty if the input is ragged,
///         mislabeled or has fewer than 2 observations
auto calculate_covariance_matrix(const vector<vector<double>>& returns,
                                 const vector<string>& symbols) -> CovarianceMatrix {
    if (!detail::is_valid_return_table(returns, symbols)) {
        return CovarianceMatrix{};
    }

    const auto n_assets = static_cast<Eigen::Index>(returns.size());
    const auto n_obs = static_cast<Eigen::Index>(returns.front().size());

    // One centered column per asset
    Eigen::MatrixXd centered(n_obs, n_assets);
    for (Eigen::Index i = 0; i < n_assets; ++i) {
        const auto& row = returns[static_cast<size_t>(i)];
        auto col = centered.col(i).array();
        col = Eigen::Map<const Eigen::ArrayXd>(row.data(), n_obs) - row.front();
        col -= col.mean();
    }

    return CovarianceMatrix{.matrix =
                                detail::scaled_gram(centered, 1.0 / static_cast<double>(n_obs - 1)),
                            .symbols = symbols,
                            .observations = static_cast<size_t>(n_obs),
                            .lookback_days = std::nullopt};
}

/// Convert covariance matrix to correlation matrix
///
/// Assets without variance get zero correlation to everything but themselves. Entries
/// that involve a non-finite variance or covariance are NaN.
/// @return Correlations in [-1, 1]; empty if cov is not square
auto to_correlation_matrix(const CovarianceMatrix& cov) -> CorrelationMatrix {
    const size_t n = cov.size();
    if (n == 0 || !detail::is_square(cov.matrix)) {
        return CorrelationMatrix{};
    }

    // Standard deviations; 0 marks an asset without variance
    vector<double> std_devs(n);
    for (size_t i = 0; i < n; ++i) {
        const double variance = cov.variance(i);
        std_devs[i] = variance <= 1e-30 ? 0.0 : std::sqrt(variance);
    }

    // Correlation: C_ij = S_ij / (sigma_i * sigma_j)
    vector<vector<double>> corr_matrix(n, vector<double>(n, 0.0));
    for (size_t i = 0; i < n; ++i) {
        for (size_t j = 0; j < n; ++j) {
            if (!std::isfinite(cov.get(i, j)) || !std::isfinite(std_devs[i]) ||
                !std::isfinite(std_devs[j])) {
                corr_matrix[i][j] = detail::QUIET_NAN;
            } else if (i == j) {
                corr_matrix[i][j] = 1.0;
            } else if (std_devs[i] != 0.0 && std_devs[j] != 0.0) {
                corr_matrix[i][j] =
                    std::clamp(cov.get(i, j) / (std_devs[i] * std_devs[j]), -1.0, 1.0);
            }
        }
    }

    return CorrelationMatrix{
        .matrix = std::move(corr_matrix), .symbols = cov.symbols, .observations = cov.observations};
}

/// Calculate exponentially weighted covariance matrix
/// @param returns Matrix of returns: returns[symbol_idx][time_idx]
/// @param symbols Symbol names (one per row of returns)
/// @param halflife Halflife in periods for exponential weighting (finite, > 0)
/// @return Empty if the input is ragged, mislabeled or has fewer than 2 observations,
///         if halflife is invalid, or if it is so short that effectively a single
///         observation carries all the weight
auto calculate_ewma_covariance(const vector<vector<double>>& returns, const vector<string>& symbols,
                               double halflife) -> CovarianceMatrix {
    if (!detail::is_valid_return_table(returns, symbols) || !std::isfinite(halflife) ||
        halflife <= 0.0) {
        return CovarianceMatrix{};
    }

    const auto n_assets = static_cast<Eigen::Index>(returns.size());
    const auto n_obs = static_cast<Eigen::Index>(returns.front().size());

    // Decay factor from halflife
    const double lambda = std::exp2(-1.0 / halflife);

    // Normalized weights (most recent has highest weight)
    Eigen::ArrayXd weights(n_obs);
    double w = 1.0;
    for (Eigen::Index t = n_obs - 1; t >= 0; --t) {
        weights(t) = w;
        w *= lambda;
    }
    weights /= weights.sum();

    // Bias correction for weighted sample: 1 / (1 - sum(w^2)). With 1 - w_last equal to
    // the sum of the other weights, this form does not cancel when w_last is close to 1.
    const auto head = weights.head(n_obs - 1);
    const double bias_denominator = head.sum() * (1.0 + weights(n_obs - 1)) - head.square().sum();
    if (!(bias_denominator > 1e-12)) {
        return CovarianceMatrix{};
    }
    const Eigen::ArrayXd sqrt_weights = weights.sqrt();

    // One column per asset, centered on its weighted mean and scaled by sqrt(weight).
    // Anchoring on the newest observation, which has the largest weight, keeps an old
    // outlier of negligible weight from costing the recent observations precision.
    Eigen::MatrixXd weighted(n_obs, n_assets);
    for (Eigen::Index i = 0; i < n_assets; ++i) {
        const auto& row = returns[static_cast<size_t>(i)];
        auto col = weighted.col(i).array();
        col = Eigen::Map<const Eigen::ArrayXd>(row.data(), n_obs) - row.back();
        const double mean = (col * weights).sum();
        col = (col - mean) * sqrt_weights;
    }

    return CovarianceMatrix{.matrix = detail::scaled_gram(weighted, 1.0 / bias_denominator),
                            .symbols = symbols,
                            .observations = static_cast<size_t>(n_obs),
                            .lookback_days = std::nullopt};
}

/// Calculate rolling correlation between two series
auto rolling_correlation(span<const double> x, span<const double> y,
                         size_t window) -> vector<double> {
    if (x.size() != y.size()) {
        return {};
    }

    return detail::rolling_pair_statistic(
        x, y, window, [](const detail::PairMoments& m) { return m.correlation(); });
}

/// Calculate rolling beta (regression slope) of y on x
auto rolling_beta(span<const double> y, span<const double> x, size_t window) -> vector<double> {
    if (x.size() != y.size()) {
        return {};
    }

    return detail::rolling_pair_statistic(x, y, window,
                                          [](const detail::PairMoments& m) { return m.beta(); });
}

/// Shrinkage estimator for covariance matrix (Ledoit-Wolf style)
/// Shrinks toward identity matrix scaled by average variance
/// @param shrinkage_intensity Weight of the target, in [0, 1]
/// @return Empty if sample_cov is not square or shrinkage_intensity is out of range
auto shrink_covariance(const CovarianceMatrix& sample_cov,
                       double shrinkage_intensity) -> CovarianceMatrix {
    if (!detail::is_square(sample_cov.matrix) ||
        !(shrinkage_intensity >= 0.0 && shrinkage_intensity <= 1.0)) {
        return CovarianceMatrix{};
    }

    const size_t n = sample_cov.size();
    if (n == 0)
        return sample_cov;

    // Target: scaled identity matrix with average variance
    double avg_var = 0.0;
    for (size_t i = 0; i < n; ++i) {
        avg_var += sample_cov.variance(i) / static_cast<double>(n);
    }

    // Shrinkage: alpha * target + (1 - alpha) * sample
    CovarianceMatrix shrunk = sample_cov;
    for (size_t i = 0; i < n; ++i) {
        for (double& value : shrunk.matrix[i]) {
            value *= 1.0 - shrinkage_intensity;
        }
        shrunk.matrix[i][i] += shrinkage_intensity * avg_var;
    }

    return shrunk;
}

} // namespace finkit::stats
