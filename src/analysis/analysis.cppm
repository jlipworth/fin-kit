module;

#include <optional>
#include <ql/quantlib.hpp>
#include <string>
#include <vector>

export module finkit.analysis;

import finkit.types;
import finkit.basis;

export namespace finkit::analysis {

using std::optional;
using std::string;
using std::vector;

namespace ql = QuantLib;

// Re-export types for convenience
using finkit::types::BasisResult;
using finkit::types::Bond;
using finkit::types::DeliverableBasket;
using finkit::types::DeliveryOptionValues;
using finkit::types::FuturesContract;
using finkit::types::RepoRate;
using finkit::types::TreasuryFuturesProduct;

// Treasury basis analytics live in finkit.basis; re-exported for existing callers
using finkit::basis::accrued_interest_at;
using finkit::basis::analyze_basket;
using finkit::basis::carry_cost;
using finkit::basis::conversion_factor;
using finkit::basis::gross_basis;
using finkit::basis::implied_repo_rate;
using finkit::basis::interim_coupon_income;
using finkit::basis::to_32nds;
using finkit::basis::value_delivery_options;

// ============================================================================
// QuantLib-based Bond Analytics
//
// Accrual starts at `issue_date` when given, otherwise at the last regular coupon
// date on or before settlement. Invalid inputs raise an exception.
// ============================================================================

/// Clean price of a Treasury from a discount curve
[[nodiscard]] auto price_bond(double coupon, const ql::Date& maturity, const ql::Date& settle_date,
                              const ql::Handle<ql::YieldTermStructure>& curve,
                              const ql::Date& issue_date = ql::Date()) -> double {
    const finkit::types::ScopedEvaluationDate evaluation_date(settle_date);
    auto bond =
        finkit::types::make_treasury_bond(coupon, maturity, issue_date, ql::Date(), settle_date);
    bond.setPricingEngine(ql::ext::make_shared<ql::DiscountingBondEngine>(curve));
    return bond.cleanPrice();
}

/// Calculate yield to maturity from a positive, finite clean price
[[nodiscard]] auto yield_from_price(double coupon, const ql::Date& maturity,
                                    const ql::Date& settle_date, double clean_price,
                                    const ql::Date& issue_date = ql::Date()) -> double {
    finkit::types::require_price(clean_price, "Bond clean price");
    const finkit::types::ScopedEvaluationDate evaluation_date(settle_date);
    const auto bond =
        finkit::types::make_treasury_bond(coupon, maturity, issue_date, ql::Date(), settle_date);
    return bond.yield(ql::Bond::Price(clean_price, ql::Bond::Price::Clean),
                      ql::ActualActual(ql::ActualActual::Bond), ql::Compounded, ql::Semiannual,
                      settle_date);
}

/// Calculate modified duration
[[nodiscard]] auto modified_duration(double coupon, const ql::Date& maturity,
                                     const ql::Date& settle_date, double yield,
                                     const ql::Date& issue_date = ql::Date()) -> double {
    const finkit::types::ScopedEvaluationDate evaluation_date(settle_date);
    const auto bond =
        finkit::types::make_treasury_bond(coupon, maturity, issue_date, ql::Date(), settle_date);
    return ql::BondFunctions::duration(bond, yield, ql::ActualActual(ql::ActualActual::Bond),
                                       ql::Compounded, ql::Semiannual, ql::Duration::Modified,
                                       settle_date);
}

} // namespace finkit::analysis
