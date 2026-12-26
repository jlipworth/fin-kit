/// @file risk-book.cppm
/// @brief Projected book: the range of positions that working orders can lead to
///
/// Pre-trade limits have to hold whichever working orders end up filling. This
/// partition is the one place that says what those outcomes are.

module;

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

export module finkit.risk:book;

import :types;
import finkit.types;

export namespace finkit::risk {

/// One symbol: its position, and what its working orders could make of it.
///
/// Ordinary orders may fill in any combination, so the position can end anywhere in
/// [position - sells, position + buys]. Protective stops are not part of this: they
/// only ever close, and what they close is taken off other exits that no longer fit
/// (see trading::BacktestExecutionEngine), so they never move an end beyond flat.
struct SymbolExposure {
    double position{0.0};   // Signed
    double buys{0.0};       // Unfilled quantity of working buys but protective stops
    double sells{0.0};      // Unfilled quantity of working sells but protective stops
    optional<double> price; // Value of one unit in `currency`, >= 0 (nullopt = unknown)
    Currency currency{Currency::USD};

    [[nodiscard]] auto upper() const -> double { return position + buys; }
    [[nodiscard]] auto lower() const -> double { return position - sells; }
    [[nodiscard]] auto is_flat() const -> bool {
        return position == 0.0 && buys == 0.0 && sells == 0.0;
    }
};

/// Worst-case exposures of a set of symbols over every combination of fills. All but
/// the two ends of net are magnitudes.
struct BookTotals {
    double gross{0.0};
    double net_upper{0.0};
    double net_lower{0.0};
    double long_exposure{0.0};
    double short_exposure{0.0};
    double sector_gross{0.0};   // Of one sector
    double currency_gross{0.0}; // Of one denomination currency
    bool all_priced{true};      // False: some symbol with exposure has no known price

    /// Exposure of a single symbol, in its own currency.
    [[nodiscard]] static auto of(const SymbolExposure& symbol) -> BookTotals {
        BookTotals totals;
        if (symbol.is_flat()) {
            return totals;
        }
        totals.all_priced = symbol.price.has_value();
        const double price = symbol.price.value_or(0.0);
        const double upper = symbol.upper() * price;
        const double lower = symbol.lower() * price;
        totals.gross = std::max(std::abs(upper), std::abs(lower));
        // Closing orders are always allowed, so the net limit cannot rule out what they
        // do to a hedged book. An end that merely closes the position (or part of it)
        // therefore counts at its current size: else a hedge with resting exits would
        // use up the limit without the limit preventing anything.
        const double current = symbol.position * price;
        totals.net_upper = current < 0.0 && upper <= 0.0 ? current : upper;
        totals.net_lower = current > 0.0 && lower >= 0.0 ? current : lower;
        totals.long_exposure = std::max(upper, 0.0);
        totals.short_exposure = std::max(-lower, 0.0);
        return totals;
    }

    /// Add `scale` times the exposures of `other` (sector and currency excepted).
    void add(const BookTotals& other, double scale) {
        gross += scale * other.gross;
        net_upper += scale * other.net_upper;
        net_lower += scale * other.net_lower;
        long_exposure += scale * other.long_exposure;
        short_exposure += scale * other.short_exposure;
        all_priced = all_priced && other.all_priced;
    }
};

/// Exposure ranges of a whole book, with their totals kept up to date symbol by
/// symbol, so that checking an order does not cost a pass over the positions.
///
/// The book holds no truth of its own: set() replaces everything known about a
/// symbol, and must be called for each symbol whose position, working orders or
/// price changed. Totals are kept in the symbols' currencies; FX rates are applied
/// on every query and are never cached.
class ProjectedBook {
public:
    void set(const string& symbol, const string& sector, const SymbolExposure& exposure) {
        if (auto it = entries_.find(symbol); it != entries_.end()) {
            count(it->second, -1);
            entries_.erase(it);
        }
        if (!exposure.is_flat()) {
            Entry entry{exposure, sector, BookTotals::of(exposure)};
            count(entry, 1);
            entries_.emplace(symbol, std::move(entry));
        }
        if (++updates_ >= std::max(RESUM_INTERVAL, entries_.size()) || imprecise_) {
            resum();
        }
    }

    [[nodiscard]] auto find(const string& symbol) const -> const SymbolExposure* {
        auto it = entries_.find(symbol);
        return it != entries_.end() ? &it->second.exposure : nullptr;
    }

    /// Call `visit(symbol, exposure)` for every symbol in the book, in no particular order.
    template <typename Visitor> void visit(Visitor&& visitor) const {
        for (const auto& [symbol, entry] : entries_) {
            visitor(symbol, entry.exposure);
        }
    }

    /// Number of symbols with a position or working orders.
    [[nodiscard]] auto size() const -> std::size_t { return entries_.size(); }

    /// Totals of every symbol but `symbol`, with the sector and currency figures for
    /// `sector` and `currency`. `rate(ccy)` converts to the reporting currency.
    template <typename Rate>
    [[nodiscard]] auto totals_excluding(const string& symbol, const string& sector,
                                        Currency currency, Rate&& rate) const -> BookTotals {
        auto own_it = entries_.find(symbol);
        const Entry* own = own_it != entries_.end() ? &own_it->second : nullptr;
        auto sector_it = sectors_.find(sector);

        BookTotals result;
        for (std::size_t i = 0; i < CURRENCY_COUNT; ++i) {
            const auto ccy = static_cast<Currency>(i);
            const bool own_ccy = own != nullptr && own->exposure.currency == ccy;
            const Sum& sum = by_currency_[i];
            const int others = sum.symbols - (own_ccy ? 1 : 0);
            if (others == 0) {
                continue; // nothing to convert, and no rounding residue to report
            }
            BookTotals local = sum.totals;
            local.all_priced = sum.unpriced == (own_ccy && !own->totals.all_priced ? 1 : 0);
            if (own_ccy) {
                BookTotals self = own->totals;
                self.all_priced = true;
                local.add(self, -1.0);
            }
            const double fx = rate(ccy);
            result.add(local, fx);
            if (ccy == currency) {
                result.currency_gross = fx * local.gross;
            }
            if (sector_it != sectors_.end()) {
                const Sum& in_sector = sector_it->second[i];
                const bool own_sector = own_ccy && own->sector == sector;
                if (in_sector.symbols != (own_sector ? 1 : 0)) {
                    result.sector_gross +=
                        fx * (in_sector.totals.gross - (own_sector ? own->totals.gross : 0.0));
                }
            }
        }
        return result;
    }

private:
    // Running sums drift by rounding, in proportion to the largest value they have
    // held, so they are rebuilt every so often and whenever they have shrunk a lot.
    static constexpr std::size_t RESUM_INTERVAL = 4096;
    static constexpr double RESUM_SHRINKAGE = 1e4;

    struct Entry {
        SymbolExposure exposure;
        string sector;
        BookTotals totals;
    };
    struct Sum {
        BookTotals totals; // all_priced unused: `unpriced` counts instead
        int symbols{0};
        int unpriced{0};
        double peak{0.0}; // Largest gross since the last re-summation
    };

    void count(const Entry& entry, int sign) {
        const std::size_t i = currency_index(entry.exposure.currency);
        auto& sector = sectors_[entry.sector];
        for (Sum* sum : {&by_currency_[i], &sector[i]}) {
            sum->totals.add(entry.totals, sign);
            sum->symbols += sign;
            sum->unpriced += entry.totals.all_priced ? 0 : sign;
            if (sum->symbols == 0) {
                *sum = {};
            }
            sum->peak = std::max(sum->peak, sum->totals.gross);
            // Written to hold for NaN and infinity as well.
            imprecise_ = imprecise_ || !(sum->peak <= RESUM_SHRINKAGE * sum->totals.gross) ||
                         !std::isfinite(sum->totals.gross);
        }
    }

    void resum() {
        updates_ = 0;
        by_currency_ = {};
        sectors_.clear();
        for (const auto& [symbol, entry] : entries_) {
            count(entry, 1);
        }
        imprecise_ = false; // as good as it gets, even if the book itself overflows
    }

    std::unordered_map<string, Entry> entries_;
    std::array<Sum, CURRENCY_COUNT> by_currency_{};
    std::unordered_map<string, std::array<Sum, CURRENCY_COUNT>> sectors_;
    std::size_t updates_{0};
    bool imprecise_{false};
};

} // namespace finkit::risk
