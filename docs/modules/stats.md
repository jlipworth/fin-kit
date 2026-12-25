# finkit.stats Module

Statistical functions for time series analysis, covariance estimation, and
signal quality assessment.

## Overview

The `finkit.stats` module provides efficient rolling window calculations,
covariance/correlation matrix estimation, and trading signal analysis tools.
It is organized into four partitions:

- `:rolling` - Rolling window statistics
- `:covariance` - Covariance and correlation matrices
- `:signals` - Signal quality metrics
- `:returns` - Return-based performance metrics

## Rolling Statistics

### RollingAccumulator

Single-pass rolling statistics using Welford's algorithm:

```cpp
class RollingAccumulator {
    explicit RollingAccumulator(size_t window_size);
    void push(double x);
    auto mean() const -> double;
    auto variance() const -> double;
    auto std_dev() const -> double;
    auto min() const -> double;
    auto max() const -> double;
};
```

### Rolling Functions

All functions return vectors NaN-padded at the start until window is filled.
Non-finite inputs only affect the windows that contain them (`ewma` and `ewma_std`
have infinite memory, so there a NaN persists). `rolling_percentile_rank` is NaN for
every window containing NaN or an infinity.

```cpp
auto rolling_stats(span<const double> data, size_t window) -> RollingStats;
auto rolling_mean(span<const double> data, size_t window) -> vector<double>;
auto rolling_std(span<const double> data, size_t window) -> vector<double>;
auto rolling_sum(span<const double> data, size_t window) -> vector<double>;
auto rolling_min(span<const double> data, size_t window) -> vector<double>;
auto rolling_max(span<const double> data, size_t window) -> vector<double>;
auto rolling_zscore(span<const double> data, size_t window) -> vector<double>;
auto rolling_percentile_rank(span<const double> data, size_t window) -> vector<double>;
auto ewma(span<const double> data, double span_param) -> vector<double>;
auto ewma_std(span<const double> data, double span_param) -> vector<double>;
```

## Covariance and Correlation

### Matrix Types

```cpp
struct CovarianceMatrix {
    vector<vector<double>> matrix;
    vector<string> symbols;
    auto variance(size_t i) const -> double;
    auto std_dev(size_t i) const -> double;
};

struct CorrelationMatrix { /* similar */ };
```

### Functions

```cpp
auto covariance(span<const double> x, span<const double> y) -> double;
auto correlation(span<const double> x, span<const double> y) -> double;
auto calculate_covariance_matrix(const vector<vector<double>>& returns,
                                  const vector<string>& symbols) -> CovarianceMatrix;
auto calculate_ewma_covariance(const vector<vector<double>>& returns,
                                const vector<string>& symbols,
                                double halflife) -> CovarianceMatrix;
auto to_correlation_matrix(const CovarianceMatrix& cov) -> CorrelationMatrix;
auto shrink_covariance(const CovarianceMatrix& sample_cov,
                       double shrinkage_intensity) -> CovarianceMatrix;
auto rolling_correlation(span<const double> x, span<const double> y,
                         size_t window) -> vector<double>;
auto rolling_beta(span<const double> y, span<const double> x,
                  size_t window) -> vector<double>;
```

`to_correlation_matrix` returns 0 between an asset without variance and any other,
and NaN for every entry involving a non-finite variance or covariance.

## Signal Analysis

### SignalMetrics

```cpp
struct SignalMetrics {
    double hit_rate;            // Fraction of correct direction predictions
    double information_coef;    // IC: rank correlation with returns
    double information_ratio;   // IC / std error of IC (signed t-stat; NaN if n < 3)
    double avg_signal_strength; // Mean absolute value of the non-zero signals
    double signal_autocorr;     // First-order autocorrelation
    size_t observations;        // Length of the series
    size_t correct_predictions; // Predictions whose sign matched the return
    size_t total_predictions;   // Non-zero signals
};
```

`information_ratio` is the t-statistic `IC * sqrt((n - 2) / (1 - IC^2))`. It keeps
the sign of the IC and is infinite for a perfect rank correlation. NaN in either
series makes `hit_rate`, `information_coef` and `information_ratio` NaN; NaN in the
signals does the same to `avg_signal_strength` and `signal_autocorr`.

### Functions

```cpp
auto calculate_ic(span<const double> signals, span<const double> returns) -> double;
auto calculate_autocorrelation(span<const double> data, size_t lag) -> double;
auto analyze_signal(span<const double> signals, span<const double> returns) -> SignalMetrics;
auto rolling_ic(span<const double> signals, span<const double> returns,
                size_t window) -> vector<double>;
auto analyze_signal_decay(span<const double> signals,
                          const vector<vector<double>>& returns_matrix,
                          span<const int> horizons) -> SignalDecay;
auto calculate_pacf(span<const double> data, size_t max_lag) -> vector<double>;
auto test_stationarity(span<const double> data) -> StationarityResult;
```

`calculate_pacf` returns `max_lag + 1` values, all NaN if the data contains a
non-finite value.

## Return Metrics

### ReturnMetrics

```cpp
struct ReturnMetrics {
    double total_return;        // Cumulative return
    double annualized_return;   // CAGR
    double sharpe_ratio;        // Risk-adjusted return (vs risk-free)
    double sortino_ratio;       // Downside risk-adjusted return
    double calmar_ratio;        // Return / max drawdown
    double volatility;          // Annualized std dev
    double downside_vol;        // Annualized downside std dev
    double max_drawdown;        // Maximum peak-to-trough decline
    double skewness;            // Return distribution skewness
    double kurtosis;            // Return distribution kurtosis (excess)
    size_t observations;
};
```

### Functions

```cpp
auto sharpe_ratio(span<const double> returns,
                  double risk_free_rate = 0.0,
                  double periods_per_year = 252.0) -> double;

auto sortino_ratio(span<const double> returns,
                   double target_return = 0.0,
                   double periods_per_year = 252.0) -> double;

auto calmar_ratio(span<const double> returns,
                  double periods_per_year = 252.0) -> double;

auto max_drawdown(span<const double> returns) -> double;

auto annualized_volatility(span<const double> returns,
                           double periods_per_year = 252.0) -> double;

auto calculate_return_metrics(span<const double> returns,
                              double risk_free_rate = 0.0,
                              double periods_per_year = 252.0) -> ReturnMetrics;
```

NaN in the returns (at least 2 observations) makes every statistic NaN.
`max_drawdown` is also NaN if an infinite return or overflow makes wealth non-finite.

## Usage

```cpp
import finkit.stats;

using namespace finkit::stats;

// Rolling statistics
vector<double> prices = { /* ... */ };
auto stats = rolling_stats(prices, 20);
auto zscore = rolling_zscore(prices, 20);

// Covariance matrix
vector<vector<double>> returns = { /* asset returns */ };
vector<string> symbols = {"SPY", "TLT", "GLD"};
auto cov = calculate_covariance_matrix(returns, symbols);
auto corr = to_correlation_matrix(cov);

// Signal analysis
vector<double> signal = { /* ... */ };
vector<double> fwd_returns = { /* ... */ };
auto metrics = analyze_signal(signal, fwd_returns);

// Return metrics
vector<double> daily_returns = { /* ... */ };
auto perf = calculate_return_metrics(daily_returns);
std::cout << "Sharpe: " << perf.sharpe_ratio << "\n";
std::cout << "Max DD: " << perf.max_drawdown * 100 << "%\n";
```

## Related

- [basis.md](basis.md) - Uses statistics for basis analysis
- [architecture.md](../architecture.md) - Module dependencies
