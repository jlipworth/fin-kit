module;

#include <optional>
#include <ql/quantlib.hpp>
#include <string>
#include <vector>

export module finkit.curves;

import finkit.types;
import finkit.basis;
import finkit.bootstrap;

export namespace finkit::curves {

using std::optional;
using std::string;
using std::vector;

namespace ql = QuantLib;

// Re-export types for convenience
using finkit::types::CIPBasisResult;
using finkit::types::Currency;
using finkit::types::FXForward;
using finkit::types::FXSpot;
using finkit::types::FXSwap;
using finkit::types::G10BasisSnapshot;
using finkit::types::InterestRate;
using finkit::types::XCCYBasisSwap;

// Use types functions
using finkit::types::currency_to_string;
using finkit::types::g10_pairs;
using finkit::types::get_convention;
using finkit::types::string_to_currency;

// Re-export bootstrap functions for backward compatibility
using finkit::bootstrap::bootstrap_ois_curve;
using finkit::bootstrap::bootstrap_sofr_curve;
using finkit::bootstrap::discount_factor;
using finkit::bootstrap::forward_rate;
using finkit::bootstrap::zero_rate;

// CIP basis analytics live in finkit.basis; re-exported for existing callers
using finkit::basis::analyze_g10_basis;
using finkit::basis::calculate_cip_basis;
using finkit::basis::implied_funding_rate;

} // namespace finkit::curves
