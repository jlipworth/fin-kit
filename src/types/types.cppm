module;

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <ql/quantlib.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module finkit.types;

export namespace finkit::types {

using std::map;
using std::optional;
using std::string;
using std::vector;

namespace ql = QuantLib;

// ============================================================================
// Timestamp Types
// ============================================================================

using Timestamp = std::chrono::time_point<std::chrono::system_clock, std::chrono::nanoseconds>;

// ============================================================================
// Input Validation
//
// One rule per kind of input, shared by every calculation module. Market data structs
// default to 0.0 prices and null dates, which must be reported rather than priced.
// Fields for which the default is also a real value (a 0% rate, a flat forward) cannot
// be told apart from missing ones.
// ============================================================================

/// Throws std::invalid_argument naming `what` if the date is unset
void require_date(const ql::Date& date, std::string_view what) {
    if (date == ql::Date()) {
        throw std::invalid_argument(string(what) + " is not set");
    }
}

/// Finite and above zero. There is no upper bound or minimum: deeply discounted bonds and
/// high premiums are real prices.
[[nodiscard]] auto is_valid_price(double price) -> bool {
    return std::isfinite(price) && price > 0.0;
}

/// Throws std::invalid_argument naming `what` unless `is_valid_price(price)`
void require_price(double price, std::string_view what) {
    if (!is_valid_price(price)) {
        throw std::invalid_argument(string(what) + " must be a positive finite price, got " +
                                    std::to_string(price));
    }
}

/// Decimal rate between -10% and 50%. Wide enough for negative-rate regimes and for rates
/// well above the 20% peak of the early 1980s, but not for a missing futures price (0.0 implies
/// 100%), a rate passed as a price or a percentage passed as a decimal. False for NaN.
[[nodiscard]] auto is_plausible_rate(double rate) -> bool {
    return rate >= -0.10 && rate <= 0.50;
}

/// Throws std::invalid_argument naming `what` unless `is_plausible_rate(rate)`
void require_rate(double rate, std::string_view what) {
    if (!is_plausible_rate(rate)) {
        throw std::invalid_argument(string(what) + " must be a decimal between -10% and 50%, got " +
                                    std::to_string(rate));
    }
}

/// Finite with bid <= mid <= ask, so a mid without its bid and ask (both 0.0) is rejected
[[nodiscard]] auto is_ordered_quote(double bid, double mid, double ask) -> bool {
    return std::isfinite(bid) && std::isfinite(ask) && bid <= mid && mid <= ask;
}

// ============================================================================
// Currency and Index Types
// See: docs/modules/types.md
// ============================================================================

enum class Currency { USD, EUR, GBP, JPY, CHF, AUD, CAD, NZD, NOK, SEK };

enum class OvernightIndex {
    SOFR,   // USD - Secured Overnight Financing Rate
    ESTR,   // EUR - Euro Short-Term Rate (was EONIA)
    SONIA,  // GBP - Sterling Overnight Index Average
    TONAR,  // JPY - Tokyo Overnight Average Rate
    SARON,  // CHF - Swiss Average Rate Overnight
    AONIA,  // AUD - RBA Interbank Overnight Cash Rate
    CORRA,  // CAD - Canadian Overnight Repo Rate Average
    NZONIA, // NZD - Official Cash Rate
    NOWA,   // NOK - Norwegian Overnight Weighted Average
    SWESTR  // SEK - Swedish krona Short Term Rate
};

/// Build the QuantLib index for an overnight rate.
/// This is the single source of truth for each index's fixing calendar and day
/// count; `get_convention()` derives both from here. Throws on an unknown index
/// rather than substituting another currency's rate.
[[nodiscard]] auto make_overnight_index(OvernightIndex index,
                                        const ql::Handle<ql::YieldTermStructure>& curve = {})
    -> ql::ext::shared_ptr<ql::OvernightIndex> {
    switch (index) {
    case OvernightIndex::SOFR:
        return ql::ext::make_shared<ql::Sofr>(curve);
    case OvernightIndex::ESTR:
        return ql::ext::make_shared<ql::Estr>(curve);
    case OvernightIndex::SONIA:
        return ql::ext::make_shared<ql::Sonia>(curve);
    case OvernightIndex::TONAR:
        return ql::ext::make_shared<ql::Tonar>(curve);
    case OvernightIndex::SARON:
        return ql::ext::make_shared<ql::Saron>(curve);
    case OvernightIndex::AONIA:
        return ql::ext::make_shared<ql::Aonia>(curve);
    case OvernightIndex::CORRA:
        return ql::ext::make_shared<ql::Corra>(curve);
    case OvernightIndex::NZONIA:
        return ql::ext::make_shared<ql::Nzocr>(curve);
    case OvernightIndex::NOWA:
        // QuantLib has no NOWA class. Norges Bank publishes NOWA on ACT/365
        // (unlike NIBOR, which is ACT/360).
        return ql::ext::make_shared<ql::OvernightIndex>("NOWA", 0, ql::NOKCurrency(), ql::Norway(),
                                                        ql::Actual365Fixed(), curve);
    case OvernightIndex::SWESTR:
        return ql::ext::make_shared<ql::Swestr>(curve);
    }
    throw std::invalid_argument("Unknown overnight index");
}

/// Market conventions for a currency's FX and OIS markets
struct CurrencyConvention {
    Currency currency{Currency::USD};
    OvernightIndex ois_index{OvernightIndex::SOFR};
    ql::DayCounter day_count;   // Overnight index / OIS day count
    int spot_lag{2};            // FX spot lag: T+1 for CAD, T+2 for others
    double pip_size{0.0001};    // As the quote currency: 0.01 for JPY; see fx_pip_size()
    int ois_settlement_days{2}; // OIS effective-date lag: 0 GBP, 1 AUD and CAD, 2 others
    ql::Calendar calendar;      // Overnight index fixing calendar
};

/// Get market convention for a currency
[[nodiscard]] auto get_convention(Currency ccy) -> const CurrencyConvention& {
    static const auto conventions = [] {
        const auto make = [](Currency currency, OvernightIndex index, int spot_lag, double pip_size,
                             int ois_settlement_days) {
            const auto ql_index = make_overnight_index(index);
            return CurrencyConvention{
                .currency = currency,
                .ois_index = index,
                .day_count = ql_index->dayCounter(),
                .spot_lag = spot_lag,
                .pip_size = pip_size,
                .ois_settlement_days = ois_settlement_days,
                .calendar = ql_index->fixingCalendar(),
            };
        };
        // Ordered as the Currency enum
        return std::array{
            make(Currency::USD, OvernightIndex::SOFR, 2, 0.0001, 2),
            make(Currency::EUR, OvernightIndex::ESTR, 2, 0.0001, 2),
            make(Currency::GBP, OvernightIndex::SONIA, 2, 0.0001, 0),
            make(Currency::JPY, OvernightIndex::TONAR, 2, 0.01, 2),
            make(Currency::CHF, OvernightIndex::SARON, 2, 0.0001, 2),
            // AFMA Interest Rate Derivative Conventions (June 2025), 5.2: "The Start Date for
            // Domestic Swaps is the next business day after dealing"
            make(Currency::AUD, OvernightIndex::AONIA, 2, 0.0001, 1),
            // The CORRA OIS lag is unconfirmed: T+1 follows QuantLib, but published broker
            // terms say T+0 and Bank of Canada working group terms T+2
            make(Currency::CAD, OvernightIndex::CORRA, 1, 0.0001, 1),
            make(Currency::NZD, OvernightIndex::NZONIA, 2, 0.0001, 2),
            make(Currency::NOK, OvernightIndex::NOWA, 2, 0.0001, 2),
            make(Currency::SEK, OvernightIndex::SWESTR, 2, 0.0001, 2),
        };
    }();
    const auto index = static_cast<std::size_t>(ccy);
    if (index >= conventions.size()) {
        throw std::invalid_argument("Unknown currency");
    }
    return conventions[index];
}

/// Size of one pip of `base``quote`, in units of `quote` per unit of `base`.
///
/// 0.0001 for most pairs and 0.01 when JPY is the quote currency. With JPY as the base, as in
/// `g10_pairs()`, one yen is worth so little that the pip is 0.000001 (0.0001 USD per 100
/// yen), the unit of the CME yen future, whose tick is half of it. USDJPY points are not
/// JPYUSD points in another unit: invert the outright rates instead of rescaling them.
[[nodiscard]] auto fx_pip_size(Currency base, Currency quote) -> double {
    if (base == Currency::JPY && quote != Currency::JPY) {
        return 0.000001;
    }
    return get_convention(quote).pip_size;
}

// ============================================================================
// QuantLib Helpers
// ============================================================================

/// Sets the global QuantLib evaluation date for the current scope and restores
/// the previous one on exit, including when an exception unwinds. If an observer rejects
/// the new date, the constructor restores the previous one before rethrowing.
///
/// Throws std::invalid_argument for an unset `target`, which QuantLib would read as today.
/// A previously unset (floating "today") date is restored as unset instead of
/// being pinned. The setting is process-wide, so concurrent pricing still needs
/// external synchronization.
class ScopedEvaluationDate {
public:
    explicit ScopedEvaluationDate(const ql::Date& target)
        : previous_(ql::Settings::instance().evaluationDate().value()) {
        require_date(target, "Settlement or valuation date");
        // Writing notifies every live QuantLib observer, so skip no-op writes
        if (previous_ == target) {
            return;
        }
        try {
            ql::Settings::instance().evaluationDate() = target;
        } catch (...) {
            // The destructor of a partially constructed guard never runs
            restore();
            throw;
        }
    }

    ~ScopedEvaluationDate() { restore(); }

    ScopedEvaluationDate(const ScopedEvaluationDate&) = delete;
    auto operator=(const ScopedEvaluationDate&) -> ScopedEvaluationDate& = delete;
    ScopedEvaluationDate(ScopedEvaluationDate&&) = delete;
    auto operator=(ScopedEvaluationDate&&) -> ScopedEvaluationDate& = delete;

private:
    void restore() noexcept {
        try {
            if (ql::Settings::instance().evaluationDate().value() != previous_) {
                ql::Settings::instance().evaluationDate() = previous_;
            }
        } catch (...) { // NOLINT(bugprone-empty-catch)
            // The date is stored before observers are notified, so it is restored even
            // if one of them fails to update.
        }
    }

    ql::Date previous_;
};

/// Limits an index's stored fixings to those before `cutoff` for the current scope and
/// restores the full history on exit, including when an exception unwinds.
///
/// Overnight rates are published after the day they apply to, so a fixing for the pricing
/// date or later is look-ahead, but QuantLib uses one whenever it is stored. `overrides`
/// are merged over the stored fixings; those on or after `cutoff` are ignored. Throws
/// std::invalid_argument if an override is not on a fixing date of the index.
///
/// QuantLib keeps fixings in a process-wide store shared by every instance of the index,
/// so concurrent pricing still needs external synchronization.
class ScopedIndexFixings {
public:
    ScopedIndexFixings(const ql::Index& index, const ql::Date& cutoff,
                       const map<ql::Date, double>& overrides = {})
        : name_(index.name()) {
        // Replacing the history notifies every observer of the index, so skip no-op writes
        const auto& stored = index.timeSeries();
        const bool hides_fixings = !stored.empty() && stored.lastDate() >= cutoff;
        const bool has_overrides = !overrides.empty() && overrides.begin()->first < cutoff;
        if (!hides_fixings && !has_overrides) {
            return;
        }

        ql::TimeSeries<ql::Real> known;
        for (const auto& [date, rate] : stored) {
            if (date < cutoff) {
                known[date] = rate;
            }
        }
        for (const auto& [date, rate] : overrides) {
            if (date >= cutoff) {
                break;
            }
            if (!index.isValidFixingDate(date)) {
                throw std::invalid_argument(name_ + " has no fixing on a non-business day");
            }
            known[date] = rate;
        }
        history_ = stored;
        try {
            replace_history(std::move(known));
        } catch (...) {
            // The destructor of a partially constructed guard never runs
            restore();
            throw;
        }
    }

    ~ScopedIndexFixings() { restore(); }

    ScopedIndexFixings(const ScopedIndexFixings&) = delete;
    auto operator=(const ScopedIndexFixings&) -> ScopedIndexFixings& = delete;
    ScopedIndexFixings(ScopedIndexFixings&&) = delete;
    auto operator=(ScopedIndexFixings&&) -> ScopedIndexFixings& = delete;

private:
    /// setHistory() notifies observers before it writes. Defer that, so they see the new
    /// fixings and one that throws cannot prevent the write.
    void replace_history(ql::TimeSeries<ql::Real> history) const {
        auto& updates = ql::ObservableSettings::instance();
        const bool defer = updates.updatesEnabled();
        if (defer) {
            updates.disableUpdates(true);
        }
        QL_DEPRECATED_DISABLE_WARNING // Index offers no exact replacement
        ql::IndexManager::instance()
            .setHistory(name_, std::move(history));
        QL_DEPRECATED_ENABLE_WARNING
        if (defer) {
            updates.enableUpdates();
        }
    }

    void restore() noexcept {
        if (!history_) {
            return;
        }
        try {
            replace_history(std::move(*history_));
        } catch (...) { // NOLINT(bugprone-empty-catch)
            // Only the deferred notification can fail, after the fixings are restored
        }
        history_.reset();
    }

    string name_;
    optional<ql::TimeSeries<ql::Real>> history_; // Set only while the store is modified
};

/// Build a semiannual ACT/ACT Treasury note/bond (100 face, unadjusted dates).
///
/// Coupon dates roll backward from maturity, sticking to month-end when the
/// maturity is a month-end. Accrual starts at `issue_date`; if that is unset, it
/// starts at the last regular coupon date on or before `as_of`.
/// `first_coupon_date` is honored when it lies between issue and maturity, which
/// is what distinguishes a long first coupon from a short one. It is ignored without an
/// `issue_date`, since the synthesized accrual start is always a regular coupon date.
/// A payment date moved off a weekend or holiday is read as the regular coupon date it pays:
/// Treasuries accrue between unadjusted dates.
/// Throws if the bond has matured by `as_of`, or if neither `issue_date` nor `as_of` is
/// set.
[[nodiscard]] auto make_treasury_bond(double coupon, const ql::Date& maturity,
                                      const ql::Date& issue_date, const ql::Date& first_coupon_date,
                                      const ql::Date& as_of) -> ql::FixedRateBond {
    const ql::Date unset;
    if (maturity == unset) {
        throw std::invalid_argument("Treasury bond requires a maturity date");
    }
    if (as_of != unset && as_of >= maturity) {
        throw std::invalid_argument("Treasury bond has matured");
    }

    const bool end_of_month = ql::Date::isEndOfMonth(maturity);
    // Settlement and payment dates are taken as given, not business-day adjusted
    const ql::Calendar calendar = ql::NullCalendar();

    ql::Date effective = issue_date;
    if (issue_date == unset) {
        if (as_of == unset) {
            throw std::invalid_argument("Treasury bond requires an issue date or an as-of date");
        }
        int months = 0;
        do {
            months += 6;
            effective =
                calendar.advance(maturity, -months, ql::Months, ql::Unadjusted, end_of_month);
        } while (effective > as_of);
    }

    ql::Date first_coupon = first_coupon_date;
    if (issue_date != unset && first_coupon != unset && first_coupon < maturity) {
        ql::Date regular = maturity;
        for (int months = 6; regular > first_coupon; months += 6) {
            regular = calendar.advance(maturity, -months, ql::Months, ql::Unadjusted, end_of_month);
        }
        // Coupons are paid over Fedwire
        const ql::Calendar payments = ql::UnitedStates(ql::UnitedStates::FederalReserve);
        if (payments.adjust(regular, ql::Following) == first_coupon) {
            first_coupon = regular;
        }
    }
    const bool has_first_coupon = issue_date != unset && first_coupon != unset &&
                                  first_coupon > issue_date && first_coupon < maturity;

    ql::Schedule schedule(effective, maturity, ql::Period(ql::Semiannual), calendar, ql::Unadjusted,
                          ql::Unadjusted, ql::DateGeneration::Backward, end_of_month,
                          has_first_coupon ? first_coupon : unset);

    return ql::FixedRateBond(0, 100.0, schedule, vector<double>{coupon},
                             ql::ActualActual(ql::ActualActual::Bond), ql::Unadjusted, 100.0);
}

// ============================================================================
// Asset Classes
// ============================================================================

enum class AssetClass { Equity, Bond, Future, FX, Option, Swap, ETF, Index, Commodity, Crypto };

// ============================================================================
// Currency Utilities
// ============================================================================

[[nodiscard]] auto g10_pairs() -> vector<std::pair<Currency, Currency>> {
    return {
        {Currency::EUR, Currency::USD}, {Currency::GBP, Currency::USD},
        {Currency::JPY, Currency::USD}, {Currency::CHF, Currency::USD},
        {Currency::AUD, Currency::USD}, {Currency::CAD, Currency::USD},
        {Currency::NZD, Currency::USD}, {Currency::NOK, Currency::USD},
        {Currency::SEK, Currency::USD},
    };
}

[[nodiscard]] auto currency_to_string(Currency ccy) -> string {
    switch (ccy) {
    case Currency::USD:
        return "USD";
    case Currency::EUR:
        return "EUR";
    case Currency::GBP:
        return "GBP";
    case Currency::JPY:
        return "JPY";
    case Currency::CHF:
        return "CHF";
    case Currency::AUD:
        return "AUD";
    case Currency::CAD:
        return "CAD";
    case Currency::NZD:
        return "NZD";
    case Currency::NOK:
        return "NOK";
    case Currency::SEK:
        return "SEK";
    }
    return "???";
}

[[nodiscard]] auto string_to_currency(std::string_view s) -> optional<Currency> {
    static constexpr std::array<std::pair<std::string_view, Currency>, 10> currencies{{
        {"USD", Currency::USD},
        {"EUR", Currency::EUR},
        {"GBP", Currency::GBP},
        {"JPY", Currency::JPY},
        {"CHF", Currency::CHF},
        {"AUD", Currency::AUD},
        {"CAD", Currency::CAD},
        {"NZD", Currency::NZD},
        {"NOK", Currency::NOK},
        {"SEK", Currency::SEK},
    }};
    for (const auto& [code, currency] : currencies) {
        if (code == s) {
            return currency;
        }
    }
    return std::nullopt;
}

// ============================================================================
// FX Types
// See: docs/modules/types.md
// ============================================================================

struct FXSpot {
    Currency base{Currency::USD};  // e.g., EUR
    Currency quote{Currency::USD}; // e.g., USD (EURUSD)
    double mid{0.0};
    double bid{0.0};
    double ask{0.0};
    ql::Date spot_date; // Settlement date (typically T+2)
    ql::Date as_of;     // Quote timestamp
};

struct FXForward {
    Currency base{Currency::USD};
    Currency quote{Currency::USD};
    string tenor; // ON, TN, SN, 1W, 1M, 3M, 6M, 1Y, etc.

    double forward_points_mid{0.0}; // In pips
    double forward_points_bid{0.0};
    double forward_points_ask{0.0};

    double outright_mid{0.0}; // Spot + points
    double outright_bid{0.0};
    double outright_ask{0.0};

    ql::Date value_date;        // Forward settlement
    double spot_reference{0.0}; // Spot rate used for points
};

struct FXSwap {
    Currency base{Currency::USD};
    Currency quote{Currency::USD};
    double spot_rate{0.0};
    double forward_points{0.0}; // In pips, as in FXForward; see fx_pip_size()
    ql::Date near_date;         // Near leg (typically spot)
    ql::Date far_date;          // Far leg
    string tenor;               // As in FXForward, e.g. "3M"
};

// ============================================================================
// Interest Rate Types
// ============================================================================

struct InterestRate {
    Currency currency{Currency::USD};
    string tenor;
    double rate_mid{0.0};
    double rate_bid{0.0};
    double rate_ask{0.0};
    ql::DayCounter day_count; // Empty: the currency's standard convention
    enum class Type { OIS, Repo, Deposit, LIBOR } rate_type{Type::OIS};
    ql::Date as_of;
};

struct XCCYBasisSwap {
    Currency base{Currency::USD};   // Non-USD leg
    Currency quote{Currency::USD};  // USD leg
    string tenor;                   // 1Y, 2Y, 5Y, 10Y, 30Y
    double basis_spread{0.0};       // Spread in bps
    bool spread_on_base_leg{false}; // True if spread on non-USD leg
    string base_float_index;        // e.g., "ESTR"
    string quote_float_index;       // e.g., "SOFR"
};

// ============================================================================
// SOFR Curve Types
// See: docs/modules/bootstrap.md
// ============================================================================

struct SOFRFixing {
    // Business day the rate applies to (the NY Fed's "effective date"), not the next
    // business day, on which it is published
    ql::Date fixing_date;
    double rate{0.0}; // Overnight rate (e.g., 0.053 for 5.3%)
};

enum class SOFRFuturesType { SR1, SR3 };

struct SOFRFuture {
    string contract_code; // e.g., "SFRZ4"
    SOFRFuturesType type{SOFRFuturesType::SR3};
    double price{0.0};        // Quote (100 - rate)
    double implied_rate{0.0}; // 100 - price
    ql::Date reference_start; // Start of averaging period
    ql::Date reference_end;   // End of averaging period
    ql::Date last_trade_date;
    optional<double> convexity_adj; // Futures vs forward adjustment
};

struct OISQuote {
    string tenor;     // e.g., "1Y", "5Y", "10Y"
    double rate{0.0}; // Quoted fixed rate
    ql::Date as_of;
    ql::Date effective_date; // Swap start
    ql::Date maturity_date;  // Swap end
};

struct FOMCMeeting {
    ql::Date meeting_date;
    bool has_press_conference{false};
    optional<double> implied_move; // Market-implied rate change
};

// ============================================================================
// Curve Construction Types
// ============================================================================

struct CurveConfig {
    enum class Interpolation { Linear, LogLinear, Cubic, MonotonicCubic };
    enum class InterpolationVariable { ZeroRates, DiscountFactors, ForwardRates };

    Interpolation interpolation{Interpolation::LogLinear};
    InterpolationVariable variable{InterpolationVariable::DiscountFactors};
    ql::DayCounter day_count{ql::Actual360()};
    ql::Compounding compounding{ql::Continuous};
};

struct BootstrapResult {
    ql::ext::shared_ptr<ql::YieldTermStructure> curve;
    vector<ql::Date> pillar_dates;
    vector<double> zero_rates;
    vector<double> discount_factors;
    vector<double> forward_rates; // Instantaneous forward at pillars
    bool success{false};
    string error_message;
};

// ============================================================================
// Bond Types
// See: docs/modules/types.md
// ============================================================================

struct Bond {
    // Identifiers
    string cusip; // 9-character CUSIP
    string isin;  // 12-character ISIN (optional)

    // Static data (from reference)
    double coupon{0.0};         // Annual coupon rate (e.g., 0.04375)
    ql::Date maturity;          // Maturity date
    ql::Date issue_date;        // Dated date: when interest starts to accrue
    ql::Date first_coupon_date; // First coupon date, nominal or moved to a business day

    // Market data (point-in-time)
    double clean_price{0.0};      // Quoted price (excludes accrued)
    double accrued_interest{0.0}; // Accrued interest per 100 face

    // Calculated (optional, for caching)
    optional<double> dirty_price; // clean + accrued
    optional<double> yield_to_maturity;
    optional<double> modified_duration;
    optional<double> convexity;

    // Computed dirty price if not cached
    auto full_price() const -> double {
        return dirty_price.value_or(clean_price + accrued_interest);
    }
};

// ============================================================================
// Futures Types
// ============================================================================

enum class TreasuryFuturesProduct {
    TU, // 2-Year Note ($200k notional)
    FV, // 5-Year Note ($100k notional)
    TY, // 10-Year Note ($100k notional)
    TN, // Ultra 10-Year ($100k notional)
    US, // 30-Year Bond ($100k notional)
    WN  // Ultra Bond ($100k notional)
};

struct FuturesContract {
    // Identifiers
    string code; // e.g., "TYH5" for 10Y Mar 2025
    TreasuryFuturesProduct product{TreasuryFuturesProduct::TY};

    // Market data
    double price{0.0}; // Futures price (in 32nds decimal)

    // Contract specifications
    ql::Date first_delivery;      // First day of delivery month
    ql::Date last_delivery;       // Last delivery day
    ql::Date last_trade;          // Last trading day
    double notional{0.0};         // $100,000 or $200,000
    double tick_size{1.0 / 32.0}; // Minimum price increment

    // Deliverable grade specifications (remaining maturity in years, to the nearest month).
    // 0.0 means no limit, as does a maximum above 100.
    double min_maturity_years{0.0}; // e.g., 6.5 for TY
    double max_maturity_years{0.0}; // e.g., 10.0 for TY
};

// ============================================================================
// Repo Types
// ============================================================================

struct RepoRate {
    ql::Date as_of;
    double gc_rate{0.0};           // General collateral rate
    optional<double> special_rate; // Issue-specific (if on special)
    double term_days{0.0};         // Term of repo (days to delivery)
    double haircut{0.02};          // Typical 2% haircut
};

// ============================================================================
// Basis Analysis Types
// See: docs/modules/basis.md
// ============================================================================

struct BasisResult {
    // Identifiers
    string cusip;
    string futures_code;

    // Conversion factor (CME 6% yield assumption), to four decimals as published
    double conversion_factor{0.0};

    // Basis measures (in 32nds for standard quoting)
    double gross_basis{0.0};       // Cash - (Futures x CF)
    double net_basis{0.0};         // Gross basis - Carry (BNOC)
    double gross_basis_32nds{0.0}; // Gross basis in 32nds
    double net_basis_32nds{0.0};   // Net basis in 32nds

    // Repo and carry
    double implied_repo{0.0};  // Break-even financing rate (ACT/360), independent of repo_rate
    double carry{0.0};         // Coupon carry minus financing to delivery
    double coupon_income{0.0}; // Interim coupons, reinvested to delivery at repo_rate

    // Invoice calculation
    double invoice_price{0.0}; // Futures x CF + Accrued at delivery

    // CTD determination
    bool is_ctd{false}; // Cheapest to deliver flag
    int ctd_rank{0};    // Rank by net basis (1 = CTD)

    // Risk metrics
    optional<double> basis_dv01;  // DV01 of basis position
    optional<double> hedge_ratio; // Futures contracts per $1M face of the cash bond
};

struct DeliverableBasket {
    FuturesContract futures;
    ql::Date settle_date;
    ql::Date analysis_date;
    double repo_rate{0.0};

    vector<BasisResult> bonds;
    optional<string> ctd_cusip;
    vector<string> skipped_cusips; // Not analyzable: matured by delivery or bad inputs

    // CTD summary in 32nds (for convenient access)
    double ctd_gross_basis_32nds{0.0};
    double ctd_net_basis_32nds{0.0};
    double ctd_implied_repo{0.0};

    // Summary statistics (0.0 when no bond could be analyzed)
    double avg_net_basis{0.0};
    double min_net_basis{0.0};
    double max_net_basis{0.0};
};

// ============================================================================
// CIP Basis Types
// See: docs/modules/basis.md
// ============================================================================

struct CIPBasisResult {
    Currency base{Currency::USD};
    Currency quote{Currency::USD};
    string tenor;
    ql::Date start_date;
    ql::Date end_date;
    double year_fraction{0.0}; // On the quote rate's day count

    // Input rates used
    double fx_spot{0.0};
    double fx_forward{0.0};
    double rate_base{0.0};  // OIS rate in base currency
    double rate_quote{0.0}; // OIS rate in quote currency

    // CIP calculation
    double theoretical_forward{0.0}; // F = S x (1 + r_q x t) / (1 + r_b x t)
    double cip_basis_bps{0.0};       // (Implied_r - Actual_r) x 10000
    double annualized_basis{0.0};

    // Transaction cost analysis
    double basis_bid{0.0};           // > 0: borrow quote, lend base is profitable
    double basis_ask{0.0};           // < 0: borrow base, lend quote is profitable
    double round_trip_cost_bps{0.0}; // Bid-ask spread in bps

    // Arbitrage analysis
    double arb_pnl_per_million{0.0}; // P&L per 1M quote notional over the tenor
    bool is_exploitable{false};      // After transaction costs
    string arb_direction;            // "borrow_quote_lend_base", its reverse, or "none"

    // False when the inputs cannot define a basis (all measures are then 0.0)
    bool is_valid{false};
};

struct G10BasisSnapshot {
    ql::Date as_of;
    string tenor;
    vector<CIPBasisResult> basis_by_pair;

    // Summary
    optional<string> richest_pair;  // Most positive basis
    optional<string> cheapest_pair; // Most negative basis
    double avg_basis_bps{0.0};
    double basis_dispersion{0.0}; // Std dev of basis
};

// ============================================================================
// Option Types (Stub for future)
// ============================================================================

struct OptionQuote {
    string underlying;
    double strike{0.0};
    ql::Date expiry;
    enum class Type { Call, Put } option_type{Type::Call};
    double bid{0.0};
    double ask{0.0};
    double mid{0.0};
    optional<double> implied_vol;
    optional<double> delta;
    ql::Date as_of;
};

struct VolSurface {
    string underlying;
    ql::Date as_of;
    vector<ql::Date> expiries;
    vector<double> strikes;
    vector<vector<double>> vols; // vols[expiry_idx][strike_idx]
};

// ============================================================================
// Delivery Option Types
// ============================================================================

struct DeliveryOptionValues {
    double quality_option{0.0}; // Switch/quality option value
    double timing_option{0.0};  // Delivery timing option
    double eom_option{0.0};     // End-of-month option
    double total{0.0};          // Sum of all options
};

} // namespace finkit::types
