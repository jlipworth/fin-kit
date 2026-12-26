/// @file stats-rolling.cppm
/// @brief Rolling window statistics calculations
///
/// Provides efficient rolling window calculations for time series analysis.
/// All functions operate on vectors of doubles and return results aligned
/// with the input (NaN for insufficient data at the start).
///
/// Conventions:
/// - A window of 0, or one longer than the input, yields an all-NaN result.
/// - Non-finite inputs only affect the windows that contain them; results
///   recover exactly once the non-finite value has left the window. (The EWMA
///   functions have infinite memory, so there a NaN persists.)

module;

#include <Eigen/Dense>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>
#include <functional>
#include <limits>
#include <span>
#include <string>
#include <vector>

export module finkit.stats:rolling;

// Module-internal helpers, shared with the other finkit.stats partitions.
namespace finkit::stats::detail {

constexpr double QUIET_NAN = std::numeric_limits<double>::quiet_NaN();

/// Minimum number of incremental updates between exact recomputations.
constexpr size_t RESYNC_INTERVAL = 1024;

/// Recompute exactly once the magnitude of a running sum falls below this fraction of
/// its peak since the last resync: beyond that, cancellation has consumed too many digits.
constexpr double CANCELLATION_RATIO = 1e-4;

/// Resync period keeping the amortized cost O(1) even for windows > RESYNC_INTERVAL.
constexpr auto resync_interval(size_t window) -> size_t {
    return std::max(RESYNC_INTERVAL, window);
}

/// Resync once mean_offset^2 exceeds this multiple of the variance, i.e. once the mean is
/// 100 standard deviations away from the anchor: deviations from the mean are then small
/// differences of large offsets.
constexpr double MAX_ANCHOR_DRIFT = 1e4;

/// True when an incrementally updated sum of squared deviations m2 (of count values with
/// the given mean - anchor) has to be recomputed exactly. The one rule for all sliding
/// second moments. peak_m2 is the largest m2 (>= the current one) since the last exact
/// computation.
inline auto has_lost_precision(double m2, double peak_m2, double mean_offset,
                               size_t count) -> bool {
    // Phrased so that NaN counts as lost, including Inf - Inf for an infinite m2
    return !(m2 - CANCELLATION_RATIO * peak_m2 >= 0.0 &&
             mean_offset * mean_offset * static_cast<double>(count) <= MAX_ANCHOR_DRIFT * m2);
}

/// True when a variance is indistinguishable from rounding noise at the given level.
/// Scale-aware, so genuinely low-volatility series are not mistaken for constants.
/// Non-finite variances and levels are undefined or overflowed, never negligible.
inline auto is_negligible_variance(double variance, double level) -> bool {
    constexpr double MIN_VARIANCE = 1e-30;
    const double noise = 4.0 * std::numeric_limits<double>::epsilon() * level;
    const double noise_variance = noise * noise;
    if (!std::isfinite(noise_variance)) { // Overflows for |level| > 1.5e169
        return std::isfinite(level) && variance <= MIN_VARIANCE;
    }
    // With a finite threshold, false for infinite and NaN variances
    return variance <= std::max(MIN_VARIANCE, noise_variance);
}

/// Bias-adjusted (Fisher-Pearson) sample skewness from central moment sums.
/// NaN when undefined (n < 3 or zero variance).
inline auto sample_skewness(size_t count, double m2, double m3) -> double {
    if (count < 3 || !(m2 > 0.0)) {
        return QUIET_NAN;
    }
    const auto n = static_cast<double>(count);
    const double pop_std = std::sqrt(m2 / n);
    const double g1 = (m3 / n) / (pop_std * pop_std * pop_std);
    return g1 * std::sqrt(n * (n - 1.0)) / (n - 2.0);
}

/// Bias-adjusted sample excess kurtosis from central moment sums.
/// NaN when undefined (n < 4 or zero variance).
inline auto sample_excess_kurtosis(size_t count, double m2, double m4) -> double {
    if (count < 4 || !(m2 > 0.0)) {
        return QUIET_NAN;
    }
    const auto n = static_cast<double>(count);
    const double pop_var = m2 / n;
    const double g2 = (m4 / n) / (pop_var * pop_var) - 3.0;
    return ((n + 1.0) * g2 + 6.0) * (n - 1.0) / ((n - 2.0) * (n - 3.0));
}

/// Sums of powers of deviations from the mean, with the mean stored relative to
/// `anchor` so that series with a large common offset keep full precision.
struct CentralMoments {
    double anchor{0.0};
    double mean_offset{0.0}; // mean - anchor
    double m2{0.0};
    double m3{0.0};
    double m4{0.0};

    [[nodiscard]] auto mean() const -> double { return anchor + mean_offset; }
};

/// Exact (two-pass, allocation-free) central moments of a non-empty series.
/// Anchoring on the first element makes a constant series yield exactly zero.
/// @tparam HIGHER Also compute the third and fourth moments
template <bool HIGHER> auto central_moments(std::span<const double> data) -> CentralMoments {
    const Eigen::Map<const Eigen::ArrayXd> v(data.data(), static_cast<Eigen::Index>(data.size()));

    CentralMoments m;
    m.anchor = data.front();
    m.mean_offset = (v - m.anchor).mean();
    m.m2 = (v - m.anchor - m.mean_offset).square().sum();
    if constexpr (HIGHER) {
        m.m3 = (v - m.anchor - m.mean_offset).cube().sum();
        m.m4 = (v - m.anchor - m.mean_offset).square().square().sum();
    }
    return m;
}

/// Tracks the non-finite values currently inside a window
class NonFiniteCounter {
public:
    void add(double x) { update(x, 1); }
    void remove(double x) { update(x, -1); }

    [[nodiscard]] auto any() const -> bool { return (nan_ | pos_inf_ | neg_inf_) != 0; }
    [[nodiscard]] auto has_nan() const -> bool { return nan_ != 0; }

    /// IEEE sum of a window for which any() holds
    [[nodiscard]] auto sum() const -> double {
        if (nan_ != 0 || (pos_inf_ != 0 && neg_inf_ != 0)) {
            return QUIET_NAN;
        }
        const double inf = std::numeric_limits<double>::infinity();
        return pos_inf_ != 0 ? inf : -inf;
    }

private:
    void update(double x, std::ptrdiff_t step) {
        if (std::isfinite(x)) {
            return;
        }
        if (std::isnan(x)) {
            nan_ += step;
        } else if (x > 0.0) {
            pos_inf_ += step;
        } else {
            neg_inf_ += step;
        }
    }

    std::ptrdiff_t nan_{0};
    std::ptrdiff_t pos_inf_{0};
    std::ptrdiff_t neg_inf_{0};
};

/// O(1) sliding central moments (Welford / Pebay updates).
///
/// The owner supplies the window contents: after every add()/replace(), call
/// resync() with the current window if needs_resync() is true.
/// @tparam HIGHER Also track the third and fourth moments
template <bool HIGHER> class SlidingMoments {
public:
    /// Grow the window by one value
    void add(double x) {
        nonfinite_.add(x);
        ++count_;
        if (nonfinite_.any()) {
            stale_ = true;
            return;
        }
        if (count_ == 1) {
            m_.anchor = x;
        }
        include(x - m_.anchor);
        update_peaks();
    }

    /// Slide the window: old_val leaves, new_val enters
    void replace(double old_val, double new_val) {
        nonfinite_.remove(old_val);
        nonfinite_.add(new_val);
        if (nonfinite_.any()) {
            stale_ = true;
            return;
        }
        if (stale_) {
            return; // Awaiting resync
        }
        if (count_ == 1) {
            m_ = CentralMoments{.anchor = new_val};
            return;
        }

        const double x_old = old_val - m_.anchor;
        const double x_new = new_val - m_.anchor;
        if constexpr (HIGHER) {
            exclude(x_old);
            include(x_new);
        } else {
            const double delta = x_new - x_old;
            const double dev_old = x_old - m_.mean_offset;
            m_.mean_offset += delta / static_cast<double>(count_);
            m_.m2 += delta * ((x_new - m_.mean_offset) + dev_old);
        }
        ++updates_;
        update_peaks();
    }

    [[nodiscard]] auto needs_resync() const -> bool {
        if (nonfinite_.any()) {
            return false;
        }
        // Errors of the higher moments compound quickly, so refresh those once per window
        const size_t interval = HIGHER ? count_ : resync_interval(count_);
        if (stale_ || updates_ >= interval ||
            has_lost_precision(m_.m2, peak_m2_, m_.mean_offset, count_)) {
            return true;
        }
        if constexpr (HIGHER) {
            // m3 cannot overflow before m4 does
            return !std::isfinite(m_.m4) || m_.m4 < CANCELLATION_RATIO * peak_m4_;
        }
        return false;
    }

    /// Recompute exactly from the window contents (any order)
    void resync(std::span<const double> window) {
        m_ = central_moments<HIGHER>(window);
        // Move the anchor to the mean, so that drift starts at zero. Otherwise an outlier at
        // the front of a large, still growing window would count as drift after every add().
        const double mean = m_.mean();
        if (std::isfinite(mean)) {
            m_.mean_offset -= mean - m_.anchor;
            m_.anchor = mean;
        }
        peak_m2_ = m_.m2;
        peak_m4_ = m_.m4;
        updates_ = 0;
        stale_ = false;
    }

    [[nodiscard]] auto count() const -> size_t { return count_; }
    [[nodiscard]] auto has_nan() const -> bool { return nonfinite_.has_nan(); }

    [[nodiscard]] auto mean() const -> double {
        if (count_ == 0) {
            return QUIET_NAN;
        }
        return nonfinite_.any() ? nonfinite_.sum() : m_.mean();
    }

    /// x - mean(), without the rounding error of mean(). For windows of finite values.
    [[nodiscard]] auto deviation(double x) const -> double {
        return (x - m_.anchor) - m_.mean_offset;
    }

    /// Sample variance (n - 1)
    [[nodiscard]] auto variance() const -> double {
        if (count_ < 2 || nonfinite_.any()) {
            return QUIET_NAN;
        }
        return m_.m2 / static_cast<double>(count_ - 1);
    }

    [[nodiscard]] auto skewness() const -> double
        requires HIGHER
    {
        return is_degenerate() ? QUIET_NAN : sample_skewness(count_, m_.m2, m_.m3);
    }

    [[nodiscard]] auto kurtosis() const -> double
        requires HIGHER
    {
        return is_degenerate() ? QUIET_NAN : sample_excess_kurtosis(count_, m_.m2, m_.m4);
    }

private:
    [[nodiscard]] auto is_degenerate() const -> bool {
        return nonfinite_.any() || is_negligible_variance(variance(), mean());
    }

    /// Add x to a window that will then hold count_ values
    void include(double x) {
        const auto n = static_cast<double>(count_);
        const double delta = x - m_.mean_offset;
        const double delta_n = delta / n;
        const double term = delta * delta_n * (n - 1.0);
        if constexpr (HIGHER) {
            const double delta_n2 = delta_n * delta_n;
            m_.m4 += term * delta_n2 * (n * n - 3.0 * n + 3.0) + 6.0 * delta_n2 * m_.m2 -
                     4.0 * delta_n * m_.m3;
            m_.m3 += term * delta_n * (n - 2.0) - 3.0 * delta_n * m_.m2;
        }
        m_.mean_offset += delta_n;
        m_.m2 += term;
    }

    /// Remove x from a window currently holding count_ >= 2 values (inverse of include)
    void exclude(double x) {
        const auto n = static_cast<double>(count_);
        const double delta_n = (x - m_.mean_offset) / (n - 1.0);
        const double delta_n2 = delta_n * delta_n;
        const double term = delta_n2 * n * (n - 1.0);
        m_.mean_offset -= delta_n;
        m_.m2 -= term;
        m_.m3 -= term * delta_n * (n - 2.0) - 3.0 * delta_n * m_.m2;
        m_.m4 -= term * delta_n2 * (n * n - 3.0 * n + 3.0) + 6.0 * delta_n2 * m_.m2 -
                 4.0 * delta_n * m_.m3;
    }

    void update_peaks() {
        peak_m2_ = std::max(peak_m2_, m_.m2);
        if constexpr (HIGHER) {
            peak_m4_ = std::max(peak_m4_, m_.m4);
        }
    }

    CentralMoments m_;
    NonFiniteCounter nonfinite_;
    size_t count_{0};
    size_t updates_{0};
    double peak_m2_{0.0};
    double peak_m4_{0.0};
    bool stale_{false};
};

/// Slide moments over data, calling emit(i, moments) for each complete window.
/// Requires 1 <= window <= data.size().
template <bool HIGHER, typename Emit>
void for_each_window(std::span<const double> data, size_t window, Emit emit) {
    SlidingMoments<HIGHER> moments;
    for (size_t i = 0; i < data.size(); ++i) {
        if (i < window) {
            moments.add(data[i]);
        } else {
            moments.replace(data[i - window], data[i]);
        }
        if (i + 1 < window) {
            continue;
        }
        if (moments.needs_resync()) {
            moments.resync(data.subspan(i + 1 - window, window));
        }
        emit(i, moments);
    }
}

/// Amortized O(1) sliding minimum (Compare = std::less) or maximum (std::greater)
/// using a monotonic deque. A window containing NaN yields NaN.
template <typename Compare> class SlidingExtremum {
public:
    SlidingExtremum(std::span<const double> data, size_t window) : data_(data), window_(window) {}

    /// Advance to index i (called with consecutive indices) and return the extremum
    /// of the window ending there.
    auto advance(size_t i) -> double {
        while (!candidates_.empty() && candidates_.front() + window_ <= i) {
            candidates_.pop_front();
        }

        if (std::isnan(data_[i])) {
            // Everything older leaves the window before this NaN does
            candidates_.clear();
            nan_expiry_ = i + window_;
            return QUIET_NAN;
        }

        while (!candidates_.empty() && !Compare{}(data_[candidates_.back()], data_[i])) {
            candidates_.pop_back();
        }
        candidates_.push_back(i);

        return i < nan_expiry_ ? QUIET_NAN : data_[candidates_.front()];
    }

private:
    std::span<const double> data_;
    size_t window_;
    std::deque<size_t> candidates_;
    size_t nan_expiry_{0}; // First index whose window is free of NaN
};

template <typename Compare>
auto rolling_extremum(std::span<const double> data, size_t window) -> std::vector<double> {
    const size_t n = data.size();
    std::vector<double> result(n, QUIET_NAN);

    if (n < window || window == 0)
        return result;

    SlidingExtremum<Compare> extremum(data, window);
    for (size_t i = 0; i < n; ++i) {
        const double value = extremum.advance(i);
        if (i + 1 >= window) {
            result[i] = value;
        }
    }

    return result;
}

/// Neumaier compensated accumulator
class CompensatedSum {
public:
    void add(double x) {
        const double total = sum_ + x;
        compensation_ += std::abs(sum_) >= std::abs(x) ? (sum_ - total) + x : (x - total) + sum_;
        sum_ = total;
    }

    /// The compensation is meaningless (NaN) once the sum has overflowed
    [[nodiscard]] auto value() const -> double {
        return std::isfinite(sum_) ? sum_ + compensation_ : sum_;
    }

private:
    double sum_{0.0};
    double compensation_{0.0};
};

/// Rolling sum divided by a constant (1 for sums, window for means)
///
/// Alternates between an exact (compensated) sum of one window and a block of plain
/// O(1) updates. A block ends after resync_interval(window) updates, or as soon as a
/// non-finite value or the departure of a much larger one makes the running sum
/// unreliable. The latter is judged by the sum of absolute values: the sum itself may
/// legitimately be near zero (e.g. +/-1 signals) without any loss of precision.
///
/// Within a block rounding errors accumulate: results are accurate to about 1e-9 of the
/// sum of absolute values (typically far better), except for windows of 1, which are exact.
inline auto scaled_rolling_sum(std::span<const double> data, size_t window,
                               double divisor) -> std::vector<double> {
    const size_t n = data.size();
    std::vector<double> result(n, QUIET_NAN);

    if (n < window || window == 0)
        return result;

    if (window == 1)
        return {data.begin(), data.end()};

    size_t i = window - 1;
    while (i < n) {
        CompensatedSum exact;
        double magnitude = 0.0; // Sum of absolute values
        for (const double x : data.subspan(i + 1 - window, window)) {
            exact.add(x);
            magnitude += std::abs(x);
        }
        double sum = exact.value();

        if (!std::isfinite(sum)) {
            NonFiniteCounter nonfinite;
            for (const double x : data.subspan(i + 1 - window, window)) {
                nonfinite.add(x);
            }
            if (nonfinite.any()) {
                // Skip ahead to the next window without non-finite values
                do {
                    result[i] = nonfinite.sum();
                    if (++i == n) {
                        return result;
                    }
                    nonfinite.add(data[i]);
                    nonfinite.remove(data[i - window]);
                } while (nonfinite.any());
                continue;
            }
            // Otherwise the sum of finite values overflowed
        }

        result[i] = sum / divisor;
        ++i;

        double peak = magnitude;
        const size_t block_end = std::min(n, i + resync_interval(window));
        for (; i < block_end; ++i) {
            sum += data[i] - data[i - window];
            magnitude += std::abs(data[i]) - std::abs(data[i - window]);
            peak = std::max(peak, magnitude);
            if (!std::isfinite(sum) || !std::isfinite(magnitude) ||
                magnitude < CANCELLATION_RATIO * peak) {
                break; // Recompute this window exactly
            }
            result[i] = sum / divisor;
        }
    }

    return result;
}

} // namespace finkit::stats::detail

export namespace finkit::stats {

using std::span;
using std::string;
using std::vector;

/// Result of rolling statistics calculation. All vectors have the input's length.
struct RollingStats {
    vector<double> mean;
    vector<double> std_dev;
    vector<double> variance;
    vector<double> skewness; // Bias-adjusted; NaN if window < 3 or no variation
    vector<double> kurtosis; // Bias-adjusted excess; NaN if window < 4 or no variation
    vector<double> min;
    vector<double> max;
    size_t window_size{0};
};

/// Single-pass rolling statistics using Welford's algorithm.
///
/// push() is amortized O(1): the state is updated incrementally and recomputed
/// exactly from the window periodically, after a non-finite value leaves the
/// window, and whenever cancellation would cost precision.
/// A window size of 0 is accepted; the accumulator then stays empty.
class RollingAccumulator {
public:
    explicit RollingAccumulator(size_t window_size)
        : window_size_(window_size), values_(window_size) {}

    void push(double x) {
        if (window_size_ == 0) {
            return;
        }
        if (count() < window_size_) {
            // Filling initial window
            values_[count()] = x;
            moments_.add(x);
        } else {
            // Rolling window - remove oldest, add newest
            const double old_val = values_[pos_];
            values_[pos_] = x;
            pos_ = (pos_ + 1) % window_size_;
            moments_.replace(old_val, x);
        }
        if (moments_.needs_resync()) {
            moments_.resync(active_values());
        }
    }

    [[nodiscard]] auto mean() const -> double { return moments_.mean(); }

    [[nodiscard]] auto variance() const -> double { return moments_.variance(); }

    [[nodiscard]] auto std_dev() const -> double { return std::sqrt(variance()); }

    /// Minimum of the window, O(window); NaN if the window contains NaN
    [[nodiscard]] auto min() const -> double {
        if (count() == 0 || moments_.has_nan())
            return detail::QUIET_NAN;
        return std::ranges::min(active_values());
    }

    /// Maximum of the window, O(window); NaN if the window contains NaN
    [[nodiscard]] auto max() const -> double {
        if (count() == 0 || moments_.has_nan())
            return detail::QUIET_NAN;
        return std::ranges::max(active_values());
    }

    [[nodiscard]] auto count() const -> size_t { return moments_.count(); }
    [[nodiscard]] auto is_full() const -> bool {
        return window_size_ > 0 && count() >= window_size_;
    }

private:
    [[nodiscard]] auto active_values() const -> span<const double> {
        return span<const double>(values_).first(count());
    }

    size_t window_size_;
    vector<double> values_;
    size_t pos_{0};
    detail::SlidingMoments<false> moments_;
};

/// Calculate rolling statistics for a time series
/// @param data Input time series
/// @param window Rolling window size
/// @return RollingStats with all statistics, NaN-padded at start
auto rolling_stats(span<const double> data, size_t window) -> RollingStats {
    const size_t n = data.size();
    const vector<double> padding(n, detail::QUIET_NAN);

    RollingStats result{.mean = padding,
                        .std_dev = padding,
                        .variance = padding,
                        .skewness = padding,
                        .kurtosis = padding,
                        .min = detail::rolling_extremum<std::less<>>(data, window),
                        .max = detail::rolling_extremum<std::greater<>>(data, window),
                        .window_size = window};

    if (n < window || window == 0)
        return result;

    detail::for_each_window<true>(data, window, [&result](size_t i, const auto& moments) {
        result.mean[i] = moments.mean();
        result.variance[i] = moments.variance();
        result.std_dev[i] = std::sqrt(result.variance[i]);
        result.skewness[i] = moments.skewness();
        result.kurtosis[i] = moments.kurtosis();
    });

    return result;
}

/// Calculate rolling mean only (more efficient than full rolling_stats)
auto rolling_mean(span<const double> data, size_t window) -> vector<double> {
    return detail::scaled_rolling_sum(data, window, static_cast<double>(window));
}

/// Calculate rolling standard deviation (sample, n - 1)
auto rolling_std(span<const double> data, size_t window) -> vector<double> {
    const size_t n = data.size();
    vector<double> result(n, detail::QUIET_NAN);

    if (n < window || window == 0)
        return result;

    detail::for_each_window<false>(data, window, [&result](size_t i, const auto& moments) {
        result[i] = std::sqrt(moments.variance());
    });

    return result;
}

/// Calculate rolling sum
auto rolling_sum(span<const double> data, size_t window) -> vector<double> {
    return detail::scaled_rolling_sum(data, window, 1.0);
}

/// Calculate rolling minimum (NaN for windows containing NaN)
auto rolling_min(span<const double> data, size_t window) -> vector<double> {
    return detail::rolling_extremum<std::less<>>(data, window);
}

/// Calculate rolling maximum (NaN for windows containing NaN)
auto rolling_max(span<const double> data, size_t window) -> vector<double> {
    return detail::rolling_extremum<std::greater<>>(data, window);
}

/// Calculate rolling z-score (standardized values)
///
/// 0.0 when the window has no variation; NaN when the standard deviation is
/// undefined (window < 2, or a non-finite value in the window) or overflows.
auto rolling_zscore(span<const double> data, size_t window) -> vector<double> {
    const size_t n = data.size();
    vector<double> result(n, detail::QUIET_NAN);

    if (n < window || window == 0)
        return result;

    detail::for_each_window<false>(data, window, [&result, data](size_t i, const auto& moments) {
        const double variance = moments.variance();
        if (detail::is_negligible_variance(variance, moments.mean())) {
            result[i] = 0.0; // No variation
        } else if (std::isfinite(variance)) {
            result[i] = moments.deviation(data[i]) / std::sqrt(variance);
        }
    });

    return result;
}

/// Calculate rolling percentile rank (0-100); NaN for windows containing a non-finite value
auto rolling_percentile_rank(span<const double> data, size_t window) -> vector<double> {
    const size_t n = data.size();
    vector<double> result(n, detail::QUIET_NAN);

    // Need at least 2 observations for percentile rank (divides by window - 1)
    if (n < window || window <= 1)
        return result;

    size_t first_valid = window - 1; // First index whose window is complete and finite
    for (size_t i = 0; i < n; ++i) {
        const double current = data[i];
        if (!std::isfinite(current)) {
            first_valid = std::max(first_valid, i + window);
        }
        if (i < first_valid) {
            continue;
        }

        const auto previous = data.subspan(i + 1 - window, window - 1);
        const auto count_below =
            std::ranges::count_if(previous, [current](double x) { return x < current; });
        result[i] = 100.0 * static_cast<double>(count_below) / static_cast<double>(window - 1);
    }

    return result;
}

/// Exponentially weighted moving average
/// @param span_param Span in periods, alpha = 2 / (span + 1); must be finite and >= 1,
///                   otherwise the result is all NaN
auto ewma(span<const double> data, double span_param) -> vector<double> {
    const size_t n = data.size();
    vector<double> result(n, detail::QUIET_NAN);

    if (n == 0 || !std::isfinite(span_param) || span_param < 1.0)
        return result;

    // Alpha from span: alpha = 2 / (span + 1)
    const double alpha = 2.0 / (span_param + 1.0);

    result[0] = data[0];
    for (size_t i = 1; i < n; ++i) {
        result[i] = alpha * data[i] + (1.0 - alpha) * result[i - 1];
    }

    return result;
}

/// Exponentially weighted moving standard deviation
///
/// Uses West's centered update, which stays accurate for series whose level is
/// large relative to their volatility.
/// @param span_param Span in periods, alpha = 2 / (span + 1); must be finite and >= 1,
///                   otherwise the result is all NaN
auto ewma_std(span<const double> data, double span_param) -> vector<double> {
    const size_t n = data.size();
    vector<double> result(n, detail::QUIET_NAN);

    if (n < 2 || !std::isfinite(span_param) || span_param < 1.0)
        return result;

    const double alpha = 2.0 / (span_param + 1.0);
    double mean = data[0];
    double variance = 0.0;

    for (size_t i = 1; i < n; ++i) {
        const double diff = data[i] - mean;
        mean += alpha * diff;
        variance = (1.0 - alpha) * (variance + alpha * diff * diff);
        result[i] = std::sqrt(variance);
    }

    return result;
}

} // namespace finkit::stats
