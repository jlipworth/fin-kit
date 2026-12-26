/// @file property_test.cpp
/// @brief Seeded property / invariant tests for the backtest framework.
///
/// Every test drives a std::mt19937 seeded with a FIXED base seed and derives a
/// distinct per-iteration seed (base + iteration). No wall-clock or true
/// randomness is used, so a failure is exactly reproducible: the diagnostic
/// prints the seed and iteration, and re-running seeds the same sequence.
///
/// On an invariant violation the test emits the seed, the iteration, and the
/// minimal state needed to reproduce and understand the breach, then fails.

#include "../test_helpers.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <optional>
#include <ql/quantlib.hpp>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

import finkit.backtest;
import finkit.trading;
import finkit.risk;
import finkit.types;

namespace {

using namespace finkit::backtest;
using namespace finkit::trading;
using namespace finkit::risk;
using finkit::types::Currency;
namespace ql = QuantLib;

// ============================================================================
// Shared helpers
// ============================================================================

/// Round to cents so fills use exact 2-decimal prices/commissions; this keeps
/// float accumulation well under the 1e-6 tolerance across a bounded sequence.
auto round2(double x) -> double {
    return std::round(x * 100.0) / 100.0;
}

/// Fixed base timestamp.
auto base_ts() -> Timestamp {
    return finkit::test::make_timestamp(2024, 1, 2);
}

/// `base` advanced by whole calendar days (24h steps).
auto ts_plus_days(Timestamp base, int days) -> Timestamp {
    return base + std::chrono::hours(24 * days);
}

auto side_name(OrderSide s) -> const char* {
    return s == OrderSide::Buy ? "BUY" : "SELL";
}

// ============================================================================
// Property 1 — Portfolio invariants under random fill sequences
// ============================================================================
//
// Two invariants are checked after EVERY fill of a randomly generated sequence
// (random symbols, buys/sells including flips and zero-crossings, random
// prices/quantities/commissions, and occasional mark-to-market):
//
//   (I1)  cash + market_value == nav                       (tolerance 1e-6)
//   (I2)  Σ realized_pnl + Σ unrealized_pnl
//                == nav - initial_cash + Σ commissions      (tolerance 1e-6)
//
// where market_value = Σ_pos quantity·market_price and nav = Σ cash + market_value.
//
// --- Derivation of (I2) from the code (Portfolio::apply_fill / ::nav) --------
// Portfolio::apply_fill moves cash by the signed fill value minus commission:
//     buy:  cash -= price·qty + commission
//     sell: cash += price·qty - commission
// so after any number of fills (single currency):
//     cash = initial_cash + Σ_fills(sell:+price·qty, buy:-price·qty) - Σ commission.
//
// The per-symbol realized/quantity/avg_cost bookkeeping in apply_fill maintains
// the invariant (proved by induction over opens, partial closes and
// zero-crossings — and checked numerically before this test was written):
//     Σ_fills(sell:+price·qty, buy:-price·qty)_sym
//         == realized_pnl_sym - quantity_sym·avg_cost_sym.
// Base case (open from flat): a buy of q@p gives cash-flow -p·q and leaves
// realized 0, quantity q, avg p ⇒ -q·p = 0 - q·p. Each subsequent open, close,
// or zero-crossing preserves it (the closed leg contributes (p-avg)·closed to
// both realized and the cash-flow; the crossing leg re-bases avg to p). Summing
// over symbols:
//     Σ cash-flow = Σ realized - Σ quantity·avg_cost.
// Therefore
//     nav = Σ cash + Σ quantity·market_price
//         = initial_cash + Σ cash-flow - Σ commission + Σ quantity·market_price
//         = initial_cash + Σ realized - Σ quantity·avg_cost - Σ commission
//                        + Σ quantity·market_price
//         = initial_cash + Σ realized + Σ quantity·(market_price - avg_cost)
//                        - Σ commission
//         = initial_cash + Σ realized + Σ unrealized_pnl - Σ commission,
// which rearranges to exactly (I2). Note market_price enters nav and the
// unrealized term identically, so (I2) holds for any mark-to-market prices.
// ----------------------------------------------------------------------------

/// Runs one random fill sequence. Returns "" on success, or a diagnostic string
/// (including the offending fill and state) on the first invariant violation.
auto run_portfolio_scenario(uint32_t seed, int n_fills) -> std::string {
    std::mt19937 gen(seed);
    const double initial_cash = 100000.0;

    Portfolio pf(Currency::USD);
    pf.deposit(initial_cash, Currency::USD);
    StaticFXProvider fx; // identity conversion within a single currency

    const std::vector<std::string> syms = {"AAA", "BBB", "CCC"};
    std::uniform_int_distribution<size_t> sym_d(0, syms.size() - 1);
    std::uniform_int_distribution<int> side_d(0, 1);
    std::uniform_int_distribution<int> qty_d(1, 100);
    std::uniform_real_distribution<double> price_d(1.0, 200.0);
    std::uniform_real_distribution<double> comm_d(0.0, 5.0);
    std::uniform_int_distribution<int> mark_d(0, 3); // ~25% of steps also re-mark

    double total_commission = 0.0;
    const Timestamp t0 = base_ts();

    for (int i = 0; i < n_fills; ++i) {
        // Occasionally re-mark a random symbol to a fresh price to decouple
        // market_price from the last fill price (still must satisfy both
        // invariants).
        if (mark_d(gen) == 0) {
            pf.mark_to_market(syms[sym_d(gen)], round2(price_d(gen)), ts_plus_days(t0, i));
        }

        const std::string& sym = syms[sym_d(gen)];
        const OrderSide side = side_d(gen) != 0 ? OrderSide::Sell : OrderSide::Buy;
        const double qty = static_cast<double>(qty_d(gen));
        const double price = round2(price_d(gen));
        const double comm = round2(comm_d(gen));

        Fill fill{.order_id = OrderId{static_cast<uint64_t>(i + 1)},
                  .fill_id = static_cast<uint64_t>(i + 1),
                  .symbol = sym,
                  .side = side,
                  .quantity = qty,
                  .price = price,
                  .commission = comm,
                  .fill_time = ts_plus_days(t0, i),
                  .is_partial = false,
                  .cumulative_filled = qty};
        pf.apply_fill(fill);
        total_commission += comm;

        // Aggregate portfolio state.
        const double cash = pf.cash(Currency::USD);
        double market_value = 0.0;
        double realized = 0.0;
        double unrealized = 0.0;
        for (const auto& [s, p] : pf.positions()) {
            market_value += p.quantity * p.market_price;
            realized += p.realized_pnl;
            unrealized += p.unrealized_pnl();
        }
        const double nav = pf.nav(fx);

        const double bal_err = std::abs(cash + market_value - nav);
        const double pnl_lhs = realized + unrealized;
        const double pnl_rhs = nav - initial_cash + total_commission;
        const double pnl_err = std::abs(pnl_lhs - pnl_rhs);

        if (bal_err > 1e-6 || pnl_err > 1e-6) {
            std::ostringstream os;
            os << "  fill #" << i << ": " << side_name(side) << " " << qty << " " << sym << " @ "
               << price << " comm " << comm << "\n"
               << "  cash=" << cash << " market_value=" << market_value << " nav=" << nav << "\n"
               << "  (I1) |cash+mv-nav| = " << bal_err << "\n"
               << "  realized=" << realized << " unrealized=" << unrealized
               << " total_commission=" << total_commission << "\n"
               << "  (I2) |(realized+unrealized) - (nav-initial+comm)| = " << pnl_err
               << "  [lhs=" << pnl_lhs << " rhs=" << pnl_rhs << "]";
            return os.str();
        }
    }
    return {};
}

TEST(PropertyTest, PortfolioInvariantsUnderRandomFills) {
    constexpr uint32_t kBaseSeed = 0x00C0FFEEu;
    constexpr int kIterations = 400;
    constexpr int kFillsPerRun = 50;

    for (int it = 0; it < kIterations; ++it) {
        const uint32_t seed = kBaseSeed + static_cast<uint32_t>(it);
        std::string err = run_portfolio_scenario(seed, kFillsPerRun);
        if (!err.empty()) {
            FAIL() << "Portfolio invariant violated at iteration " << it << " (seed=" << seed
                   << "):\n"
                   << err;
        }
    }
}

// ============================================================================
// Property 2 — Full BacktestEngine run with a random-order strategy
// ============================================================================

/// Submits random market orders (random side/quantity) for a single symbol with
/// probability `submit_prob`, but never on or after `stop_before` (its 0-based
/// bar index) so that every accepted order is guaranteed a later same-symbol bar
/// to fill against. Also observes the high-water mark for monotonicity and sums
/// commissions actually charged (via on_fill).
class RandomOrderStrategy : public IStrategy {
public:
    RandomOrderStrategy(std::string sym, uint32_t seed, int stop_before, int max_qty,
                        double submit_prob)
        : sym_(std::move(sym)), gen_(seed), stop_before_(stop_before), max_qty_(max_qty),
          submit_prob_(submit_prob) {}

    auto name() const -> std::string override { return "RandomOrder"; }
    auto id() const -> std::string override { return "rand_order_" + sym_; }

    void on_start(StrategyContext& ctx) override { prev_hwm_ = ctx.portfolio.high_water_mark(); }

    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        ++bars_seen_;

        // High-water-mark monotonicity (observed before the engine folds this
        // bar into the HWM ⇒ a non-decreasing subsequence of the true series).
        const double hwm = ctx.portfolio.high_water_mark();
        if (!hwm_violation_ && hwm + 1e-6 < prev_hwm_) {
            hwm_violation_ = true;
            hwm_prev_ = prev_hwm_;
            hwm_cur_ = hwm;
            hwm_bar_ = bars_seen_;
        }
        prev_hwm_ = hwm;

        if (bar.symbol == sym_ && bar_index_ < stop_before_) {
            std::uniform_real_distribution<double> u(0.0, 1.0);
            if (u(gen_) < submit_prob_) {
                std::uniform_int_distribution<int> side_d(0, 1);
                std::uniform_int_distribution<int> qty_d(1, max_qty_);
                const OrderSide side = side_d(gen_) != 0 ? OrderSide::Sell : OrderSide::Buy;
                const double qty = static_cast<double>(qty_d(gen_));
                ctx.submit_order(make_market_order(sym_, side, qty, id()));
                ++orders_submitted_;
            }
        }
        ++bar_index_;
    }

    void on_fill(const Fill& fill, StrategyContext& /*ctx*/) override {
        total_commission_ += fill.commission;
        ++fills_observed_;
        if (fill.order_id == OrderId{0}) {
            ++synthetic_fills_;
        }
    }

    // Accessors used by the test body.
    int orders_submitted() const { return orders_submitted_; }
    int bars_seen() const { return bars_seen_; }
    int synthetic_fills() const { return synthetic_fills_; }
    double total_commission() const { return total_commission_; }
    bool hwm_violation() const { return hwm_violation_; }
    double hwm_prev() const { return hwm_prev_; }
    double hwm_cur() const { return hwm_cur_; }
    int hwm_bar() const { return hwm_bar_; }

private:
    std::string sym_;
    std::mt19937 gen_;
    int stop_before_;
    int max_qty_;
    double submit_prob_;

    int bar_index_{0};
    int bars_seen_{0};
    int orders_submitted_{0};
    int fills_observed_{0};
    int synthetic_fills_{0};
    double total_commission_{0.0};

    double prev_hwm_{0.0};
    bool hwm_violation_{false};
    double hwm_prev_{0.0};
    double hwm_cur_{0.0};
    int hwm_bar_{0};
};

TEST(PropertyTest, FullEngineRunInvariants) {
    constexpr uint32_t kBaseSeed = 0x0BADF00Du;
    constexpr int kIterations = 300;

    for (int it = 0; it < kIterations; ++it) {
        const uint32_t seed = kBaseSeed + static_cast<uint32_t>(it);
        std::mt19937 gen(seed);

        std::uniform_int_distribution<int> nbars_d(6, 40);
        std::uniform_real_distribution<double> price_d(10.0, 200.0);
        std::uniform_real_distribution<double> comm_d(0.0, 0.05);
        std::uniform_real_distribution<double> slip_d(0.0, 2.0);
        const int n_bars = nbars_d(gen);
        const double commission_per_share = round2(comm_d(gen));
        const double slippage_bps = slip_d(gen);

        BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                              .end_date = ql::Date(31, ql::December, 2024),
                              .initial_capital = 1000000.0,
                              .base_currency = Currency::USD,
                              .slippage_bps = slippage_bps,
                              .commission_per_share = commission_per_share,
                              .commission_pct = 0.0};
        // A position cap so both the Reduce and Reject pre-trade paths are hit;
        // it also bounds |position| so NAV stays comfortably positive (⇒ result
        // drawdowns land in [0,1]).
        config.risk.limits.default_position_limits.max_quantity = 100.0;

        const std::string sym = "SYM";
        auto feed = std::make_unique<InMemoryDataFeed>();
        const Timestamp t0 = base_ts();
        for (int b = 0; b < n_bars; ++b) {
            const double px = round2(price_d(gen));
            feed->add_bar(BarEvent{.symbol = sym,
                                   .timestamp = ts_plus_days(t0, b),
                                   .open = px,
                                   .high = px,
                                   .low = px,
                                   .close = px,
                                   .volume = 1000.0});
        }

        BacktestEngine engine(config);
        engine.set_data_feed(std::move(feed));
        // stop_before = n_bars-1: no order is submitted on the final bar, so
        // every accepted order has a subsequent same-symbol bar to fill on.
        auto strat_owned =
            std::make_unique<RandomOrderStrategy>(sym, seed ^ 0x9E3779B9u, n_bars - 1, 80, 0.6);
        auto* strat = strat_owned.get();
        engine.add_strategy(std::move(strat_owned));

        auto r = engine.run();
        const auto& pf = engine.get_portfolio();
        StaticFXProvider fx;

        auto fail_ctx = [&](const std::string& what) {
            std::ostringstream os;
            os << "iteration " << it << " (seed=" << seed << ", n_bars=" << n_bars
               << ", comm/sh=" << commission_per_share << ", slip=" << slippage_bps << "): " << what
               << "\n  submitted=" << strat->orders_submitted()
               << " total_trades=" << r.total_trades << " orders_rejected=" << r.orders_rejected
               << " forced_liquidations=" << r.forced_liquidations
               << " synthetic_fills=" << strat->synthetic_fills() << " final_nav=" << r.final_nav;
            return os.str();
        };

        // No synthetic settlement trades in this configuration, so total_trades
        // is exactly the count of genuine order fills.
        ASSERT_EQ(strat->synthetic_fills(), 0)
            << fail_ctx("unexpected synthetic (order_id 0) fill");
        ASSERT_EQ(r.forced_liquidations, 0) << fail_ctx("unexpected forced liquidation");
        ASSERT_TRUE(r.delisting_events.empty()) << fail_ctx("unexpected delisting event");

        // (A) Order accounting: filled + rejected == submitted.
        ASSERT_EQ(r.total_trades + r.orders_rejected, strat->orders_submitted())
            << fail_ctx("orders_filled + orders_rejected != orders_submitted");

        // (B) Every bar was processed (monotone timestamps, no listing windows).
        ASSERT_EQ(r.out_of_order_bars_dropped, 0) << fail_ctx("bar dropped by look-ahead guard");
        ASSERT_EQ(r.inactive_symbol_bars_dropped, 0) << fail_ctx("bar dropped by universe filter");
        ASSERT_EQ(strat->bars_seen(), n_bars) << fail_ctx("processed-bar count != bars submitted");

        // (C) Final NAV consistent with portfolio state.
        double market_value = 0.0;
        for (const auto& [s, p] : pf.positions()) {
            market_value += p.quantity * p.market_price;
        }
        const double recomputed_nav = pf.nav(fx);
        const double cash = pf.cash(Currency::USD);
        ASSERT_LE(std::abs(r.final_nav - recomputed_nav), 1e-6)
            << fail_ctx("result.final_nav != portfolio.nav()");
        ASSERT_LE(std::abs(cash + market_value - recomputed_nav), 1e-6)
            << fail_ctx("cash + market_value != nav");

        // (C') P&L identity on the engine's portfolio (borrow-free ⇒ commissions
        // are the only non-price cash leak). Same identity as Property 1.
        double realized = 0.0;
        double unrealized = 0.0;
        for (const auto& [s, p] : pf.positions()) {
            realized += p.realized_pnl;
            unrealized += p.unrealized_pnl();
        }
        const double pnl_lhs = realized + unrealized;
        const double pnl_rhs = r.final_nav - config.initial_capital + strat->total_commission();
        ASSERT_LE(std::abs(pnl_lhs - pnl_rhs), 1e-4)
            << fail_ctx("realized+unrealized != nav - initial + commissions");

        // (D) Drawdown metrics in [0,1]; max >= mean.
        ASSERT_GE(r.max_drawdown_pct, 0.0) << fail_ctx("max_drawdown_pct < 0");
        ASSERT_LE(r.max_drawdown_pct, 1.0) << fail_ctx("max_drawdown_pct > 1");
        ASSERT_GE(r.avg_drawdown_pct, 0.0) << fail_ctx("avg_drawdown_pct < 0");
        ASSERT_LE(r.avg_drawdown_pct, 1.0) << fail_ctx("avg_drawdown_pct > 1");
        ASSERT_LE(r.avg_drawdown_pct, r.max_drawdown_pct + 1e-12)
            << fail_ctx("avg_drawdown_pct > max_drawdown_pct");

        // (E) High-water mark monotone non-decreasing.
        if (strat->hwm_violation()) {
            FAIL() << fail_ctx("high-water mark decreased") << "\n  at bar " << strat->hwm_bar()
                   << ": prev_hwm=" << strat->hwm_prev() << " cur_hwm=" << strat->hwm_cur();
        }
    }
}

// ============================================================================
// Property 3 — Realism invariants (listing windows & borrow costs)
// ============================================================================

/// On each bar, with probability `submit_prob`, submits a random market order
/// (side per `allow_short`: both sides if shorting is allowed, buys only
/// otherwise) for the bar's own symbol. Records every fill's (symbol, time,
/// synthetic?) and whether any position was ever short.
class RandomRealismStrategy : public IStrategy {
public:
    RandomRealismStrategy(uint32_t seed, double submit_prob, bool allow_short)
        : gen_(seed), submit_prob_(submit_prob), allow_short_(allow_short) {}

    auto name() const -> std::string override { return "RandomRealism"; }
    auto id() const -> std::string override { return "rand_realism"; }

    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        for (const auto& [s, p] : ctx.portfolio.positions()) {
            if (p.quantity < -1e-10) {
                any_short_ = true;
            }
        }
        std::uniform_real_distribution<double> u(0.0, 1.0);
        if (u(gen_) < submit_prob_) {
            std::uniform_int_distribution<int> qty_d(1, 50);
            OrderSide side = OrderSide::Buy;
            if (allow_short_) {
                std::uniform_int_distribution<int> side_d(0, 1);
                side = side_d(gen_) != 0 ? OrderSide::Sell : OrderSide::Buy;
            }
            ctx.submit_order(
                make_market_order(bar.symbol, side, static_cast<double>(qty_d(gen_)), id()));
        }
    }

    void on_fill(const Fill& fill, StrategyContext& /*ctx*/) override {
        fills_.push_back({fill.symbol, fill.fill_time, fill.order_id == OrderId{0}});
    }

    struct FillRec {
        std::string symbol;
        Timestamp time;
        bool synthetic;
    };
    const std::vector<FillRec>& fills() const { return fills_; }
    bool any_short() const { return any_short_; }

private:
    std::mt19937 gen_;
    double submit_prob_;
    bool allow_short_;
    std::vector<FillRec> fills_;
    bool any_short_{false};
};

// --- 3a: no market fill ever occurs outside a symbol's listing window --------
//
// The engine's universe filter drops bars outside [listed_from, delisted_at)
// before they reach execution, so genuine (execution) fills must land inside the
// window. The synthetic delisting settlement (order_id 0) is the designed
// boundary event and is validated separately (it fires at time >= delisted_at).
TEST(PropertyTest, RealismListingWindowInvariants) {
    constexpr uint32_t kBaseSeed = 0x5EED1234u;
    constexpr int kIterations = 300;
    const std::vector<std::string> syms = {"S0", "S1", "S2", "S3"};

    for (int it = 0; it < kIterations; ++it) {
        const uint32_t seed = kBaseSeed + static_cast<uint32_t>(it);
        std::mt19937 gen(seed);
        const Timestamp t0 = base_ts();
        const int span_days = 30;

        // Random per-symbol listing windows (some open-ended on either side).
        std::map<std::string, ListingWindow> windows;
        std::uniform_int_distribution<int> from_d(0, 8);
        std::uniform_int_distribution<int> len_d(3, 18);
        std::uniform_int_distribution<int> opt_d(0, 4);
        for (const auto& s : syms) {
            ListingWindow w;
            if (opt_d(gen) != 0) {
                w.listed_from = ts_plus_days(t0, from_d(gen));
            }
            if (opt_d(gen) != 0) {
                const int start = w.listed_from ? from_d(gen) : 0;
                w.delisted_at = ts_plus_days(t0, start + len_d(gen));
            }
            windows[s] = w;
        }

        BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                              .end_date = ql::Date(31, ql::December, 2024),
                              .initial_capital = 1000000.0,
                              .base_currency = Currency::USD,
                              .slippage_bps = 0.0,
                              .commission_per_share = 0.0,
                              .commission_pct = 0.0};
        config.listing_windows = windows;

        // One bar per (day, random subset of symbols); all bars on a given day
        // share a timestamp (equal timestamps are allowed) and days strictly
        // increase, so the look-ahead guard never fires.
        auto feed = std::make_unique<InMemoryDataFeed>();
        std::uniform_int_distribution<int> include_d(0, 1);
        std::uniform_real_distribution<double> price_d(10.0, 200.0);
        for (int d = 0; d < span_days; ++d) {
            for (const auto& s : syms) {
                if (include_d(gen) == 0) {
                    continue;
                }
                const double px = round2(price_d(gen));
                feed->add_bar(BarEvent{.symbol = s,
                                       .timestamp = ts_plus_days(t0, d),
                                       .open = px,
                                       .high = px,
                                       .low = px,
                                       .close = px,
                                       .volume = 1000.0});
            }
        }

        BacktestEngine engine(config);
        engine.set_data_feed(std::move(feed));
        auto strat_owned = std::make_unique<RandomRealismStrategy>(seed ^ 0x51ED2A5Au, 0.5,
                                                                   /*allow_short=*/true);
        auto* strat = strat_owned.get();
        engine.add_strategy(std::move(strat_owned));
        engine.run();

        for (const auto& f : strat->fills()) {
            const auto& w = windows.at(f.symbol);
            if (!f.synthetic) {
                // Genuine market fill: must be strictly inside the window.
                const bool after_listing = !w.listed_from || f.time >= *w.listed_from;
                const bool before_delist = !w.delisted_at || f.time < *w.delisted_at;
                if (!after_listing || !before_delist) {
                    FAIL() << "iteration " << it << " (seed=" << seed
                           << "): market fill outside listing window for " << f.symbol
                           << "\n  fill_time_days_from_base="
                           << std::chrono::duration_cast<std::chrono::hours>(f.time - t0).count() /
                                  24
                           << " listed_from_set=" << (w.listed_from ? 1 : 0)
                           << " delisted_at_set=" << (w.delisted_at ? 1 : 0);
                }
            } else {
                // Synthetic delisting settlement: fires at/after the delist edge.
                ASSERT_TRUE(w.delisted_at.has_value())
                    << "iteration " << it << " (seed=" << seed
                    << "): synthetic fill for a symbol with no delist date: " << f.symbol;
                ASSERT_GE(f.time, *w.delisted_at)
                    << "iteration " << it << " (seed=" << seed
                    << "): synthetic settlement before delist edge for " << f.symbol;
            }
        }
    }
}

// --- 3b: borrow cost is non-negative, and exactly 0 when no short occurs ------
TEST(PropertyTest, RealismBorrowCostInvariants) {
    constexpr uint32_t kBaseSeed = 0xB0110C05u;
    constexpr int kIterations = 300;
    const std::vector<std::string> syms = {"S0", "S1", "S2"};

    for (int it = 0; it < kIterations; ++it) {
        const uint32_t seed = kBaseSeed + static_cast<uint32_t>(it);
        std::mt19937 gen(seed);
        const Timestamp t0 = base_ts();
        const int n_days = 24;

        // Half the iterations are long-only (guaranteeing no short ⇒ the "== 0"
        // branch is always exercised); the other half allow shorts.
        const bool allow_short = (it % 2 == 1);

        // Random borrow config (a mix of zero and positive rates, some HTB off).
        BacktestConfig config{.start_date = ql::Date(2, ql::January, 2024),
                              .end_date = ql::Date(31, ql::December, 2024),
                              .initial_capital = 1000000.0,
                              .base_currency = Currency::USD,
                              .slippage_bps = 0.0,
                              .commission_per_share = 0.0,
                              .commission_pct = 0.0};
        std::uniform_int_distribution<int> rate_pick(0, 2);
        std::uniform_real_distribution<double> rate_d(1.0, 500.0);
        for (const auto& s : syms) {
            const double rate = rate_pick(gen) == 0 ? 0.0 : rate_d(gen);
            config.borrow[s] = BorrowConfig{.borrow_rate_bps = rate, .hard_to_borrow = false};
        }

        auto feed = std::make_unique<InMemoryDataFeed>();
        std::uniform_int_distribution<size_t> sym_d(0, syms.size() - 1);
        std::uniform_real_distribution<double> price_d(10.0, 200.0);
        for (int d = 0; d < n_days; ++d) {
            // One symbol's bar per day (keeps day transitions ⇒ borrow accrual).
            const std::string& s = syms[sym_d(gen)];
            const double px = round2(price_d(gen));
            feed->add_bar(BarEvent{.symbol = s,
                                   .timestamp = ts_plus_days(t0, d),
                                   .open = px,
                                   .high = px,
                                   .low = px,
                                   .close = px,
                                   .volume = 1000.0});
        }

        BacktestEngine engine(config);
        engine.set_data_feed(std::move(feed));
        auto strat_owned =
            std::make_unique<RandomRealismStrategy>(seed ^ 0xB05505A5u, 0.6, allow_short);
        auto* strat = strat_owned.get();
        engine.add_strategy(std::move(strat_owned));
        auto r = engine.run();

        // Always non-negative.
        if (r.borrow_cost_paid < 0.0) {
            FAIL() << "iteration " << it << " (seed=" << seed << ", allow_short=" << allow_short
                   << "): borrow_cost_paid < 0: " << r.borrow_cost_paid;
        }
        // Exactly 0 whenever no short position ever existed.
        if (!strat->any_short() && r.borrow_cost_paid != 0.0) {
            FAIL() << "iteration " << it << " (seed=" << seed << ", allow_short=" << allow_short
                   << "): no short occurred yet borrow_cost_paid=" << r.borrow_cost_paid;
        }
    }
}

// ============================================================================
// Property 4 — Limits hold for every subset of working orders that may fill
// ============================================================================

const std::vector<std::string> kLimitSymbols = {"S0", "S1", "S2", "S3"};

auto random_portfolio_limits(std::mt19937& gen) -> PortfolioLimits {
    std::uniform_int_distribution<int> level_d(0, 8); // 0 = that limit is off
    auto level = [&] {
        return 5000.0 * level_d(gen);
    };
    return {.max_gross_exposure = 2.0 * level(),
            .max_net_exposure = level(),
            .max_long_exposure = level(),
            .max_short_exposure = level()};
}

/// Exposures of a book whose every unit is worth 100.
struct Exposures {
    double gross{0.0}, net{0.0}, longs{0.0}, shorts{0.0};
    void add(double quantity) {
        const double value = 100.0 * quantity;
        gross += std::abs(value);
        net += value;
        (value > 0.0 ? longs : shorts) += std::abs(value);
    }
    /// Name of the first limit exceeded, or "".
    [[nodiscard]] auto breach(const PortfolioLimits& limits, bool check_net) const -> std::string {
        auto over = [](double value, double limit) {
            return limit > 0.0 && value > limit + 1e-6;
        };
        if (over(gross, limits.max_gross_exposure))
            return "gross";
        if (check_net && over(std::abs(net), limits.max_net_exposure))
            return "net";
        if (over(longs, limits.max_long_exposure))
            return "long";
        if (over(shorts, limits.max_short_exposure))
            return "short";
        return {};
    }
};

/// Opens random positions on the first day, then submits a random set of resting
/// orders on the second and records which were accepted.
class RandomRestingOrders : public IStrategy {
public:
    RandomRestingOrders(uint32_t seed, bool hold_first) : gen_(seed), hold_first_(hold_first) {}
    auto name() const -> std::string override { return "RandomResting"; }
    auto id() const -> std::string override { return "random_resting"; }
    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        if (bar.symbol != kLimitSymbols.back()) {
            return;
        }
        const int day = day_++;
        std::uniform_int_distribution<int> qty_d(1, 200);
        std::uniform_int_distribution<int> side_d(0, 1);
        auto side = [&] {
            return side_d(gen_) != 0 ? OrderSide::Sell : OrderSide::Buy;
        };
        if (day == 0 && hold_first_) {
            for (const auto& symbol : kLimitSymbols) {
                ctx.submit_order(make_market_order(symbol, side(), qty_d(gen_)));
            }
        } else if (day == 1) {
            for (const auto& [symbol, pos] : ctx.portfolio.positions()) {
                held[symbol] = pos.quantity;
            }
            std::uniform_int_distribution<size_t> sym_d(0, kLimitSymbols.size() - 1);
            for (int i = 0; i < 9; ++i) {
                const auto s = side();
                auto order = make_limit_order(kLimitSymbols[sym_d(gen_)], s, qty_d(gen_),
                                              s == OrderSide::Buy ? 1.0 : 1e4);
                order.tif = TimeInForce::GTC;
                ctx.submit_order(order);
            }
            accepted = ctx.get_open_orders(); // with the quantities actually granted
        }
    }
    std::map<std::string, double> held;
    std::vector<Order> accepted;

private:
    std::mt19937 gen_;
    bool hold_first_;
    int day_{0};
};

TEST(PropertyTest, NoSubsetOfFillsBreachesAPortfolioLimit) {
    constexpr uint32_t kBaseSeed = 0x47A11CE5u;
    for (int it = 0; it < 1500; ++it) {
        const uint32_t seed = kBaseSeed + static_cast<uint32_t>(it);
        std::mt19937 gen(seed);
        BacktestConfig config;
        config.initial_capital = 1e7;
        config.slippage_bps = 0.0;
        config.risk.limits.portfolio = random_portfolio_limits(gen);
        const auto& limits = config.risk.limits.portfolio;
        auto feed = std::make_unique<InMemoryDataFeed>();
        for (int d = 0; d < 2; ++d) {
            for (const auto& s : kLimitSymbols) {
                feed->add_bar(BarEvent{.symbol = s,
                                       .timestamp = ts_plus_days(base_ts(), d),
                                       .open = 100,
                                       .high = 100,
                                       .low = 100,
                                       .close = 100});
            }
        }
        BacktestEngine engine(config);
        engine.set_data_feed(std::move(feed));
        auto owned = std::make_unique<RandomRestingOrders>(seed ^ 0x9E3779B9u, it % 2 == 1);
        auto* strategy = owned.get();
        engine.add_strategy(std::move(owned));
        engine.run();

        const auto& orders = strategy->accepted;
        for (uint32_t subset = 0; subset < (1u << orders.size()); ++subset) {
            auto book = strategy->held;
            for (size_t i = 0; i < orders.size(); ++i) {
                if ((subset >> i & 1u) != 0) {
                    book[orders[i].symbol] +=
                        orders[i].side == OrderSide::Buy ? orders[i].quantity : -orders[i].quantity;
                }
            }
            Exposures exposures;
            // Closing is always allowed. It can take net past its limit, away from the
            // side that was closed and by no more than the value closed.
            double longs_closed = 0.0;
            double shorts_closed = 0.0;
            for (const auto& [symbol, quantity] : book) {
                exposures.add(quantity);
                const double before = strategy->held[symbol];
                longs_closed +=
                    100.0 * std::max(std::max(before, 0.0) - std::max(quantity, 0.0), 0.0);
                shorts_closed +=
                    100.0 * std::max(std::max(-before, 0.0) - std::max(-quantity, 0.0), 0.0);
            }
            ASSERT_EQ(exposures.breach(limits, /*check_net=*/false), "")
                << "iteration " << it << " (seed=" << seed << ") subset " << subset;
            if (limits.max_net_exposure > 0.0) {
                ASSERT_LE(exposures.net, limits.max_net_exposure + shorts_closed + 1e-6)
                    << "iteration " << it << " (seed=" << seed << ") subset " << subset;
                ASSERT_GE(exposures.net, -limits.max_net_exposure - longs_closed - 1e-6)
                    << "iteration " << it << " (seed=" << seed << ") subset " << subset;
            }
        }
    }
}

// ============================================================================
// Property 5 — The same through real matching, protective stops included
// ============================================================================

/// Fills live orders at random, whole or in part and whatever the price, so that
/// every order of events within a bar comes up.
class RandomFillModel : public IFillModel {
public:
    RandomFillModel(uint32_t seed, bool partial) : gen_(seed), partial_(partial) {}
    auto simulate_fill(const Order& order, const BarEvent& bar, double /*slippage_bps*/,
                       double /*half_spread_bps*/) -> std::optional<Fill> override {
        std::uniform_int_distribution<int> percent(0, 99);
        if (order.symbol != bar.symbol || percent(gen_) >= 35) {
            return std::nullopt;
        }
        attempted.insert(order.id.id);
        double quantity = order.quantity - order.filled_quantity;
        if (partial_ && percent(gen_) < 50) {
            quantity *= percent(gen_) / 100.0;
        }
        return Fill{.order_id = order.id,
                    .symbol = order.symbol,
                    .side = order.side,
                    .quantity = quantity,
                    .price = 100.0,
                    .fill_time = bar.timestamp};
    }
    std::set<uint64_t> attempted; // orders that came up for execution

private:
    std::mt19937 gen_;
    bool partial_;
};

/// Random market, limit, stop and stop-limit orders on every bar; checks the book
/// (unit value 100) against `limits` after every batch.
class RandomMixedOrders : public IStrategy {
public:
    RandomMixedOrders(uint32_t seed, PortfolioLimits limits) : gen_(seed), limits_(limits) {}
    auto name() const -> std::string override { return "RandomMixed"; }
    auto id() const -> std::string override { return "random_mixed"; }
    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        if (std::exchange(breached_, false) && !std::exchange(liquidating_, false)) {
            ++daily_loss_breaches;
            check_after_breach(ctx);
        }
        liquidating_ = false;
        Exposures exposures;
        for (const auto& [symbol, pos] : ctx.portfolio.positions()) {
            exposures.add(pos.quantity);
        }
        if (breach.empty()) {
            breach = exposures.breach(limits_, /*check_net=*/false);
        }
        std::uniform_int_distribution<int> percent(0, 99);
        std::uniform_int_distribution<int> qty_d(1, 150);
        if (percent(gen_) < 20) {
            for (const auto& open : ctx.get_open_orders()) {
                if (percent(gen_) < 30) {
                    (void)ctx.cancel_order(open.id);
                }
            }
        }
        for (int i = 0; i < 2; ++i) {
            auto order =
                make_market_order(bar.symbol, percent(gen_) < 50 ? OrderSide::Sell : OrderSide::Buy,
                                  static_cast<double>(qty_d(gen_)));
            const bool buy = order.side == OrderSide::Buy;
            const int kind = percent(gen_);
            if (kind < 45) { // stop family, 5 away from the market
                order.type = kind < 30 ? OrderType::Stop : OrderType::StopLimit;
                order.stop_price = buy ? 105.0 : 95.0;
                order.limit_price = kind < 30 ? std::nullopt : std::optional{100.0};
            } else if (kind < 75) { // half of these are marketable
                order.type = OrderType::Limit;
                order.limit_price = percent(gen_) < 50 ? 100.0 : (buy ? 90.0 : 110.0);
            }
            order.tif = percent(gen_) < 70 ? TimeInForce::GTC : TimeInForce::Day;
            ctx.submit_order(order);
        }
    }
    /// Called before the engine acts on the event.
    void on_risk_action(const RiskActionEvent& event, StrategyContext& ctx) override {
        if (event.cancel_risk_increasing) {
            before_breach_ = ctx.get_open_orders();
            breached_ = true;
        } else {
            liquidating_ = true; // cancels everything
        }
    }
    std::string breach;
    int daily_loss_breaches{0};
    int breach_mismatches{0};

private:
    /// A daily-loss breach leaves every closing stop, no larger than its position, and
    /// as much of the other exits as fits into it. Nothing else.
    void check_after_breach(StrategyContext& ctx) {
        std::map<std::string, double> exits; // expected, by symbol
        std::map<uint64_t, double> stops;    // expected, by order
        auto closable = [&](const Order& order) {
            const auto pos = ctx.portfolio.position(order.symbol);
            const double quantity = pos ? pos->quantity : 0.0;
            return std::max(order.side == OrderSide::Sell ? quantity : -quantity, 0.0);
        };
        for (const auto& order : before_breach_) {
            const double unfilled = order.quantity - order.filled_quantity;
            const double room = closable(order);
            if (order.is_risk_liquidation || room == 0.0) {
                continue;
            }
            if (is_stop_type(order.type)) {
                stops[order.id.id] = order.reduce_only ? unfilled : std::min(unfilled, room);
            } else {
                double& total = exits[order.symbol];
                total = std::min(total + unfilled, room);
            }
        }
        for (const auto& order : ctx.get_open_orders()) {
            if (order.is_risk_liquidation) {
                continue;
            }
            const double unfilled = order.quantity - order.filled_quantity;
            double& expected = is_stop_type(order.type) ? stops[order.id.id] : exits[order.symbol];
            if (is_stop_type(order.type) && !order.reduce_only) {
                ++breach_mismatches;
            }
            expected -= unfilled;
        }
        for (const auto& [symbol, left] : exits) {
            breach_mismatches += std::abs(left) > 1e-9 ? 1 : 0;
        }
        for (const auto& [id, left] : stops) {
            breach_mismatches += std::abs(left) > 1e-9 ? 1 : 0;
        }
    }

    std::mt19937 gen_;
    PortfolioLimits limits_;
    std::vector<Order> before_breach_;
    bool breached_{false};
    bool liquidating_{false};
};

TEST(PropertyTest, LimitsHoldThroughMatchingWithStops) {
    constexpr uint32_t kBaseSeed = 0x57095709u;
    for (int it = 0; it < 900; ++it) {
        const uint32_t seed = kBaseSeed + static_cast<uint32_t>(it);
        std::mt19937 gen(seed);
        BacktestConfig config;
        config.initial_capital = 1e7;
        config.slippage_bps = 0.0;
        config.risk.limits.portfolio = random_portfolio_limits(gen);
        config.borrow["S0"].hard_to_borrow = true;
        auto feed = std::make_unique<InMemoryDataFeed>();
        std::uniform_int_distribution<int> range_d(0, 9);
        for (int d = 0; d < 25; ++d) {
            for (const auto& s : kLimitSymbols) {
                feed->add_bar(BarEvent{.symbol = s,
                                       .timestamp = ts_plus_days(base_ts(), d),
                                       .open = 100.0,
                                       .high = 100.0 + range_d(gen),
                                       .low = 100.0 - range_d(gen),
                                       .close = 100.0});
            }
        }
        BacktestEngine engine(config);
        engine.set_data_feed(std::move(feed));
        if (it % 3 != 0) {
            engine.set_fill_model(std::make_unique<RandomFillModel>(seed ^ 0xF111u, it % 3 == 1));
        }
        auto owned =
            std::make_unique<RandomMixedOrders>(seed ^ 0x9E3779B9u, config.risk.limits.portfolio);
        auto* strategy = owned.get();
        engine.add_strategy(std::move(owned));
        engine.run();
        ASSERT_EQ(strategy->breach, "") << "iteration " << it << " (seed=" << seed << ")";
        const auto s0 = engine.get_portfolio().position("S0");
        ASSERT_GE(s0 ? s0->quantity : 0.0, -1e-9) << "shorted a hard-to-borrow symbol, " << seed;
    }
}

// What a bar may do to protective stops and to the exits next to them, in any order
// of execution. The engine is driven directly, without any limits in the way.
TEST(PropertyTest, StopsAndExitsShareThePosition) {
    constexpr uint32_t kBaseSeed = 0x5709E817u;
    constexpr double kEps = 1e-7;
    int stop_fills = 0;
    int stops_kept = 0;
    int stops_ended = 0;
    int exits_kept = 0;
    int exits_cut = 0;
    for (int it = 0; it < 1500; ++it) {
        const uint32_t seed = kBaseSeed + static_cast<uint32_t>(it);
        std::mt19937 gen(seed);
        auto below = [&](int n) {
            return std::uniform_int_distribution<int>(0, n - 1)(gen);
        };
        BacktestExecutionEngine engine;
        auto owned = std::make_unique<RandomFillModel>(seed ^ 0xF111u, it % 2 == 1);
        auto& model = *owned;
        engine.set_fill_model(std::move(owned));
        for (int d = 0; d < 40; ++d) {
            const double start = engine.position("X");
            for (int n = below(4); n > 0; --n) {
                auto order = make_market_order(
                    "X", below(2) == 0 ? OrderSide::Buy : OrderSide::Sell, 1.0 + below(100));
                if (start != 0.0 && below(3) != 0) { // an exit, half of them exactly fitting
                    order.side = start > 0.0 ? OrderSide::Sell : OrderSide::Buy;
                    order.quantity = std::abs(start) * (below(2) == 0 ? 1.0 : (1 + below(6)) / 4.0);
                }
                if (const int kind = below(3); kind == 1) {
                    order.type = OrderType::Limit;
                    order.limit_price = 100.0;
                } else if (kind == 2) {
                    order.type = OrderType::Stop;
                    order.stop_price = 100.0;
                }
                order.tif = below(8) == 0 ? TimeInForce::IOC : TimeInForce::GTC;
                (void)engine.submit_order(order);
            }
            const auto before = engine.get_open_orders();
            model.attempted.clear();
            engine.on_bar(BarEvent{.symbol = "X",
                                   .timestamp = ts_plus_days(base_ts(), d),
                                   .open = 100,
                                   .high = 100,
                                   .low = 100,
                                   .close = 100});
            const auto where = [&] {
                return "seed " + std::to_string(seed) + " bar " + std::to_string(d);
            };

            // Replay the fills. A stop is protective once it has fitted the position.
            double position = start;
            std::map<uint64_t, double> unfilled;
            std::set<uint64_t> protective;
            auto closable = [&](OrderSide side) {
                return std::max(side == OrderSide::Sell ? position : -position, 0.0);
            };
            for (const auto& order : before) {
                unfilled[order.id.id] = order.quantity - order.filled_quantity;
                if (order.reduce_only) {
                    protective.insert(order.id.id);
                }
            }
            for (const auto& fill : engine.get_pending_fills()) {
                if (protective.contains(fill.order_id.id)) {
                    ++stop_fills;
                    ASSERT_LE(fill.quantity, closable(fill.side) + kEps) << where();
                }
                position += fill.side == OrderSide::Buy ? fill.quantity : -fill.quantity;
                unfilled[fill.order_id.id] -= fill.quantity;
                for (const auto& order : before) {
                    if (is_stop_type(order.type) && closable(order.side) > kEps &&
                        unfilled[order.id.id] <= closable(order.side)) {
                        protective.insert(order.id.id);
                    }
                }
            }
            ASSERT_NEAR(engine.position("X"), position, kEps) << where();
            position = engine.position("X");

            for (const auto side : {OrderSide::Buy, OrderSide::Sell}) {
                const double room = closable(side);
                double opened_before = side == OrderSide::Sell ? -start : start;
                double opened_after = side == OrderSide::Sell ? -position : position;
                double claimed = 0.0;
                for (const auto& old : before) {
                    if (old.side != side) {
                        continue;
                    }
                    const auto now = *engine.get_order(old.id);
                    const bool live = now.status == OrderStatus::Working ||
                                      now.status == OrderStatus::PartialFill;
                    const double left = unfilled[old.id.id];
                    if (!old.reduce_only) {
                        opened_before += old.quantity - old.filled_quantity;
                    }
                    if (live && !now.reduce_only) {
                        opened_after += now.quantity - now.filled_quantity;
                    }
                    // Every stop that fits the position is a protective one.
                    ASSERT_FALSE(live && !now.reduce_only && is_stop_type(now.type) && room > 0.0 &&
                                 now.quantity - now.filled_quantity <= room)
                        << where();
                    if (old.tif != TimeInForce::GTC) {
                        continue;
                    }
                    if (old.reduce_only) {
                        // Lives exactly as long as the position, at its full size.
                        if (now.status == OrderStatus::Filled) {
                            continue;
                        }
                        ASSERT_EQ(live, room > 0.0) << where();
                        ASSERT_DOUBLE_EQ(now.quantity, old.quantity) << where();
                        ++(live ? stops_kept : stops_ended);
                    } else if (is_stop_type(old.type)) {
                        // One too large to be protective never ends up covering less than
                        // the position, unless its own fills are why.
                        ASSERT_TRUE(model.attempted.contains(old.id.id) || room == 0.0 ||
                                    (live && now.quantity - now.filled_quantity >=
                                                 std::min(left, room) - kEps))
                            << where();
                    } else if (left > kEps) {
                        // An exit that fits next to all older ones is left alone.
                        claimed += left;
                        if (!model.attempted.contains(old.id.id) && claimed <= room) {
                            ASSERT_TRUE(live) << where();
                            ASSERT_DOUBLE_EQ(now.quantity, old.quantity) << where();
                            ++exits_kept;
                        }
                        exits_cut += now.quantity < old.quantity ? 1 : 0;
                    }
                }
                // The far end of the range never moves out, except up to flat.
                ASSERT_LE(opened_after, std::max(opened_before, 0.0) + kEps) << where();
            }
        }
    }
    for (const int count : {stop_fills, stops_kept, stops_ended, exits_kept, exits_cut}) {
        EXPECT_GT(count, 500); // the cases do come up
    }
}

// ============================================================================
// Property 6 — NAV is cash plus positions at the last close, NaN bars or not
// ============================================================================

/// Random orders with frictions; after every batch compares the engine's NAV with
/// cash plus quantity times the last finite close.
class NavAuditStrategy : public IStrategy {
public:
    explicit NavAuditStrategy(uint32_t seed) : orders_(seed, 0.5, /*allow_short=*/true) {}
    auto name() const -> std::string override { return "NavAudit"; }
    auto id() const -> std::string override { return "nav_audit"; }
    void on_trading_day_start(const ql::Date& /*date*/, StrategyContext& /*ctx*/) override {}
    void on_bar(const BarEvent& bar, StrategyContext& ctx) override {
        if (std::isfinite(bar.close)) {
            closes_[bar.symbol] = bar.close;
        }
        orders_.on_bar(bar, ctx);
        if (bar.symbol != "S3") { // the last bar of each batch
            return;
        }
        const double cash = ctx.portfolio.cash(Currency::USD);
        double expected = cash;
        for (const auto& [symbol, pos] : ctx.portfolio.positions()) {
            expected += pos.is_flat() ? 0.0 : pos.quantity * closes_.at(symbol);
        }
        const double nav = ctx.portfolio.nav(ctx.fx);
        // Written so that a NaN anywhere counts as a failure.
        if (!(std::isfinite(cash) && std::abs(nav - expected) < 1e-6)) {
            ++failures;
        }
    }
    int failures{0};

private:
    RandomRealismStrategy orders_;
    std::map<std::string, double> closes_;
};

TEST(PropertyTest, NavIsCashPlusPositionsAtCloseEvenWithNanBars) {
    constexpr uint32_t kBaseSeed = 0x0DDBA115u;
    for (int it = 0; it < 300; ++it) {
        const uint32_t seed = kBaseSeed + static_cast<uint32_t>(it);
        std::mt19937 gen(seed);
        const bool nan_bars = it % 2 == 1;
        BacktestConfig config;
        config.slippage_bps = 3.0;
        config.half_spread_bps = 20.0;
        config.commission_per_share = 0.01;
        config.borrow["S1"].borrow_rate_bps = 400.0;
        config.listing_windows["S2"].delisted_at = ts_plus_days(base_ts(), 20);
        config.risk.limits.pnl.max_drawdown_pct = 0.02;
        config.risk.limits.pnl.max_daily_loss_pct = 0.01;
        config.risk.limits.portfolio.max_leverage = 1.0;
        auto feed = std::make_unique<InMemoryDataFeed>();
        std::uniform_real_distribution<double> price_d(10.0, 200.0);
        std::uniform_int_distribution<int> percent(0, 99);
        for (int d = 0; d < 30; ++d) {
            for (const auto& s : kLimitSymbols) {
                double px[4];
                for (double& p : px) {
                    p = round2(price_d(gen));
                    if (nan_bars && percent(gen) < 10) {
                        p = percent(gen) < 80 ? std::nan("") : HUGE_VAL;
                    }
                }
                feed->add_bar(BarEvent{.symbol = s,
                                       .timestamp = ts_plus_days(base_ts(), d),
                                       .open = px[0],
                                       .high = px[1],
                                       .low = px[2],
                                       .close = px[3]});
            }
        }
        BacktestEngine engine(config);
        engine.set_data_feed(std::move(feed));
        auto owned = std::make_unique<NavAuditStrategy>(seed ^ 0x9E3779B9u);
        auto* strategy = owned.get();
        engine.add_strategy(std::move(owned));
        const auto r = engine.run();
        ASSERT_EQ(strategy->failures, 0) << "iteration " << it << " (seed=" << seed << ")";
        for (const double value : {r.final_nav, r.total_return_pct, r.max_drawdown_pct,
                                   r.avg_drawdown_pct, r.sharpe_ratio, r.cagr, r.avg_trade_pnl,
                                   r.borrow_cost_paid, engine.get_portfolio().high_water_mark()}) {
            ASSERT_TRUE(std::isfinite(value)) << "iteration " << it << " (seed=" << seed << ")";
        }
    }
}

// ============================================================================
// Property 7 — The engine's incremental book is never stale
// ============================================================================

/// Compares the book each order is checked against with one built from scratch out
/// of the portfolio and the open orders at that moment.
class BookAuditor : public StandardRiskEngine {
public:
    explicit BookAuditor(RiskConfig config) : StandardRiskEngine(std::move(config)) {}
    auto check_pre_trade(const Order& order, const IPortfolio& portfolio,
                         const IFXRateProvider& fx) -> RiskCheckResult override {
        if (const ProjectedBook* book = portfolio.projected_book(); book != nullptr && ctx) {
            ++checks;
            audit(*book, fx);
        }
        return StandardRiskEngine::check_pre_trade(order, portfolio, fx);
    }

    StrategyContext* ctx{nullptr};
    int checks{0};
    int mismatches{0};

private:
    void audit(const ProjectedBook& book, const IFXRateProvider& fx) {
        std::map<std::string, SymbolExposure> symbols;
        std::map<std::string, double> highest_limit;
        for (const auto& [symbol, pos] : ctx->portfolio.positions()) {
            symbols[symbol].position = pos.quantity;
        }
        for (const auto& open : ctx->get_open_orders()) {
            auto& e = symbols[open.symbol];
            if (!open.reduce_only) {
                (open.side == OrderSide::Buy ? e.buys : e.sells) +=
                    open.quantity - open.filled_quantity;
            }
            // Only buy limits are accepted in symbols without a price.
            double& cap = highest_limit[open.symbol];
            cap = std::max(cap, open.limit_price.value_or(0.0));
        }
        ProjectedBook rebuilt;
        for (auto& [symbol, e] : symbols) {
            const double last = ctx->portfolio.last_price(symbol);
            e.price = last != 0.0 ? last : highest_limit[symbol];
            const auto* info = instrument_info(symbol);
            e.currency = info != nullptr ? info->currency : Currency::USD;
            rebuilt.set(symbol, info != nullptr ? info->sector : "", e);
        }
        auto rate = [&](Currency ccy) {
            return fx.convert(1.0, ccy, Currency::USD);
        };
        for (const auto& except : kLimitSymbols) {
            const auto a = book.totals_excluding(except, "Tech", Currency::EUR, rate);
            const auto b = rebuilt.totals_excluding(except, "Tech", Currency::EUR, rate);
            const double error = std::abs(a.gross - b.gross) + std::abs(a.net_upper - b.net_upper) +
                                 std::abs(a.net_lower - b.net_lower) +
                                 std::abs(a.long_exposure - b.long_exposure) +
                                 std::abs(a.short_exposure - b.short_exposure) +
                                 std::abs(a.sector_gross - b.sector_gross) +
                                 std::abs(a.currency_gross - b.currency_gross);
            if (!(error < 1e-6) || a.all_priced != b.all_priced || book.size() != rebuilt.size()) {
                ++mismatches;
            }
        }
    }
};

/// RandomMixedOrders that hands its context to the auditor.
class AuditedOrders : public RandomMixedOrders {
public:
    AuditedOrders(uint32_t seed, BookAuditor& auditor)
        : RandomMixedOrders(seed, {}), auditor_(auditor) {}
    void on_start(StrategyContext& ctx) override { auditor_.ctx = &ctx; }

private:
    BookAuditor& auditor_;
};

TEST(PropertyTest, IncrementalBookMatchesARebuildAtEveryOrder) {
    constexpr uint32_t kBaseSeed = 0x57A1Eu;
    int checks = 0;
    int liquidations = 0;
    int daily_loss_breaches = 0;
    for (int it = 0; it < 150; ++it) {
        const uint32_t seed = kBaseSeed + static_cast<uint32_t>(it);
        std::mt19937 gen(seed);
        BacktestConfig config;
        config.initial_capital = 200000.0;
        config.risk.limits.portfolio.max_leverage = 1.5;
        config.risk.limits.pnl.max_drawdown_pct = 0.05;
        config.risk.limits.pnl.max_daily_loss_pct = 0.02;
        config.risk.instrument_info["S0"].sector = "Tech";
        config.risk.instrument_info["S1"].currency = Currency::EUR;
        config.risk.instrument_info["S1"].sector = "Tech";
        config.listing_windows["S2"].delisted_at = ts_plus_days(base_ts(), 15);
        auto fx = std::make_unique<StaticFXProvider>();
        fx->set_rate(Currency::EUR, Currency::USD, 1.1);
        auto feed = std::make_unique<InMemoryDataFeed>();
        std::uniform_real_distribution<double> move_d(-8.0, 8.0);
        std::uniform_int_distribution<int> percent(0, 99);
        for (int d = 0; d < 30; ++d) {
            for (const auto& s : kLimitSymbols) {
                if (percent(gen) < 10) {
                    continue; // no bar: the symbol's Day orders expire without one
                }
                const double close = percent(gen) < 5 ? std::nan("") : round2(100.0 + move_d(gen));
                feed->add_bar(BarEvent{.symbol = s,
                                       .timestamp = ts_plus_days(base_ts(), d),
                                       .open = 100.0,
                                       .high = 109.0,
                                       .low = 91.0,
                                       .close = close});
            }
        }
        BacktestEngine engine(config);
        engine.set_fx_provider(std::move(fx));
        engine.set_data_feed(std::move(feed));
        auto owned_risk = std::make_unique<BookAuditor>(config.risk);
        auto* auditor = owned_risk.get();
        engine.set_risk_engine(std::move(owned_risk));
        auto owned = std::make_unique<AuditedOrders>(seed ^ 0x9E3779B9u, *auditor);
        auto* strategy = owned.get();
        engine.add_strategy(std::move(owned));
        liquidations += engine.run().forced_liquidations;
        ASSERT_EQ(auditor->mismatches, 0) << "iteration " << it << " (seed=" << seed << ")";
        ASSERT_EQ(strategy->breach_mismatches, 0) << "iteration " << it << " (seed=" << seed << ")";
        daily_loss_breaches += strategy->daily_loss_breaches;
        checks += auditor->checks;
    }
    EXPECT_GT(checks, 10000);
    EXPECT_GT(daily_loss_breaches, 50);
    EXPECT_GT(liquidations, 50); // the runs do go through liquidations and delistings
}

} // namespace
