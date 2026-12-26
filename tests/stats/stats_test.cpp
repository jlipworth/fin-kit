/// @file stats_test.cpp
/// @brief Tests for finkit.stats: rolling, covariance, signals and returns partitions

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <gtest/gtest.h>
#include <limits>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

import finkit.stats;

using namespace finkit::stats;
using std::span;
using std::string;
using std::vector;

namespace {

constexpr double NAN_VALUE = std::numeric_limits<double>::quiet_NaN();
constexpr double INF = std::numeric_limits<double>::infinity();

using Series = vector<double>;

/// Reference statistics, computed from scratch in extended precision
struct Batch {
    double mean{NAN_VALUE};
    double sum{NAN_VALUE};
    double variance{NAN_VALUE};
    double skewness{NAN_VALUE};
    double kurtosis{NAN_VALUE};
};

auto batch_stats(span<const double> x) -> Batch {
    const auto n = static_cast<long double>(x.size());
    long double sum = 0.0L;
    for (const double v : x) {
        sum += v;
    }
    const long double mean = sum / n;
    long double m2 = 0.0L;
    long double m3 = 0.0L;
    long double m4 = 0.0L;
    for (const double v : x) {
        const long double d = v - mean;
        m2 += d * d;
        m3 += d * d * d;
        m4 += d * d * d * d;
    }
    // Textbook adjusted estimators, written differently from the implementation
    const long double s2 = m2 / (n - 1);
    const long double s = std::sqrt(s2);
    return Batch{.mean = static_cast<double>(mean),
                 .sum = static_cast<double>(sum),
                 .variance = static_cast<double>(s2),
                 .skewness = static_cast<double>(n / ((n - 1) * (n - 2)) * m3 / (s * s * s)),
                 .kurtosis = static_cast<double>(n * (n + 1) / ((n - 1) * (n - 2) * (n - 3)) * m4 /
                                                     (s2 * s2) -
                                                 3 * (n - 1) * (n - 1) / ((n - 2) * (n - 3)))};
}

/// Unevaluated sum of two doubles (about 32 digits). long double is no substitute: it is
/// plain double on some platforms.
struct DoubleDouble {
    double hi{0.0};
    double lo{0.0};
};

auto renormalize(double a, double b) -> DoubleDouble {
    const double hi = a + b;
    return {.hi = hi, .lo = b - (hi - a)};
}

auto operator+(DoubleDouble a, DoubleDouble b) -> DoubleDouble {
    const double hi = a.hi + b.hi;
    const double v = hi - a.hi;
    const double error = (a.hi - (hi - v)) + (b.hi - v);
    return renormalize(hi, error + a.lo + b.lo);
}

auto operator*(DoubleDouble a, DoubleDouble b) -> DoubleDouble {
    const double hi = a.hi * b.hi;
    const double error = std::fma(a.hi, b.hi, -hi);
    return renormalize(hi, error + a.hi * b.lo + a.lo * b.hi);
}

auto operator-(DoubleDouble a, DoubleDouble b) -> DoubleDouble {
    return a + DoubleDouble{.hi = -b.hi, .lo = -b.lo};
}

auto operator/(DoubleDouble a, double b) -> DoubleDouble {
    const double q = a.hi / b;
    const DoubleDouble rest = a - DoubleDouble{.hi = q} * DoubleDouble{.hi = b};
    return renormalize(q, rest.hi / b);
}

/// Reference statistics of one window of a pair of series, computed directly from its
/// definition. Everything but the final, well-conditioned step is double-double.
struct WindowReference {
    double sum{0.0};
    double magnitude{0.0}; // Sum of absolute values of x
    double mean{0.0};
    double last_deviation{0.0}; // Last x - mean(x)
    double sxx{0.0};
    double syy{0.0};
    double sxy{0.0};
    double m3{0.0};
    double m4{0.0};
};

auto window_reference(span<const double> x, span<const double> y) -> WindowReference {
    DoubleDouble sum_x;
    DoubleDouble sum_y;
    WindowReference ref;
    for (size_t i = 0; i < x.size(); ++i) {
        sum_x = sum_x + DoubleDouble{.hi = x[i]};
        sum_y = sum_y + DoubleDouble{.hi = y[i]};
        ref.magnitude += std::abs(x[i]);
    }
    const auto n = static_cast<double>(x.size());
    const DoubleDouble mean_x = sum_x / n;
    const DoubleDouble mean_y = sum_y / n;
    DoubleDouble sxx;
    DoubleDouble syy;
    DoubleDouble sxy;
    DoubleDouble m3;
    DoubleDouble m4;
    for (size_t i = 0; i < x.size(); ++i) {
        const DoubleDouble dx = DoubleDouble{.hi = x[i]} - mean_x;
        const DoubleDouble dy = DoubleDouble{.hi = y[i]} - mean_y;
        const DoubleDouble dx2 = dx * dx;
        sxx = sxx + dx2;
        syy = syy + dy * dy;
        sxy = sxy + dx * dy;
        m3 = m3 + dx2 * dx;
        m4 = m4 + dx2 * dx2;
        ref.last_deviation = dx.hi;
    }
    ref.sum = sum_x.hi;
    ref.mean = mean_x.hi;
    ref.sxx = sxx.hi;
    ref.syy = syy.hi;
    ref.sxy = sxy.hi;
    ref.m3 = m3.hi;
    ref.m4 = m4.hi;
    return ref;
}

auto random_series(size_t n, uint64_t seed, double level = 0.0, double scale = 1.0) -> Series {
    std::mt19937_64 rng{seed};
    std::normal_distribution<double> dist{0.0, 1.0};
    Series out(n);
    for (double& v : out) {
        v = level + scale * dist(rng);
    }
    return out;
}

auto window_ending_at(const Series& x, size_t i, size_t window) -> span<const double> {
    return span<const double>(x).subspan(i + 1 - window, window);
}

void expect_series(const Series& actual, const Series& expected, double tolerance = 0.0) {
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < actual.size(); ++i) {
        if (std::isnan(expected[i])) {
            EXPECT_TRUE(std::isnan(actual[i])) << "index " << i << ": " << actual[i];
        } else if (std::isinf(expected[i])) {
            EXPECT_EQ(actual[i], expected[i]) << "index " << i;
        } else {
            EXPECT_NEAR(actual[i], expected[i], tolerance) << "index " << i;
        }
    }
}

void expect_all_nan(const Series& actual, size_t size) {
    expect_series(actual, Series(size, NAN_VALUE));
}

/// NaN-safe relative comparison
void expect_close(double actual, double expected, double rel, size_t index) {
    EXPECT_NEAR(actual, expected, rel * std::max(std::abs(expected), 1e-300)) << "index " << index;
}

/// Groups of `window` closely spaced values, each group far from the previous one
auto staircase(size_t n, size_t window) -> Series {
    Series x(n);
    for (size_t i = 0; i < n; ++i) {
        x[i] = 2.2 * static_cast<double>(i / window) + 0.1 * static_cast<double>(i % window);
    }
    return x;
}

/// Finite values whose deviations and sums overflow, followed by ordinary ones
const Series OVERFLOWING{1e308, 1e308, -1e308, 1, 2, 3, 4};

auto make_covariance(vector<Series> matrix) -> CovarianceMatrix {
    CovarianceMatrix cov;
    cov.matrix = std::move(matrix);
    return cov;
}

// ============================================================================
// Rolling
// ============================================================================

TEST(RollingMinMax, FirstWindowsKeepEarlierElements) {
    const Series x{10, 1, 8, 5};
    expect_series(rolling_min(x, 3), {NAN_VALUE, NAN_VALUE, 1, 1});
    expect_series(rolling_max(x, 3), {NAN_VALUE, NAN_VALUE, 10, 8});
}

TEST(RollingMinMax, MatchesBruteForce) {
    Series x = random_series(500, 1);
    for (double& v : x) {
        v = std::round(v * 4.0); // Force ties
    }
    for (const size_t window : {1U, 2U, 7U, 64U, 500U}) {
        const auto lo = rolling_min(x, window);
        const auto hi = rolling_max(x, window);
        const auto stats = rolling_stats(x, window);
        for (size_t i = window - 1; i < x.size(); ++i) {
            const auto w = window_ending_at(x, i, window);
            ASSERT_EQ(lo[i], std::ranges::min(w)) << window << " @ " << i;
            ASSERT_EQ(hi[i], std::ranges::max(w)) << window << " @ " << i;
            ASSERT_EQ(stats.min[i], lo[i]);
            ASSERT_EQ(stats.max[i], hi[i]);
        }
    }
}

TEST(RollingMinMax, NanAffectsOnlyWindowsContainingIt) {
    const Series x{3, 1, NAN_VALUE, 5, 4, 6, INF, 2};
    expect_series(rolling_min(x, 2), {NAN_VALUE, 1, NAN_VALUE, NAN_VALUE, 4, 4, 6, 2});
    expect_series(rolling_max(x, 2), {NAN_VALUE, 3, NAN_VALUE, NAN_VALUE, 5, 6, INF, INF});
}

TEST(RollingWindowGuards, ZeroWindowIsAllNan) {
    const Series x{1, 2, 3};
    for (const auto& fn : {rolling_mean, rolling_std, rolling_sum, rolling_min, rolling_max,
                           rolling_zscore, rolling_percentile_rank}) {
        expect_all_nan(fn(x, 0), 3);
        EXPECT_TRUE(fn(Series{}, 0).empty());
        EXPECT_TRUE(fn(Series{}, 3).empty());
    }
    const auto stats = rolling_stats(x, 0);
    for (const auto* field : {&stats.mean, &stats.std_dev, &stats.variance, &stats.skewness,
                              &stats.kurtosis, &stats.min, &stats.max}) {
        expect_all_nan(*field, 3);
    }
}

TEST(RollingWindowGuards, WindowLongerThanDataIsAllNan) {
    const Series x{1, 2, 3};
    for (const auto& fn : {rolling_mean, rolling_std, rolling_sum, rolling_min, rolling_max,
                           rolling_zscore, rolling_percentile_rank}) {
        expect_all_nan(fn(x, 4), 3);
        expect_all_nan(fn(x, std::numeric_limits<size_t>::max()), 3);
    }
    expect_all_nan(rolling_stats(x, 4).kurtosis, 3);
}

TEST(RollingWindowGuards, WindowOfOne) {
    const Series x{1, -2, 3};
    expect_series(rolling_mean(x, 1), x);
    expect_series(rolling_sum(x, 1), x);
    expect_series(rolling_min(x, 1), x);
    expect_series(rolling_max(x, 1), x);
    expect_all_nan(rolling_std(x, 1), 3);
    expect_all_nan(rolling_zscore(x, 1), 3);
    const auto stats = rolling_stats(x, 1);
    expect_series(stats.mean, x);
    expect_all_nan(stats.variance, 3);
    expect_all_nan(stats.skewness, 3);
}

TEST(RollingAccumulatorTest, ZeroWindowStaysEmpty) {
    RollingAccumulator acc(0);
    acc.push(1.0);
    acc.push(2.0);
    EXPECT_EQ(acc.count(), 0U);
    EXPECT_FALSE(acc.is_full());
    EXPECT_TRUE(std::isnan(acc.mean()));
    EXPECT_TRUE(std::isnan(acc.variance()));
    EXPECT_TRUE(std::isnan(acc.min()));
    EXPECT_TRUE(std::isnan(acc.max()));
}

TEST(RollingAccumulatorTest, MatchesBatchWhileFillingAndSliding) {
    const Series x = random_series(3000, 2, 50.0, 2.0);
    constexpr size_t WINDOW = 20;
    RollingAccumulator acc(WINDOW);
    for (size_t i = 0; i < x.size(); ++i) {
        acc.push(x[i]);
        const size_t count = std::min(i + 1, WINDOW);
        ASSERT_EQ(acc.count(), count);
        ASSERT_EQ(acc.is_full(), count == WINDOW);
        const auto w = window_ending_at(x, i, count);
        const auto ref = batch_stats(w);
        expect_close(acc.mean(), ref.mean, 1e-13, i);
        ASSERT_EQ(acc.min(), std::ranges::min(w));
        ASSERT_EQ(acc.max(), std::ranges::max(w));
        if (count >= 2) {
            expect_close(acc.variance(), ref.variance, 1e-10, i);
        } else {
            EXPECT_TRUE(std::isnan(acc.variance()));
        }
    }
}

TEST(RollingAccumulatorTest, LeadingOutlierDoesNotCauseRepeatedRecomputation) {
    // The mean stays hundreds of standard deviations from the first value while filling
    constexpr size_t WINDOW = 60000;
    Series x = random_series(WINDOW, 53);
    const auto fill_time = [&x] {
        const auto start = std::chrono::steady_clock::now();
        RollingAccumulator acc(WINDOW);
        for (const double v : x) {
            acc.push(v);
        }
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        EXPECT_NEAR(acc.variance(), batch_stats(x).variance, 1e-9 * acc.variance());
        return elapsed.count();
    };
    const double ordinary = fill_time();
    x[0] = 1e9;
    // Quadratic if every push recomputes: thousands of times slower
    EXPECT_LT(fill_time(), 0.1 + 20.0 * ordinary);
}

TEST(RollingAccumulatorTest, RecoversAfterNonFiniteEviction) {
    for (const double bad : {NAN_VALUE, INF, -INF}) {
        RollingAccumulator acc(3);
        for (const double v : {1.0, bad, 3.0}) {
            acc.push(v);
        }
        EXPECT_FALSE(std::isfinite(acc.mean()));
        EXPECT_TRUE(std::isnan(acc.variance()));
        acc.push(5.0);
        EXPECT_TRUE(std::isnan(acc.variance()));
        acc.push(10.0); // Window {3, 5, 10}
        EXPECT_DOUBLE_EQ(acc.mean(), 6.0);
        EXPECT_DOUBLE_EQ(acc.variance(), 13.0);
        EXPECT_EQ(acc.min(), 3.0);
        EXPECT_EQ(acc.max(), 10.0);
    }
}

TEST(RollingStatsTest, MatchesBatchOverManyResyncs) {
    // Trending series at a large level: stresses drift of incremental updates
    Series x = random_series(10000, 3, 1e6, 0.5);
    for (size_t i = 0; i < x.size(); ++i) {
        x[i] += 0.01 * static_cast<double>(i);
    }
    constexpr size_t WINDOW = 50;
    const auto stats = rolling_stats(x, WINDOW);
    const auto std_only = rolling_std(x, WINDOW);
    const auto mean_only = rolling_mean(x, WINDOW);
    EXPECT_EQ(stats.window_size, WINDOW);
    for (size_t i = 0; i < WINDOW - 1; ++i) {
        EXPECT_TRUE(std::isnan(stats.mean[i]) && std::isnan(std_only[i]) &&
                    std::isnan(mean_only[i]) && std::isnan(stats.skewness[i]));
    }
    for (size_t i = WINDOW - 1; i < x.size(); ++i) {
        const auto ref = batch_stats(window_ending_at(x, i, WINDOW));
        expect_close(stats.mean[i], ref.mean, 1e-14, i);
        expect_close(mean_only[i], ref.mean, 1e-14, i);
        expect_close(stats.variance[i], ref.variance, 1e-9, i);
        expect_close(stats.std_dev[i], std::sqrt(ref.variance), 1e-9, i);
        expect_close(std_only[i], std::sqrt(ref.variance), 1e-9, i);
        ASSERT_NEAR(stats.skewness[i], ref.skewness, 1e-8) << i;
        ASSERT_NEAR(stats.kurtosis[i], ref.kurtosis, 1e-8) << i;
    }
}

TEST(RollingStatsTest, AllFieldsHaveInputLength) {
    const auto stats = rolling_stats(Series{1, 2, 4, 8, 16}, 4);
    for (const auto* field : {&stats.mean, &stats.std_dev, &stats.variance, &stats.skewness,
                              &stats.kurtosis, &stats.min, &stats.max}) {
        ASSERT_EQ(field->size(), 5U);
        EXPECT_TRUE(std::isnan((*field)[2]));
        EXPECT_TRUE(std::isfinite((*field)[3]));
        EXPECT_TRUE(std::isfinite((*field)[4]));
    }
    // Adjusted sample estimators of {1, 2, 4, 8}, from exact rational arithmetic
    EXPECT_NEAR(stats.skewness[3], 1.1376243669576884, 1e-12);
    EXPECT_NEAR(stats.kurtosis[3], 0.7576559546313800, 1e-12);
}

TEST(RollingStatsTest, PrecisionSurvivesDepartedSpike) {
    // Naive incremental sums keep the rounding error of 1e12^2 after the spike leaves
    Series x = random_series(200, 4, 0.0, 1e-3);
    x[50] = 1e12;
    constexpr size_t WINDOW = 10;
    const auto stats = rolling_stats(x, WINDOW);
    const auto std_only = rolling_std(x, WINDOW);
    const auto sum = rolling_sum(x, WINDOW);
    for (size_t i = WINDOW - 1; i < x.size(); ++i) {
        const auto ref = batch_stats(window_ending_at(x, i, WINDOW));
        expect_close(stats.variance[i], ref.variance, 1e-9, i);
        expect_close(std_only[i], std::sqrt(ref.variance), 1e-9, i);
        ASSERT_NEAR(sum[i], ref.sum, 1e-15 * std::max(1.0, std::abs(ref.sum))) << i;
        if (i < 50 || i >= 50 + WINDOW) {
            ASSERT_NEAR(stats.kurtosis[i], ref.kurtosis, 1e-8) << i;
        }
    }
}

TEST(RollingStatsTest, ConstantWindowAfterNoiseHasExactlyZeroVariance) {
    Series x = random_series(30, 5, 0.1, 1.0);
    x.insert(x.end(), 10, 0.1);
    const auto std_dev = rolling_std(x, 5);
    const auto stats = rolling_stats(x, 5);
    const auto zscore = rolling_zscore(x, 5);
    for (size_t i = 34; i < x.size(); ++i) {
        EXPECT_EQ(std_dev[i], 0.0);
        EXPECT_EQ(stats.variance[i], 0.0);
        EXPECT_TRUE(std::isnan(stats.skewness[i]));
        EXPECT_TRUE(std::isnan(stats.kurtosis[i]));
        EXPECT_EQ(zscore[i], 0.0);
    }
}

TEST(RollingNonFinite, ResultsRecoverExactly) {
    constexpr size_t WINDOW = 4;
    for (const double bad : {NAN_VALUE, INF, -INF}) {
        for (const size_t position : {0U, 2U, 10U}) { // During warm-up and after it
            Series x = random_series(40, 6, 5.0);
            x[position] = bad;
            const auto mean = rolling_mean(x, WINDOW);
            const auto sum = rolling_sum(x, WINDOW);
            const auto std_dev = rolling_std(x, WINDOW);
            const auto stats = rolling_stats(x, WINDOW);
            for (size_t i = WINDOW - 1; i < x.size(); ++i) {
                if (position <= i && i < position + WINDOW) {
                    if (std::isnan(bad)) {
                        EXPECT_TRUE(std::isnan(sum[i]) && std::isnan(mean[i])) << i;
                        EXPECT_TRUE(std::isnan(stats.mean[i])) << i;
                    } else {
                        EXPECT_EQ(sum[i], bad) << i;
                        EXPECT_EQ(mean[i], bad) << i;
                        EXPECT_EQ(stats.mean[i], bad) << i;
                    }
                    EXPECT_TRUE(std::isnan(std_dev[i]) && std::isnan(stats.variance[i])) << i;
                    EXPECT_TRUE(std::isnan(stats.skewness[i])) << i;
                } else {
                    const auto ref = batch_stats(window_ending_at(x, i, WINDOW));
                    expect_close(sum[i], ref.sum, 1e-14, i);
                    expect_close(mean[i], ref.mean, 1e-14, i);
                    expect_close(stats.mean[i], ref.mean, 1e-14, i);
                    expect_close(std_dev[i], std::sqrt(ref.variance), 1e-12, i);
                    EXPECT_NEAR(stats.skewness[i], ref.skewness, 1e-10) << i;
                }
            }
        }
    }
}

TEST(RollingNonFinite, OpposingInfinitiesSumToNan) {
    expect_series(rolling_sum(Series{INF, -INF, 1, 2}, 2), {NAN_VALUE, NAN_VALUE, -INF, 3});
}

TEST(RollingZscore, PreservesNanInsteadOfZero) {
    const auto z = rolling_zscore(Series{1, 2, NAN_VALUE, 4, 5, 7}, 2);
    const double unit = std::sqrt(0.5);
    expect_series(z, {NAN_VALUE, unit, NAN_VALUE, NAN_VALUE, unit, unit}, 1e-14);
}

TEST(RollingZscore, LowVolatilitySeriesIsNotFlattened) {
    const Series x = random_series(100, 7);
    Series scaled = x;
    for (double& v : scaled) {
        v *= 1e-12;
    }
    expect_series(rolling_zscore(scaled, 10), rolling_zscore(x, 10), 1e-9);
}

TEST(Ewma, KnownValuesAndSpanValidation) {
    const Series x{1, 2, 3};
    expect_series(ewma(x, 3.0), {1.0, 1.5, 2.25}, 1e-15);
    expect_series(ewma(x, 1.0), x); // alpha = 1
    for (const double bad : {-1.0, 0.0, 0.999, NAN_VALUE, INF}) {
        expect_all_nan(ewma(x, bad), 3);
        expect_all_nan(ewma_std(x, bad), 3);
    }
    EXPECT_TRUE(ewma(Series{}, 3.0).empty());
    EXPECT_TRUE(ewma_std(Series{}, 3.0).empty());
    expect_all_nan(ewma_std(Series{1.0}, 3.0), 1);
}

TEST(EwmaStd, NoCatastrophicCancellationAtHighOffset) {
    const Series expected{NAN_VALUE, 0.4714045207910317, 0.4157397096415490, 0.4996569467863719};
    expect_series(ewma_std(Series{1, 2, 1, 2}, 5.0), expected, 1e-12);
    expect_series(ewma_std(Series{1e8 + 1, 1e8 + 2, 1e8 + 1, 1e8 + 2}, 5.0), expected, 1e-7);
}

TEST(RollingStatsTest, HigherMomentsDoNotDriftOnStaircasesAndRamps) {
    constexpr size_t N = 5000;
    Series ramp(N);
    for (size_t i = 0; i < N; ++i) {
        ramp[i] = 0.37 * static_cast<double>(i);
    }
    // Both sides of the switch from direct to incremental higher moments
    for (const size_t window : {4U, 5U, 8U, 16U, 17U, 24U, 64U}) {
        for (const Series& x : {staircase(N, window), ramp}) {
            const auto stats = rolling_stats(x, window);
            const auto n = static_cast<double>(window);
            // Excess kurtosis of any sample is at least that of a two-point distribution
            const double bound =
                ((n + 1.0) * -2.0 + 6.0) * (n - 1.0) / ((n - 2.0) * (n - 3.0)) - 1e-9;
            for (size_t i = window - 1; i < N; ++i) {
                const auto ref = batch_stats(window_ending_at(x, i, window));
                ASSERT_NEAR(stats.skewness[i], ref.skewness, 1e-7) << window << " @ " << i;
                ASSERT_NEAR(stats.kurtosis[i], ref.kurtosis, 1e-7) << window << " @ " << i;
                ASSERT_GE(stats.kurtosis[i], bound) << window << " @ " << i;
            }
        }
    }
    // Four equally spaced values
    EXPECT_NEAR(rolling_stats(staircase(N, 4), 4).kurtosis.back(), -1.2, 1e-8);
}

TEST(RollingNonFinite, RecoversFromOverflowOfFiniteValues) {
    for (const size_t window : {2U, 3U}) {
        const auto stats = rolling_stats(OVERFLOWING, window);
        const auto std_only = rolling_std(OVERFLOWING, window);
        const auto sum = rolling_sum(OVERFLOWING, window);
        const auto mean = rolling_mean(OVERFLOWING, window);
        RollingAccumulator acc(window);
        for (size_t i = 0; i < OVERFLOWING.size(); ++i) {
            acc.push(OVERFLOWING[i]);
            if (i + 1 < window) {
                continue;
            }
            if (i < 2 + window) {
                if (i >= 2) { // Mixed signs: an overflowed variance is not zero variance
                    EXPECT_FALSE(std::isfinite(std_only[i])) << window << " @ " << i;
                    EXPECT_FALSE(std::isfinite(stats.variance[i])) << window << " @ " << i;
                    EXPECT_FALSE(std::isfinite(acc.variance())) << window << " @ " << i;
                }
                continue;
            }
            const auto ref = batch_stats(window_ending_at(OVERFLOWING, i, window));
            EXPECT_DOUBLE_EQ(std_only[i], std::sqrt(ref.variance)) << window << " @ " << i;
            EXPECT_DOUBLE_EQ(stats.variance[i], ref.variance) << window << " @ " << i;
            EXPECT_DOUBLE_EQ(stats.mean[i], ref.mean) << window << " @ " << i;
            EXPECT_DOUBLE_EQ(acc.mean(), ref.mean) << window << " @ " << i;
            EXPECT_DOUBLE_EQ(acc.variance(), ref.variance) << window << " @ " << i;
            EXPECT_DOUBLE_EQ(sum[i], ref.sum) << window << " @ " << i;
            EXPECT_DOUBLE_EQ(mean[i], ref.mean) << window << " @ " << i;
        }
    }
    EXPECT_EQ(rolling_sum(OVERFLOWING, 2)[1], INF);
}

TEST(RollingSum, RecoversFromSpikesOfDifferentMagnitudes) {
    // The second spike hides below the resolution of the first
    Series x(10, 1.0);
    x.insert(x.end(), {1e35, 1e18});
    x.insert(x.end(), 20, 1.0);
    constexpr size_t WINDOW = 10;
    const auto sum = rolling_sum(x, WINDOW);
    const auto mean = rolling_mean(x, WINDOW);
    EXPECT_EQ(sum[9], 10.0);
    EXPECT_DOUBLE_EQ(sum[20], 1e18);
    for (size_t i = 11 + WINDOW; i < x.size(); ++i) {
        EXPECT_EQ(sum[i], 10.0) << i;
        EXPECT_DOUBLE_EQ(mean[i], 1.0) << i;
    }
}

TEST(RollingSum, RecoversFromOpposingSpikes) {
    // The spikes cancel in the sum of every window that contains both
    Series x(10, 1.0);
    x.insert(x.end(), {1e35, -1e35});
    x.insert(x.end(), 20, 1.0);
    constexpr size_t WINDOW = 10;
    const auto sum = rolling_sum(x, WINDOW);
    for (size_t i = 11 + WINDOW; i < x.size(); ++i) {
        EXPECT_EQ(sum[i], 10.0) << i;
    }
}

TEST(RollingMean, ConstantSeriesIsExact) {
    // Multiplying by 1.0 / window instead of dividing would yield 1 - 1.1e-16 for 49
    for (const size_t window : {3U, 10U, 49U, 98U}) {
        const auto mean = rolling_mean(Series(200, 1.0), window);
        for (size_t i = window - 1; i < mean.size(); ++i) {
            ASSERT_EQ(mean[i], 1.0) << window << " @ " << i;
        }
    }
}

TEST(RollingSum, MatchesBatchAcrossBlocksAndGaps) {
    // Several resync intervals, with sums crossing zero and scattered non-finite values
    Series x = random_series(9000, 8);
    for (const size_t i : {0U, 1500U, 1502U, 4000U, 8999U}) {
        x[i] = NAN_VALUE;
    }
    x[6000] = INF;
    for (const size_t window : {1U, 2U, 21U, 1500U}) {
        const auto sum = rolling_sum(x, window);
        const auto mean = rolling_mean(x, window);
        for (size_t i = window - 1; i < x.size(); ++i) {
            const double expected = batch_stats(window_ending_at(x, i, window)).sum;
            if (std::isfinite(expected)) {
                ASSERT_NEAR(sum[i], expected, 2e-12) << window << " @ " << i;
                ASSERT_NEAR(mean[i], expected / static_cast<double>(window), 1e-12)
                    << window << " @ " << i;
            } else {
                ASSERT_EQ(std::isnan(sum[i]), std::isnan(expected)) << window << " @ " << i;
                ASSERT_EQ(std::isinf(sum[i]), std::isinf(expected)) << window << " @ " << i;
            }
        }
    }
}

TEST(RollingPercentileRank, NonFiniteValuesInvalidateTheirWindows) {
    for (const double bad : {NAN_VALUE, INF, -INF}) {
        expect_series(rolling_percentile_rank(Series{1, 2, 3, bad, 3, 5, 4}, 3),
                      {NAN_VALUE, NAN_VALUE, 100, NAN_VALUE, NAN_VALUE, NAN_VALUE, 50});
    }
}

TEST(NegligibleVariance, OverflowingLevelIsNotMistakenForConstant) {
    // Variances overflow, so the results are undefined rather than "no variation"
    const Series x{1e200, 3e200, 2e200, 5e200};
    EXPECT_TRUE(std::isnan(calculate_autocorrelation(x, 1)));
    EXPECT_TRUE(std::isnan(correlation(x, x)));
    EXPECT_TRUE(std::isnan(rolling_correlation(x, x, 3)[3]));
    // Truly constant series stay constant at any level
    const Series flat(4, 1e200);
    EXPECT_EQ(calculate_autocorrelation(flat, 1), 0.0);
    EXPECT_EQ(correlation(flat, flat), 0.0);
    EXPECT_EQ(rolling_zscore(flat, 3)[3], 0.0);
}

TEST(RollingSum, WindowOfOneReturnsTheInputExactly) {
    const Series x{0.1, 0.7, 0.3, 1e-3, 0.2, NAN_VALUE, INF, -INF, 0.4};
    expect_series(rolling_sum(x, 1), x);
    expect_series(rolling_mean(x, 1), x);
}

TEST(RollingZscore, SmallDeviationsAtHighLevelAreExact) {
    // Both deviations are multiples of the spacing of doubles, but their mean is not
    const auto z = rolling_zscore(Series{1e6, 1e6 + 2e-9}, 2);
    EXPECT_NEAR(z[1], std::sqrt(0.5), 1e-15);
}

TEST(RollingStatsTest, FourthMomentRecoversFromOverflow) {
    // The fourth moment hovers around the largest double while the variance stays ordinary
    constexpr size_t WINDOW = 20;
    constexpr double SCALE = 4e76;
    const Series unit = random_series(500, 50);
    Series x = unit;
    for (double& v : x) {
        v *= SCALE;
    }
    const auto stats = rolling_stats(x, WINDOW);
    const auto expected = rolling_stats(unit, WINDOW);
    size_t finite = 0;
    for (size_t i = WINDOW - 1; i < x.size(); ++i) {
        const auto w = window_ending_at(unit, i, WINDOW);
        if (window_reference(w, w).m4 * SCALE * SCALE * SCALE * SCALE < 1e308) {
            ++finite;
            ASSERT_NEAR(stats.skewness[i], expected.skewness[i], 1e-8) << i;
            ASSERT_NEAR(stats.kurtosis[i], expected.kurtosis[i], 1e-8) << i;
        }
    }
    EXPECT_GT(finite, 100U);
    EXPECT_LT(finite, 400U);
}

// ============================================================================
// Covariance
// ============================================================================

TEST(Covariance, KnownValuesAndInvalidSizes) {
    const Series x{1, 2, 3, 4};
    const Series y{2, 4, 6, 9};
    EXPECT_NEAR(covariance(x, x), 5.0 / 3.0, 1e-15);
    EXPECT_NEAR(covariance(x, y), 11.5 / 3.0, 1e-14);
    EXPECT_NEAR(correlation(x, y), 11.5 / std::sqrt(5.0 * 26.75), 1e-15);
    EXPECT_TRUE(std::isnan(covariance(x, Series{1, 2})));
    EXPECT_TRUE(std::isnan(correlation(Series{1}, Series{1})));
}

TEST(Correlation, LowVolatilityIsNotZeroedAndConstantsAre) {
    const Series x = random_series(50, 10, 0.05, 1e-9);
    Series y = x;
    std::ranges::reverse(y);
    Series scaled_x = x;
    for (double& v : scaled_x) {
        v = (v - 0.05) * 1e9;
    }
    EXPECT_NEAR(correlation(x, y), correlation(scaled_x, y), 1e-6);
    EXPECT_NEAR(correlation(x, x), 1.0, 1e-15);
    EXPECT_LE(correlation(x, x), 1.0);
    // 100.1 is not representable: naive centering leaves noise that correlates
    EXPECT_EQ(correlation(Series(50, 100.1), x), 0.0);
    EXPECT_EQ(correlation(x, Series(50, 0.1)), 0.0);
}

TEST(Correlation, NanPropagates) {
    EXPECT_TRUE(std::isnan(correlation(Series{1, NAN_VALUE, 3}, Series{1, 2, 3})));
    EXPECT_TRUE(std::isnan(correlation(Series{1, 2, 3}, Series{1, 2, INF})));
}

TEST(CovarianceMatrixTest, MatchesPairwiseAndIsSymmetric) {
    const vector<Series> returns{random_series(300, 11, 0.001, 0.01),
                                 random_series(300, 12, -0.002, 0.02),
                                 random_series(300, 13, 0.0, 1e-7), Series(300, 0.1)};
    const vector<string> symbols{"A", "B", "C", "D"};
    const auto cov = calculate_covariance_matrix(returns, symbols);
    ASSERT_EQ(cov.size(), 4U);
    EXPECT_EQ(cov.symbols, symbols);
    EXPECT_EQ(cov.observations, 300U);
    EXPECT_FALSE(cov.lookback_days.has_value());
    const auto corr = to_correlation_matrix(cov);
    ASSERT_EQ(corr.size(), 4U);
    for (size_t i = 0; i < 4; ++i) {
        for (size_t j = 0; j < 4; ++j) {
            const double scale = cov.std_dev(i) * cov.std_dev(j);
            EXPECT_NEAR(cov.get(i, j), covariance(returns[i], returns[j]), 1e-13 * scale);
            EXPECT_EQ(cov.get(i, j), cov.get(j, i));
            EXPECT_NEAR(corr.get(i, j), i == j ? 1.0 : correlation(returns[i], returns[j]), 1e-13);
        }
    }
    EXPECT_EQ(cov.variance(3), 0.0);
}

TEST(CovarianceMatrixTest, RejectsMalformedInput) {
    const vector<Series> good{{1, 2, 3}, {3, 1, 2}};
    const vector<vector<Series>> malformed{
        {},
        {{}, {}},
        {{1}, {2}},
        {{1, 2, 3}, {1, 2}}, // Short row: formerly read out of bounds
        {{1, 2}, {1, 2, 3}}, // Long row
        {{1, 2, 3}, {}},
    };
    for (const auto& returns : malformed) {
        const vector<string> symbols(returns.size(), "X");
        EXPECT_EQ(calculate_covariance_matrix(returns, symbols).size(), 0U);
        EXPECT_EQ(calculate_ewma_covariance(returns, symbols, 5.0).size(), 0U);
    }
    for (const auto& symbols : vector<vector<string>>{{}, {"A"}, {"A", "B", "C"}}) {
        EXPECT_EQ(calculate_covariance_matrix(good, symbols).size(), 0U);
        EXPECT_EQ(calculate_ewma_covariance(good, symbols, 5.0).size(), 0U);
    }
    EXPECT_EQ(calculate_covariance_matrix(good, {"A", "B"}).size(), 2U);
}

TEST(EwmaCovariance, MatchesDirectWeightedFormula) {
    const vector<Series> returns{random_series(60, 14, 0.01, 0.02), random_series(60, 15, 1.0)};
    constexpr double HALFLIFE = 7.5;
    const auto cov = calculate_ewma_covariance(returns, {"A", "B"}, HALFLIFE);
    ASSERT_EQ(cov.size(), 2U);
    EXPECT_EQ(cov.observations, 60U);

    vector<long double> w(60);
    long double total = 0.0L;
    for (size_t t = 0; t < 60; ++t) {
        w[t] = std::pow(0.5L, static_cast<long double>(59 - t) / HALFLIFE);
        total += w[t];
    }
    long double sum_sq = 0.0L;
    long double mean[2] = {0.0L, 0.0L};
    for (size_t t = 0; t < 60; ++t) {
        w[t] /= total;
        sum_sq += w[t] * w[t];
        mean[0] += w[t] * returns[0][t];
        mean[1] += w[t] * returns[1][t];
    }
    for (size_t i = 0; i < 2; ++i) {
        for (size_t j = 0; j < 2; ++j) {
            long double expected = 0.0L;
            for (size_t t = 0; t < 60; ++t) {
                expected += w[t] * (returns[i][t] - mean[i]) * (returns[j][t] - mean[j]);
            }
            expected /= 1.0L - sum_sq;
            EXPECT_NEAR(cov.get(i, j), static_cast<double>(expected), 1e-14);
        }
    }
}

TEST(EwmaCovariance, HalflifeValidationAndLimits) {
    const vector<Series> returns{{1, 2, 4, 3}, {2, 1, 1, 5}};
    const vector<string> symbols{"A", "B"};
    for (const double bad : {0.0, -1.0, NAN_VALUE, INF, -INF}) {
        EXPECT_EQ(calculate_ewma_covariance(returns, symbols, bad).size(), 0U) << bad;
    }
    // All weight on one observation: 1 - sum(w^2) vanishes
    EXPECT_EQ(calculate_ewma_covariance(returns, symbols, 1e-3).size(), 0U);
    // Very long halflife: equal weights, i.e. the sample covariance
    const auto flat = calculate_ewma_covariance(returns, symbols, 1e12);
    const auto sample = calculate_covariance_matrix(returns, symbols);
    ASSERT_EQ(flat.size(), 2U);
    for (size_t i = 0; i < 2; ++i) {
        for (size_t j = 0; j < 2; ++j) {
            EXPECT_NEAR(flat.get(i, j), sample.get(i, j), 1e-10);
        }
    }
}

TEST(EwmaCovariance, ObsoleteOutlierCostsNoPrecision) {
    // The outlier's weight is 2^-199: its true contribution is far below 1e-30
    vector<Series> returns{random_series(200, 16, 0.0, 0.01), random_series(200, 17, 0.0, 0.01)};
    const vector<string> symbols{"A", "B"};
    returns[0][0] = 0.0;
    const auto expected = calculate_ewma_covariance(returns, symbols, 1.0);
    returns[0][0] = 1e12;
    const auto actual = calculate_ewma_covariance(returns, symbols, 1.0);
    ASSERT_EQ(actual.size(), 2U);
    for (size_t i = 0; i < 2; ++i) {
        for (size_t j = 0; j < 2; ++j) {
            EXPECT_NEAR(actual.get(i, j), expected.get(i, j), 1e-17);
        }
    }
}

TEST(EwmaCovariance, BiasCorrectionIsExactForShortHalflives) {
    // With two observations the weights cancel: cov = (x1 - x0) * (y1 - y0) / 2
    for (const double halflife : {0.03, 0.05, 0.5, 10.0}) {
        const auto cov = calculate_ewma_covariance({{1, 2}, {5, 2}}, {"A", "B"}, halflife);
        ASSERT_EQ(cov.size(), 2U) << halflife;
        EXPECT_NEAR(cov.get(0, 0), 0.5, 1e-14) << halflife;
        EXPECT_NEAR(cov.get(0, 1), -1.5, 1e-14) << halflife;
        EXPECT_NEAR(cov.get(1, 1), 4.5, 1e-13) << halflife;
    }
}

TEST(CorrelationMatrixTest, ClampsGuardsAndValidates) {
    // Off-diagonal slightly above the Cauchy-Schwarz bound
    const auto clamped =
        to_correlation_matrix(make_covariance({{1.0, 1.0 + 1e-9}, {1.0 + 1e-9, 1.0}}));
    EXPECT_EQ(clamped.get(0, 1), 1.0);
    const auto negative = to_correlation_matrix(make_covariance({{1.0, -1.1}, {-1.1, 1.0}}));
    EXPECT_EQ(negative.get(1, 0), -1.0);

    // Standard deviation 1e-11: below the former threshold
    const auto low_vol = to_correlation_matrix(make_covariance({{1e-22, 5e-23}, {5e-23, 1e-22}}));
    EXPECT_NEAR(low_vol.get(0, 1), 0.5, 1e-14);

    const auto zero_vol = to_correlation_matrix(make_covariance({{0.0, 0.0}, {0.0, 1.0}}));
    EXPECT_EQ(zero_vol.get(0, 0), 1.0);
    EXPECT_EQ(zero_vol.get(0, 1), 0.0);

    EXPECT_EQ(to_correlation_matrix(make_covariance({{1.0, 0.5}, {0.5}})).size(), 0U);
    EXPECT_EQ(to_correlation_matrix(make_covariance({{1.0, 0.5}})).size(), 0U);
    EXPECT_EQ(to_correlation_matrix(CovarianceMatrix{}).size(), 0U);
}

TEST(CorrelationMatrixTest, NonFinitePropagatesPastZeroVariance) {
    const auto corr = to_correlation_matrix(calculate_covariance_matrix(
        {{0.1, 0.1, 0.1}, {1, NAN_VALUE, 2}, {1, 3, 2}}, {"CONSTANT", "NAN", "GOOD"}));
    ASSERT_EQ(corr.size(), 3U);
    for (size_t i = 0; i < 3; ++i) {
        EXPECT_TRUE(std::isnan(corr.get(1, i))) << i;
        EXPECT_TRUE(std::isnan(corr.get(i, 1))) << i;
    }
    EXPECT_EQ(corr.get(0, 0), 1.0);
    EXPECT_EQ(corr.get(0, 2), 0.0);
    EXPECT_EQ(corr.get(2, 2), 1.0);

    const auto infinite = to_correlation_matrix(make_covariance({{INF, 0.5}, {0.5, 1.0}}));
    EXPECT_TRUE(std::isnan(infinite.get(0, 0)));
    EXPECT_TRUE(std::isnan(infinite.get(0, 1)));
    EXPECT_EQ(infinite.get(1, 1), 1.0);
}

TEST(ShrinkCovariance, InterpolatesAndValidates) {
    const CovarianceMatrix sample{.matrix = {{4.0, 1.0}, {1.0, 2.0}},
                                  .symbols = {"A", "B"},
                                  .observations = 10,
                                  .lookback_days = 5};
    const auto half = shrink_covariance(sample, 0.5);
    EXPECT_EQ(half.matrix, (vector<Series>{{3.5, 0.5}, {0.5, 2.5}}));
    EXPECT_EQ(half.symbols, sample.symbols);
    EXPECT_EQ(half.observations, 10U);
    EXPECT_EQ(half.lookback_days, sample.lookback_days);
    EXPECT_EQ(shrink_covariance(sample, 0.0).matrix, sample.matrix);
    EXPECT_EQ(shrink_covariance(sample, 1.0).matrix, (vector<Series>{{3.0, 0.0}, {0.0, 3.0}}));
    for (const double bad : {-0.01, 1.01, NAN_VALUE, INF}) {
        EXPECT_EQ(shrink_covariance(sample, bad).size(), 0U) << bad;
    }
    EXPECT_EQ(shrink_covariance(make_covariance({{1.0, 0.5}, {0.5}}), 0.5).size(), 0U);
    EXPECT_EQ(shrink_covariance(CovarianceMatrix{}, 0.5).size(), 0U);
}

TEST(RollingPair, MatchesExactBatchComputation) {
    // Correlated random walks at different levels, several resync intervals long
    constexpr size_t N = 6000;
    const Series common = random_series(N, 20);
    const Series noise = random_series(N, 21);
    Series x(N);
    Series y(N);
    double level_x = 1e5;
    double level_y = 0.04;
    for (size_t i = 0; i < N; ++i) {
        level_x += common[i];
        level_y += 1e-4 * (0.6 * common[i] + 0.8 * noise[i]);
        x[i] = level_x;
        y[i] = level_y;
    }
    for (const size_t window : {2U, 20U, 1500U}) {
        const auto corr = rolling_correlation(x, y, window);
        const auto beta = rolling_beta(y, x, window);
        ASSERT_EQ(corr.size(), N);
        ASSERT_EQ(beta.size(), N);
        for (size_t i = 0; i < N; i += (window > 100 ? 37 : 1)) {
            if (i + 1 < window) {
                ASSERT_TRUE(std::isnan(corr[i]) && std::isnan(beta[i]));
                continue;
            }
            const auto wx = window_ending_at(x, i, window);
            const auto wy = window_ending_at(y, i, window);
            ASSERT_NEAR(corr[i], correlation(wx, wy), 1e-9) << window << " @ " << i;
            const double expected = covariance(wx, wy) / covariance(wx, wx);
            ASSERT_NEAR(beta[i], expected, 1e-9 * std::max(1e-4, std::abs(expected)))
                << window << " @ " << i;
        }
    }
}

TEST(RollingPair, LowVolatilityBetaIsNotZeroed) {
    const Series x = random_series(100, 22, 0.05, 1e-6); // Variance 1e-12
    Series y(x.size());
    std::ranges::transform(x, y.begin(), [](double v) { return 2.0 * v; });
    const auto beta = rolling_beta(y, x, 10);
    const auto corr = rolling_correlation(x, y, 10);
    for (size_t i = 9; i < x.size(); ++i) {
        EXPECT_NEAR(beta[i], 2.0, 1e-9);
        EXPECT_NEAR(corr[i], 1.0, 1e-9);
        EXPECT_LE(corr[i], 1.0);
    }
}

TEST(RollingPair, RecoversFromNonFiniteAndSpikes) {
    constexpr size_t WINDOW = 8;
    for (const double bad : {NAN_VALUE, INF, 1e14}) {
        Series x = random_series(80, 23);
        Series y = random_series(80, 24);
        x[3] = bad;
        y[30] = bad;
        const auto corr = rolling_correlation(x, y, WINDOW);
        const auto beta = rolling_beta(y, x, WINDOW);
        for (size_t i = WINDOW - 1; i < x.size(); ++i) {
            const bool affected = i < 3 + WINDOW || (i >= 30 && i < 30 + WINDOW);
            if (affected && !std::isfinite(bad)) {
                EXPECT_TRUE(std::isnan(corr[i]) && std::isnan(beta[i])) << i;
            } else if (!affected) {
                const auto wx = window_ending_at(x, i, WINDOW);
                const auto wy = window_ending_at(y, i, WINDOW);
                EXPECT_NEAR(corr[i], correlation(wx, wy), 1e-9) << i;
                EXPECT_NEAR(beta[i], covariance(wx, wy) / covariance(wx, wx), 1e-9) << i;
            }
        }
    }
}

TEST(RollingPair, RecoversFromOverflowOfFiniteValues) {
    const Series y{3, 1, 2, 5, 4, 7, 9};
    constexpr size_t WINDOW = 3;
    const auto corr = rolling_correlation(OVERFLOWING, y, WINDOW);
    const auto beta = rolling_beta(y, OVERFLOWING, WINDOW);
    for (size_t i = WINDOW - 1; i < y.size(); ++i) {
        if (i < 2 + WINDOW) {
            EXPECT_TRUE(std::isnan(corr[i])) << i; // Not 0: the series do vary
            continue;
        }
        const auto wx = window_ending_at(OVERFLOWING, i, WINDOW);
        const auto wy = window_ending_at(y, i, WINDOW);
        EXPECT_NEAR(corr[i], correlation(wx, wy), 1e-14) << i;
        EXPECT_NEAR(beta[i], covariance(wx, wy) / covariance(wx, wx), 1e-14) << i;
    }
}

TEST(RollingPair, GuardsAndConstants) {
    const Series x{1, 2, 3};
    expect_all_nan(rolling_correlation(x, x, 0), 3);
    expect_all_nan(rolling_correlation(x, x, 1), 3);
    expect_all_nan(rolling_beta(x, x, 4), 3);
    EXPECT_TRUE(rolling_correlation(x, Series{1}, 2).empty());
    EXPECT_TRUE(rolling_beta(x, Series{1}, 2).empty());

    // Series that becomes constant: incremental noise must not masquerade as variance
    Series flat = random_series(20, 25);
    flat.insert(flat.end(), 10, 0.3);
    const Series y = random_series(30, 26);
    const auto corr = rolling_correlation(flat, y, 5);
    const auto beta = rolling_beta(y, flat, 5);
    for (size_t i = 24; i < 30; ++i) {
        EXPECT_EQ(corr[i], 0.0);
        EXPECT_EQ(beta[i], 0.0);
    }
}

TEST(RollingPair, CovarianceRecoversFromOverflow) {
    // Sliding from {a, 0, 0, 0, 0} to {0, 0, 0, 0, a} against {-b, ...} to {..., b} changes
    // sxy by 1.6ab, which overflows, although all sums of both windows are representable
    const Series x{1.4e154, 0, 0, 0, 0, 1.4e154, 0};
    const Series y{-1e154, 0, 0, 0, 0, 1e154, 0};
    const auto corr = rolling_correlation(x, y, 5);
    const auto beta = rolling_beta(y, x, 5);
    for (const size_t i : {5U, 6U}) {
        EXPECT_NEAR(corr[i], 1.0, 1e-15) << i;
        EXPECT_NEAR(beta[i], 1.0 / 1.4, 1e-15) << i;
    }
}

TEST(OverflowedVariance, IsUndefinedRatherThanUnrelated) {
    const Series x{1e200, 3e200, 2e200, 5e200};
    const Series y{1, 2, 3, 4};
    EXPECT_TRUE(std::isnan(correlation(x, y)));
    EXPECT_TRUE(std::isnan(correlation(y, x)));
    EXPECT_TRUE(std::isnan(correlation(x, Series(4, 1.0))));
    EXPECT_TRUE(std::isnan(rolling_correlation(x, y, 4)[3]));
    EXPECT_TRUE(std::isnan(rolling_beta(y, x, 4)[3]));
    EXPECT_TRUE(std::isnan(rolling_zscore(x, 4)[3]));
    // Deviations {a, a, -a, -a}: the lag-1 covariance a^2 is finite, the variance is not
    EXPECT_TRUE(std::isnan(calculate_autocorrelation(Series{8e153, 8e153, -8e153, -8e153}, 1)));
    // The slope of an overflowing y on an ordinary x is representable
    EXPECT_NEAR(rolling_beta(x, y, 4)[3] / 1e200, 1.1, 1e-14);
    // ...unless the covariance overflows as well
    EXPECT_TRUE(
        std::isnan(rolling_beta(Series{1e250, -1e250, 2e250}, Series{1e100, -1e100, 2e100}, 3)[2]));
    // Overflowed risk is unknown, not absent or infinitely large
    EXPECT_TRUE(std::isnan(sharpe_ratio(x)));
    EXPECT_TRUE(std::isnan(sortino_ratio(Series{-1e200, -3e200})));
    EXPECT_TRUE(std::isnan(calculate_return_metrics(x).sharpe_ratio));
}

// ============================================================================
// Precision of all rolling functions
// ============================================================================

/// Documented accuracy of the rolling functions: sums and means relative to the sum (mean)
/// of absolute values, everything else relative to its natural scale
constexpr double SUM_TOLERANCE = 1e-9;
constexpr double MOMENT_TOLERANCE = 1e-7;

/// Spearman correlation straight from the definition of fractional ranks
auto reference_ic(span<const double> x, span<const double> y) -> double {
    const auto twice_centered_rank = [](span<const double> data, double value) {
        const auto below = std::ranges::count_if(data, [value](double v) { return v < value; });
        const auto above = std::ranges::count_if(data, [value](double v) { return v > value; });
        return static_cast<double>(below - above);
    };
    double sxx = 0.0;
    double syy = 0.0;
    double sxy = 0.0;
    for (size_t i = 0; i < x.size(); ++i) {
        const double rx = twice_centered_rank(x, x[i]);
        const double ry = twice_centered_rank(y, y[i]);
        sxx += rx * rx;
        syy += ry * ry;
        sxy += rx * ry;
    }
    return sxx == 0.0 || syy == 0.0 ? 0.0 : sxy / std::sqrt(sxx * syy);
}

/// Compare every rolling function of x (and y) with direct computations per window
void expect_rolling_matches_reference(const Series& x, const Series& y, size_t window) {
    const auto sum = rolling_sum(x, window);
    const auto mean = rolling_mean(x, window);
    const auto std_dev = rolling_std(x, window);
    const auto zscore = rolling_zscore(x, window);
    const auto rank = rolling_percentile_rank(x, window);
    const auto lo = rolling_min(x, window);
    const auto hi = rolling_max(x, window);
    const auto stats = rolling_stats(x, window);
    const auto corr = rolling_correlation(x, y, window);
    const auto beta = rolling_beta(y, x, window);
    const auto ic = rolling_ic(x, y, window);
    RollingAccumulator acc(window);

    const auto n = static_cast<double>(window);
    const auto is_nan = [](double v) {
        return std::isnan(v);
    };
    const auto is_constant = [](double variance, double level) {
        return variance <= std::max(1e-30, std::pow(4.0 * 0x1p-52 * level, 2));
    };

    for (size_t i = 0; i < x.size(); ++i) {
        acc.push(x[i]);
        if (i + 1 < window) {
            for (const auto* series :
                 {&sum, &mean, &std_dev, &zscore, &rank, &lo, &hi, &stats.mean, &stats.variance,
                  &stats.std_dev, &stats.skewness, &stats.kurtosis, &stats.min, &stats.max, &corr,
                  &beta, &ic}) {
                ASSERT_TRUE(std::isnan((*series)[i])) << i;
            }
            continue;
        }
        const auto wx = window_ending_at(x, i, window);
        const auto wy = window_ending_at(y, i, window);
        const bool nan_x = std::ranges::any_of(wx, is_nan);
        const bool nan_y = std::ranges::any_of(wy, is_nan);

        if (nan_x) {
            for (const double v : {sum[i],
                                   mean[i],
                                   std_dev[i],
                                   zscore[i],
                                   rank[i],
                                   lo[i],
                                   hi[i],
                                   stats.mean[i],
                                   stats.variance[i],
                                   stats.std_dev[i],
                                   stats.skewness[i],
                                   stats.kurtosis[i],
                                   stats.min[i],
                                   stats.max[i],
                                   acc.mean(),
                                   acc.variance(),
                                   acc.std_dev(),
                                   acc.min(),
                                   acc.max(),
                                   corr[i],
                                   beta[i],
                                   ic[i]}) {
                ASSERT_TRUE(std::isnan(v)) << i;
            }
            continue;
        }

        const auto ref = window_reference(wx, wy);
        const double mean_tolerance = SUM_TOLERANCE * ref.magnitude / n;
        ASSERT_NEAR(sum[i], ref.sum, SUM_TOLERANCE * ref.magnitude) << i;
        ASSERT_NEAR(mean[i], ref.mean, mean_tolerance) << i;
        ASSERT_NEAR(stats.mean[i], ref.mean, mean_tolerance) << i;
        ASSERT_NEAR(acc.mean(), ref.mean, mean_tolerance) << i;
        for (const double v : {lo[i], stats.min[i], acc.min()}) {
            ASSERT_EQ(v, std::ranges::min(wx)) << i;
        }
        for (const double v : {hi[i], stats.max[i], acc.max()}) {
            ASSERT_EQ(v, std::ranges::max(wx)) << i;
        }
        if (window < 2) {
            for (const double v : {std_dev[i], zscore[i], rank[i], stats.variance[i],
                                   stats.std_dev[i], acc.variance(), corr[i], beta[i], ic[i]}) {
                ASSERT_TRUE(std::isnan(v)) << i;
            }
            continue;
        }

        const auto below = std::ranges::count_if(wx, [&wx](double v) { return v < wx.back(); });
        ASSERT_NEAR(rank[i], 100.0 * static_cast<double>(below) / (n - 1.0), 1e-12) << i;

        const double variance = ref.sxx / (n - 1.0);
        const bool constant_x = is_constant(variance, ref.mean);
        if (constant_x) {
            for (const double v : {std_dev[i], stats.std_dev[i], acc.std_dev(), zscore[i]}) {
                ASSERT_EQ(v, 0.0) << i;
            }
            ASSERT_TRUE(std::isnan(stats.skewness[i]) && std::isnan(stats.kurtosis[i])) << i;
        } else {
            const double sd = std::sqrt(variance);
            for (const double v : {std_dev[i], stats.std_dev[i], acc.std_dev()}) {
                ASSERT_NEAR(v, sd, MOMENT_TOLERANCE * sd) << i;
            }
            for (const double v : {stats.variance[i], acc.variance()}) {
                ASSERT_NEAR(v, variance, MOMENT_TOLERANCE * variance) << i;
            }
            const double z = ref.last_deviation / sd;
            ASSERT_NEAR(zscore[i], z, MOMENT_TOLERANCE * std::max(1.0, std::abs(z))) << i;
            if (window >= 4) {
                const double skewness = n * ref.m3 / ((n - 1.0) * (n - 2.0) * sd * variance);
                const double kurtosis =
                    n * (n + 1.0) * ref.m4 /
                        ((n - 1.0) * (n - 2.0) * (n - 3.0) * variance * variance) -
                    3.0 * (n - 1.0) * (n - 1.0) / ((n - 2.0) * (n - 3.0));
                ASSERT_NEAR(stats.skewness[i], skewness,
                            MOMENT_TOLERANCE * std::max(1.0, std::abs(skewness)))
                    << i;
                ASSERT_NEAR(stats.kurtosis[i], kurtosis,
                            MOMENT_TOLERANCE * std::max(1.0, std::abs(kurtosis)))
                    << i;
            }
        }

        if (nan_y) {
            ASSERT_TRUE(std::isnan(corr[i]) && std::isnan(beta[i]) && std::isnan(ic[i])) << i;
            continue;
        }
        const bool constant_y = is_constant(ref.syy / (n - 1.0), *std::ranges::max_element(wy));
        const double expected_corr =
            constant_x || constant_y ? 0.0 : ref.sxy / (std::sqrt(ref.sxx) * std::sqrt(ref.syy));
        ASSERT_NEAR(corr[i], expected_corr, MOMENT_TOLERANCE) << i;
        if (constant_x) {
            ASSERT_EQ(beta[i], 0.0) << i;
        } else {
            ASSERT_NEAR(beta[i], ref.sxy / ref.sxx, MOMENT_TOLERANCE * std::sqrt(ref.syy / ref.sxx))
                << i;
        }
        if (i % 16 == 0) { // Quadratic in the window
            ASSERT_NEAR(ic[i], reference_ic(wx, wy), 1e-12) << i;
        }
    }
}

TEST(RollingPrecision, QuietPeriodAfterTrend) {
    // The trend moves the window far from the anchor its deviations are stored against.
    // The variance of the quiet period is small enough to expose the rounding errors of
    // those deviations, but not small enough to look like a loss of significance.
    Series x;
    Series y;
    for (int i = 0; i <= 1000; ++i) {
        x.push_back(0.37 * i);
        y.push_back(5.0 - 0.53 * i);
    }
    const double last_x = x.back();
    const double last_y = y.back();
    for (int i = 0; i < 40; ++i) {
        x.push_back(last_x + (i % 2 == 0 ? 0.006 : 0.0));
        y.push_back(last_y + (i % 3 == 0 ? 0.009 : 0.0));
    }
    for (const size_t window : {2U, 5U, 20U}) {
        SCOPED_TRACE(window);
        expect_rolling_matches_reference(x, y, window);
        expect_rolling_matches_reference(y, x, window);
    }
}

TEST(RollingPrecision, RoundingErrorsDoNotAccumulateOnLongPeriodicSeries) {
    // The same rounding errors recur in every period, so they add up instead of averaging
    // out. The first value keeps the anchor away from the mean without counting as drift.
    constexpr size_t N = 100000;
    constexpr size_t WINDOW = 3;
    for (uint64_t seed = 0; seed < 12; ++seed) {
        const Series pattern_x = random_series(6, 100 + seed);
        const Series pattern_y = random_series(6, 200 + seed);
        Series x(N);
        Series y(N);
        for (size_t i = 0; i < N; ++i) {
            x[i] = pattern_x[i % 6];
            y[i] = pattern_y[i % 6];
        }
        x[0] = 40.0;
        y[0] = -40.0;
        const auto ref = window_reference(window_ending_at(x, N - 1, WINDOW),
                                          window_ending_at(y, N - 1, WINDOW));
        const double std_dev = std::sqrt(ref.sxx / 2.0);
        EXPECT_NEAR(rolling_std(x, WINDOW).back(), std_dev, 1e-10 * std_dev) << seed;
        EXPECT_NEAR(rolling_correlation(x, y, WINDOW).back(),
                    ref.sxy / std::sqrt(ref.sxx * ref.syy), 1e-10)
            << seed;
    }
}

/// Appends random segments until the series has n values. Every kind of series is meant
/// to provoke a different loss of precision in incrementally updated moments.
auto random_segments(const string& kind, size_t n, std::mt19937_64& rng) -> Series {
    const auto uniform = [&rng](double lo, double hi) {
        return std::uniform_real_distribution<double>{lo, hi}(rng);
    };
    const auto log_uniform = [&uniform](double lo, double hi) {
        return std::pow(10.0, uniform(lo, hi));
    };
    std::normal_distribution<double> normal;

    Series x;
    double level = uniform(-100.0, 100.0);
    while (x.size() < n) {
        const double step = std::copysign(log_uniform(-3.0, 1.0), uniform(-1.0, 1.0));
        const auto length = static_cast<size_t>(uniform(20.0, 700.0));
        if (kind == "trend then quiet") {
            const bool there_and_back = uniform(0.0, 1.0) < 0.5; // Ends close to its anchor
            for (size_t i = 0; i < length; ++i) {
                x.push_back(level += there_and_back && 2 * i > length ? -step : step);
            }
            const double noise = step * log_uniform(-2.5, 0.5);
            for (size_t i = 0; i < 110; ++i) {
                x.push_back(level + noise * normal(rng));
            }
        } else if (kind == "staircase") {
            const double height = log_uniform(-1.0, 5.0);
            const auto width = static_cast<size_t>(uniform(1.0, 40.0));
            for (size_t i = 0; i < length; ++i) {
                level += i % width == 0 ? height : 0.0;
                x.push_back(level + 0.1 * static_cast<double>(i % width));
            }
        } else if (kind == "spike") {
            for (size_t i = 0; i < length / 4; ++i) {
                x.push_back(level + step * normal(rng));
            }
            x.push_back(std::copysign(log_uniform(1.0, 12.0), uniform(-1.0, 1.0)));
        } else if (kind == "constant") {
            for (size_t i = 0; i < length / 4; ++i) {
                x.push_back(level + step * normal(rng));
            }
            x.insert(x.end(), 110, level);
        } else if (kind == "nan") {
            for (size_t i = 0; i < length / 2; ++i) {
                x.push_back(level += step * normal(rng));
            }
            x.push_back(NAN_VALUE);
        } else { // High level, low variance
            x.push_back(1e8 + 0.01 * normal(rng));
        }
    }
    x.resize(n);
    return x;
}

TEST(RollingPrecision, RandomSeriesMatchDirectComputation) {
    std::mt19937_64 rng{49};
    for (const char* kind :
         {"trend then quiet", "staircase", "spike", "constant", "nan", "high level"}) {
        SCOPED_TRACE(kind);
        for (int round = 0; round < 3; ++round) {
            SCOPED_TRACE(round);
            const Series x = random_segments(kind, 1500, rng);
            const Series y = random_segments(kind, 1500, rng);
            for (const size_t window : {1U, 2U, 5U, 20U, 100U}) {
                SCOPED_TRACE(window);
                expect_rolling_matches_reference(x, y, window);
            }
        }
    }
}

// ============================================================================
// Signals
// ============================================================================

TEST(Ranks, TiesShareAverageRankAndNanIsSafe) {
    EXPECT_EQ(detail::calculate_ranks(Series{10, 20, 10, 5}), (Series{2.5, 4, 2.5, 1}));
    EXPECT_EQ(detail::calculate_ranks(Series{7, 7, 7}), (Series{2, 2, 2}));
    EXPECT_EQ(detail::calculate_ranks(Series{INF, -INF, 0}), (Series{3, 1, 2}));
    EXPECT_TRUE(detail::calculate_ranks(Series{}).empty());
    expect_all_nan(detail::calculate_ranks(Series{1, NAN_VALUE, 0}), 3);
}

TEST(InformationCoefficient, HandlesTies) {
    const Series returns{1, 2, 3, 4, 5};
    EXPECT_EQ(calculate_ic(Series(5, 0.0), returns), 0.0);
    EXPECT_EQ(calculate_ic(returns, Series(5, 0.0)), 0.0);
    // Ranks {1.5, 1.5, 3.5, 3.5, 5} vs {1..5}: sxy = 9, sxx = 9, syy = 10
    EXPECT_NEAR(calculate_ic(Series{1, 1, 2, 2, 3}, returns), 9.0 / std::sqrt(90.0), 1e-15);
}

TEST(InformationCoefficient, MonotoneAndNan) {
    const Series x{1, 2, 3, 4, 5};
    EXPECT_DOUBLE_EQ(calculate_ic(x, Series{1, 8, 27, 64, 125}), 1.0);
    EXPECT_DOUBLE_EQ(calculate_ic(x, Series{5, 4, 3, 2, 1}), -1.0);
    EXPECT_TRUE(std::isnan(calculate_ic(x, Series{1, NAN_VALUE, 3, 4, 5})));

    // Many NaNs: a comparator that is not a strict weak ordering could run out of bounds
    Series holes = random_series(1000, 30);
    for (size_t i = 0; i < holes.size(); i += 3) {
        holes[i] = NAN_VALUE;
    }
    EXPECT_TRUE(std::isnan(calculate_ic(holes, random_series(1000, 31))));
}

TEST(AnalyzeSignal, InformationRatioIsSignedTStatistic) {
    // Ranks of returns {2, 1, 5, 4, 3} vs {1..5}: sum d^2 = 10, IC = 0.5
    const Series signal{1, 2, 3, 4, 5};
    const Series returns{0.02, 0.01, 0.05, 0.04, 0.03};
    Series opposite = returns;
    for (double& r : opposite) {
        r = -r;
    }
    const auto up = analyze_signal(signal, returns);
    const auto down = analyze_signal(signal, opposite);
    EXPECT_NEAR(up.information_coef, 0.5, 1e-14);
    EXPECT_NEAR(up.information_ratio, 0.5 * std::sqrt(3.0 / 0.75), 1e-13);
    EXPECT_NEAR(down.information_coef, -0.5, 1e-14);
    EXPECT_NEAR(down.information_ratio, -up.information_ratio, 1e-13);
    EXPECT_EQ(up.hit_rate, 1.0);
    EXPECT_EQ(down.hit_rate, 0.0);

    EXPECT_EQ(analyze_signal(Series(5, 1.0), returns).information_ratio, 0.0);
    EXPECT_TRUE(std::isnan(analyze_signal(Series{1, 2}, Series{1, 2}).information_ratio));
    EXPECT_TRUE(
        std::isnan(analyze_signal(signal, Series{1, NAN_VALUE, 3, 4, 5}).information_ratio));
}

TEST(AnalyzeSignal, NanPropagates) {
    const Series good{1, -2, 3, -4};
    const Series bad{1, NAN_VALUE, 3, -4};
    const auto bad_signal = analyze_signal(bad, good);
    EXPECT_TRUE(std::isnan(bad_signal.hit_rate));
    EXPECT_TRUE(std::isnan(bad_signal.avg_signal_strength));
    EXPECT_TRUE(std::isnan(bad_signal.information_coef));
    EXPECT_TRUE(std::isnan(bad_signal.signal_autocorr));

    // Statistics of the signal alone are unaffected by the returns
    const auto bad_return = analyze_signal(good, bad);
    EXPECT_TRUE(std::isnan(bad_return.hit_rate));
    EXPECT_EQ(bad_return.avg_signal_strength, 2.5);
    EXPECT_TRUE(std::isfinite(bad_return.signal_autocorr));
    EXPECT_EQ(bad_return.observations, 4U);

    // Without any prediction there would otherwise be nothing to propagate
    EXPECT_TRUE(std::isnan(analyze_signal(Series{NAN_VALUE, 0}, Series{1, 1}).hit_rate));
}

TEST(RollingIc, MatchesBatchAndGuardsWindow) {
    Series signals = random_series(200, 32);
    for (double& v : signals) {
        v = std::round(2.0 * v); // Ties
    }
    Series returns = random_series(200, 33);
    returns[100] = NAN_VALUE;
    constexpr size_t WINDOW = 15;
    const auto ic = rolling_ic(signals, returns, WINDOW);
    ASSERT_EQ(ic.size(), 200U);
    for (size_t i = 0; i < ic.size(); ++i) {
        if (i + 1 < WINDOW || (i >= 100 && i < 100 + WINDOW)) {
            EXPECT_TRUE(std::isnan(ic[i])) << i;
        } else {
            EXPECT_EQ(ic[i], calculate_ic(window_ending_at(signals, i, WINDOW),
                                          window_ending_at(returns, i, WINDOW)));
        }
    }
    expect_all_nan(rolling_ic(signals, returns, 0), 200);
    expect_all_nan(rolling_ic(signals, returns, 1), 200);
    expect_all_nan(rolling_ic(signals, returns, 201), 200);
    EXPECT_TRUE(rolling_ic(signals, Series{1}, 2).empty());
}

TEST(SignalDecayTest, OnlyMatchedHorizonsAreReported) {
    const Series signal{1, 2, 3};
    const vector<Series> returns{{1, 2, 3}, {3, 2, 1}};
    const vector<int> horizons{1, 5, 10, 21};
    const auto decay = analyze_signal_decay(signal, returns, horizons);
    EXPECT_EQ(decay.horizons, (vector<int>{1, 5}));
    ASSERT_EQ(decay.ic_by_horizon.size(), 2U);
    EXPECT_DOUBLE_EQ(decay.ic_by_horizon[0], 1.0);
    EXPECT_DOUBLE_EQ(decay.ic_by_horizon[1], -1.0);
    EXPECT_EQ(decay.cumulative_return, (Series{14, 10}));

    const auto fewer = analyze_signal_decay(signal, returns, vector<int>{1});
    EXPECT_EQ(fewer.horizons.size(), 1U);
    EXPECT_EQ(fewer.ic_by_horizon.size(), 1U);
    EXPECT_TRUE(analyze_signal_decay(signal, {}, horizons).horizons.empty());
}

TEST(SignalDecayTest, RowsOfDifferentLengthUseTheCommonPrefix) {
    const Series signal{1, 2, 3, 4, 5};
    const vector<Series> returns{{1, 2, 3}, {3, 2, 1, 0, -1, 99}, {2, 7}, {4}, {}};
    const auto decay = analyze_signal_decay(signal, returns, vector<int>{1, 2, 3, 4, 5});
    // A single pair has no rank correlation: undefined rather than "no predictive power"
    expect_series(decay.ic_by_horizon, {1, -1, 1, NAN_VALUE, NAN_VALUE}, 1e-15);
    EXPECT_EQ(decay.cumulative_return, (Series{14, 5, 16, 4, 0}));
    EXPECT_EQ(decay.horizons.size(), 5U);
}

TEST(Autocorrelation, ScaleInvariantAndNanSafe) {
    const Series x{1, 3, 2, 5, 4};
    // Deviations {-2, 0, -1, 2, 1}: lag-1 products sum to 0, lag-2 to 2 + 0 - 1
    EXPECT_NEAR(calculate_autocorrelation(x, 0), 1.0, 1e-15);
    EXPECT_NEAR(calculate_autocorrelation(x, 1), 0.0, 1e-15);
    EXPECT_NEAR(calculate_autocorrelation(x, 2), 0.1, 1e-15);
    Series tiny = x;
    for (double& v : tiny) {
        v *= 1e-8;
    }
    EXPECT_NEAR(calculate_autocorrelation(tiny, 2), 0.1, 1e-14);
    EXPECT_EQ(calculate_autocorrelation(Series(10, 0.1), 1), 0.0);
    EXPECT_TRUE(std::isnan(calculate_autocorrelation(x, 5)));
    EXPECT_TRUE(std::isnan(calculate_autocorrelation(Series{1, NAN_VALUE, 2}, 1)));
}

TEST(Pacf, KnownValuesAndLagsBeyondData) {
    const Series x{1, 3, 2, 5, 4};
    // acf = {1, 0, 0.1, ...} => pacf[1] = 0, pacf[2] = (0.1 - 0) / (1 - 0)
    const auto pacf = calculate_pacf(x, 8);
    ASSERT_EQ(pacf.size(), 9U);
    EXPECT_EQ(pacf[0], 1.0);
    EXPECT_NEAR(pacf[1], 0.0, 1e-15);
    EXPECT_NEAR(pacf[2], 0.1, 1e-15);
    for (size_t k = 0; k < x.size(); ++k) {
        EXPECT_TRUE(std::isfinite(pacf[k])) << k;
    }
    for (size_t k = x.size(); k < pacf.size(); ++k) {
        EXPECT_TRUE(std::isnan(pacf[k])) << k;
    }
    expect_series(calculate_pacf(x, 2), {pacf[0], pacf[1], pacf[2]});
    expect_all_nan(calculate_pacf(Series{}, 2), 3);
}

TEST(Pacf, NonFiniteDataAndOversizedLag) {
    for (const double bad : {NAN_VALUE, INF}) {
        expect_all_nan(calculate_pacf(Series{1, bad, 3, 2, 5}, 6), 7);
        expect_all_nan(calculate_pacf(Series{bad}, 1), 2);
    }
    expect_series(calculate_pacf(Series(5, 0.1), 2), {1, 0, 0});
    // max_lag + 1 values cannot be represented
    EXPECT_TRUE(calculate_pacf(Series{1, 3, 2}, std::numeric_limits<size_t>::max()).empty());
}

TEST(Pacf, Ar1CutsOffAfterFirstLag) {
    const Series noise = random_series(20000, 34);
    Series x(noise.size());
    x[0] = noise[0];
    for (size_t i = 1; i < x.size(); ++i) {
        x[i] = 0.7 * x[i - 1] + noise[i];
    }
    const auto pacf = calculate_pacf(x, 4);
    EXPECT_NEAR(pacf[1], 0.7, 0.03);
    for (size_t k = 2; k <= 4; ++k) {
        EXPECT_NEAR(pacf[k], 0.0, 0.03) << k;
    }
}

TEST(Stationarity, AlternatingSeriesIsStationary) {
    for (const double scale : {1.0, 1e-9, 0.3}) {
        Series x(40);
        for (size_t i = 0; i < x.size(); ++i) {
            x[i] = i % 2 == 0 ? scale : -scale;
        }
        const auto result = test_stationarity(x);
        EXPECT_TRUE(result.is_stationary) << scale;
        EXPECT_EQ(result.adf_statistic, -INF) << scale;
    }
}

TEST(Stationarity, DegenerateSeriesAreHandled) {
    const auto constant = test_stationarity(Series(30, 0.1));
    EXPECT_FALSE(constant.is_stationary);
    EXPECT_EQ(constant.adf_statistic, 0.0);

    // Constant apart from the last value: lagged levels still have no variance
    Series step(30, 0.1);
    step.back() = 5.0;
    EXPECT_EQ(test_stationarity(step).adf_statistic, 0.0);

    Series trend(100);
    for (size_t i = 0; i < trend.size(); ++i) {
        trend[i] = 0.1 * static_cast<double>(i); // Differences carry rounding noise
    }
    const auto linear = test_stationarity(trend);
    EXPECT_FALSE(linear.is_stationary);
    EXPECT_EQ(linear.adf_statistic, 0.0);

    Series explosive(30, 1.0);
    for (size_t i = 1; i < explosive.size(); ++i) {
        explosive[i] = 2.0 * explosive[i - 1];
    }
    EXPECT_FALSE(test_stationarity(explosive).is_stationary);
    EXPECT_EQ(test_stationarity(explosive).adf_statistic, INF);

    Series with_nan = random_series(30, 35);
    with_nan[7] = NAN_VALUE;
    EXPECT_FALSE(test_stationarity(with_nan).is_stationary);
    EXPECT_TRUE(std::isnan(test_stationarity(with_nan).adf_statistic));

    EXPECT_FALSE(test_stationarity(Series(19, 1.0)).is_stationary);
}

TEST(Stationarity, WhiteNoiseVersusRandomWalkAtAnyScale) {
    const Series noise = random_series(500, 36);
    for (const double scale : {1.0, 1e-8}) {
        Series white(noise.size());
        Series walk(noise.size());
        double level = 0.0;
        for (size_t i = 0; i < noise.size(); ++i) {
            white[i] = scale * noise[i];
            level += noise[i];
            walk[i] = scale * (level + 0.2 * static_cast<double>(i));
        }
        const auto stationary = test_stationarity(white);
        EXPECT_TRUE(stationary.is_stationary);
        EXPECT_NEAR(stationary.adf_statistic, -std::sqrt(500.0), 3.0);
        EXPECT_FALSE(test_stationarity(walk).is_stationary);
    }
}

// ============================================================================
// Returns
// ============================================================================

TEST(ReturnMetricsTest, AgreesWithStandaloneFunctions) {
    const Series returns = random_series(250, 40, 0.0005, 0.01);
    for (const double rf : {0.0, 0.0002, -0.0001}) {
        for (const double ppy : {252.0, 12.0}) {
            const auto m = calculate_return_metrics(returns, rf, ppy);
            EXPECT_DOUBLE_EQ(m.sharpe_ratio, sharpe_ratio(returns, rf, ppy));
            EXPECT_DOUBLE_EQ(m.sortino_ratio, sortino_ratio(returns, rf, ppy));
            EXPECT_DOUBLE_EQ(m.calmar_ratio, calmar_ratio(returns, ppy));
            EXPECT_DOUBLE_EQ(m.volatility, annualized_volatility(returns, ppy));
            EXPECT_DOUBLE_EQ(m.max_drawdown, max_drawdown(returns));
        }
    }
}

TEST(ReturnMetricsTest, DownsideUsesRiskFreeRate) {
    const Series returns{0.01, 0.03, 0.02, 0.04};
    // Shortfalls below 0.02: {0.01}; mean excess = 0.005
    const auto m = calculate_return_metrics(returns, 0.02, 4.0);
    EXPECT_NEAR(m.downside_vol, 0.005 * 2.0, 1e-15);
    EXPECT_NEAR(m.sortino_ratio, 0.005 / 0.005 * 2.0, 1e-12);
    // Nothing below 0: no downside risk
    EXPECT_EQ(calculate_return_metrics(returns, 0.0, 4.0).downside_vol, 0.0);
    EXPECT_EQ(calculate_return_metrics(returns, 0.0, 4.0).sortino_ratio, 0.0);
}

TEST(SortinoRatio, SingleDownsideObservationCounts) {
    const Series returns{0.02, -0.01, 0.03, 0.04};
    // downside = sqrt(0.01^2 / 4) = 0.005, mean = 0.02
    EXPECT_NEAR(sortino_ratio(returns, 0.0, 1.0), 4.0, 1e-12);
    EXPECT_EQ(sortino_ratio(Series{0.01, 0.02}, 0.0, 1.0), 0.0);
}

TEST(ReturnMetricsTest, TotalLossClampsCagr) {
    for (const Series& returns : {Series{0.1, -1.0, 0.2}, Series{0.1, -1.5, 0.2}}) {
        const auto m = calculate_return_metrics(returns);
        EXPECT_LE(m.total_return, -1.0);
        EXPECT_EQ(m.annualized_return, -1.0);
        EXPECT_TRUE(std::isfinite(m.calmar_ratio));
        EXPECT_DOUBLE_EQ(m.calmar_ratio, -1.0 / m.max_drawdown);
        EXPECT_DOUBLE_EQ(calmar_ratio(returns), m.calmar_ratio);
    }
}

TEST(ReturnMetricsTest, NothingCompoundsAfterATotalLoss) {
    // Two losses beyond -100% must not multiply to a recovery
    const Series returns{-1.5, -3.0};
    const auto m = calculate_return_metrics(returns);
    EXPECT_EQ(m.total_return, -1.5);
    EXPECT_EQ(m.annualized_return, -1.0);
    EXPECT_EQ(m.max_drawdown, 1.5);
    EXPECT_DOUBLE_EQ(m.calmar_ratio, -1.0 / 1.5);
    EXPECT_DOUBLE_EQ(calmar_ratio(returns), m.calmar_ratio);
    EXPECT_EQ(max_drawdown(Series{-1.5, 3.0}), 1.5);
    EXPECT_EQ(calculate_return_metrics(Series{-1.0, 0.5}).total_return, -1.0);

    // Undefined returns still are
    for (const double bad : {NAN_VALUE, INF}) {
        EXPECT_TRUE(std::isnan(calculate_return_metrics(Series{-1.5, bad}).total_return)) << bad;
        EXPECT_TRUE(std::isnan(calmar_ratio(Series{-1.5, bad, 0.1}))) << bad;
        EXPECT_TRUE(std::isnan(max_drawdown(Series{-1.5, bad, 0.1}))) << bad;
    }
}

TEST(ReturnMetricsTest, CagrKnownValue) {
    // 10% over half a year
    const auto m = calculate_return_metrics(Series{0.1, 0.0}, 0.0, 4.0);
    EXPECT_NEAR(m.annualized_return, 0.21, 1e-14);
}

TEST(ReturnMetricsTest, InvalidFrequencyYieldsZeroAnnualizedFields) {
    const Series returns{0.02, -0.01, 0.03, -0.02};
    const auto valid = calculate_return_metrics(returns);
    for (const double ppy : {0.0, -252.0, NAN_VALUE, INF}) {
        const auto m = calculate_return_metrics(returns, 0.0, ppy);
        EXPECT_EQ(m.annualized_return, 0.0);
        EXPECT_EQ(m.volatility, 0.0);
        EXPECT_EQ(m.downside_vol, 0.0);
        EXPECT_EQ(m.sharpe_ratio, 0.0);
        EXPECT_EQ(m.sortino_ratio, 0.0);
        EXPECT_EQ(m.calmar_ratio, 0.0);
        // Fields that do not depend on the frequency survive
        EXPECT_EQ(m.total_return, valid.total_return);
        EXPECT_EQ(m.max_drawdown, valid.max_drawdown);
        EXPECT_EQ(m.skewness, valid.skewness);

        EXPECT_EQ(sharpe_ratio(returns, 0.0, ppy), 0.0);
        EXPECT_EQ(sortino_ratio(returns, 0.0, ppy), 0.0);
        EXPECT_EQ(calmar_ratio(returns, ppy), 0.0);
        EXPECT_EQ(annualized_volatility(returns, ppy), 0.0);
    }
}

TEST(ReturnMetricsTest, SampleSkewnessAndKurtosis) {
    const Series returns = random_series(50, 41, 0.001, 0.01);
    const auto m = calculate_return_metrics(returns);
    const auto ref = batch_stats(returns);
    EXPECT_NEAR(m.skewness, ref.skewness, 1e-11);
    EXPECT_NEAR(m.kurtosis, ref.kurtosis, 1e-11);

    // Below the minimum sample sizes the estimators are undefined
    const auto two = calculate_return_metrics(Series{0.01, 0.03});
    EXPECT_EQ(two.skewness, 0.0);
    EXPECT_EQ(two.kurtosis, 0.0);
    const auto three = calculate_return_metrics(Series{0.01, 0.02, 0.06});
    EXPECT_NEAR(three.skewness, batch_stats(Series{0.01, 0.02, 0.06}).skewness, 1e-12);
    EXPECT_EQ(three.kurtosis, 0.0);
}

TEST(ReturnMetricsTest, NanPropagatesToEveryStatistic) {
    // Neither valid return is below target, so downside must notice the NaN itself
    const Series returns{0.01, NAN_VALUE, 0.02, 0.03, 0.05};
    const auto m = calculate_return_metrics(returns);
    for (const double value :
         {m.total_return, m.annualized_return, m.sharpe_ratio, m.sortino_ratio, m.calmar_ratio,
          m.volatility, m.downside_vol, m.max_drawdown, m.skewness, m.kurtosis,
          sharpe_ratio(returns), sortino_ratio(returns), calmar_ratio(returns),
          max_drawdown(returns), annualized_volatility(returns)}) {
        EXPECT_TRUE(std::isnan(value)) << value;
    }
    EXPECT_EQ(m.observations, 5U);
}

TEST(ReturnMetricsTest, NanPropagatesToShapeOfShortSeries) {
    for (const Series& returns : {Series{0.01, NAN_VALUE}, Series{NAN_VALUE, 0.01, 0.02}}) {
        const auto m = calculate_return_metrics(returns);
        EXPECT_TRUE(std::isnan(m.skewness)) << returns.size();
        EXPECT_TRUE(std::isnan(m.kurtosis)) << returns.size();
    }
}

TEST(MaxDrawdown, UndefinedForNonFiniteWealth) {
    EXPECT_TRUE(std::isnan(max_drawdown(Series{0.1, INF, 0.1})));
    EXPECT_TRUE(std::isnan(max_drawdown(Series{0.1, -INF})));
    EXPECT_TRUE(std::isnan(max_drawdown(Series{1e200, 1e200, -0.5}))); // Overflows
    EXPECT_TRUE(std::isnan(calmar_ratio(Series{0.1, INF, 0.1})));
    EXPECT_NEAR(max_drawdown(Series{0.1, -0.2, 0.1}), 0.2, 1e-15);
}

TEST(ReturnMetricsTest, DegenerateSeriesAreZero) {
    const auto constant = calculate_return_metrics(Series(10, 0.001));
    EXPECT_EQ(constant.volatility, 0.0);
    EXPECT_EQ(constant.sharpe_ratio, 0.0);
    EXPECT_EQ(constant.skewness, 0.0);
    EXPECT_EQ(constant.kurtosis, 0.0);
    EXPECT_GT(constant.annualized_return, 0.0);

    const auto single = calculate_return_metrics(Series{0.1});
    EXPECT_EQ(single.observations, 1U);
    EXPECT_EQ(single.total_return, 0.0);
    EXPECT_EQ(calculate_return_metrics(Series{}).observations, 0U);
}

} // namespace
