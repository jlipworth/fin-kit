module;

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <istream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

export module finkit.portfolio;

import finkit.types;

export namespace finkit::portfolio {

using finkit::types::Currency;
using std::optional;
using std::string;
using std::string_view;
using std::vector;
namespace fs = std::filesystem;

inline constexpr string_view SCHEMA_VERSION_V1 = "1";
inline constexpr std::array<string_view, 17> COLUMNS_V1 = {
    "schema_version", "as_of",        "account_id",  "account_name", "account_type",
    "kind",           "symbol",       "description", "quantity",     "price",
    "priced_as_of",   "market_value", "currency",    "total_cost",   "adjusted_cost",
    "cost_basis",     "category",
};

enum class HoldingKind { Security, Cash };
enum class AccountType { Taxable, TaxFree };

struct ExternalHoldingV1 {
    std::chrono::year_month_day as_of;
    string account_id;
    string account_name;
    AccountType account_type;
    HoldingKind kind;
    string symbol;
    string description;
    optional<double> quantity;
    optional<double> price;
    optional<std::chrono::year_month_day> priced_as_of;
    double market_value;
    Currency currency;
    optional<double> total_cost;
    optional<double> adjusted_cost;
    optional<double> cost_basis;
    string category;
};

struct ExternalSnapshotV1 {
    std::chrono::year_month_day as_of;
    vector<ExternalHoldingV1> holdings;
};

class SnapshotError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

namespace detail {

using Record = vector<string>;

auto read_csv(std::istream& input) -> vector<Record> {
    vector<Record> records;
    Record record;
    string field;
    bool in_quotes = false;
    bool quote_closed = false;
    bool saw_anything = false;

    auto finish_field = [&] {
        record.push_back(std::move(field));
        field.clear();
        quote_closed = false;
    };
    auto finish_record = [&] {
        finish_field();
        records.push_back(std::move(record));
        record.clear();
    };

    char ch{};
    while (input.get(ch)) {
        saw_anything = true;
        if (in_quotes) {
            if (ch == '"') {
                if (input.peek() == '"') {
                    input.get(ch);
                    field.push_back('"');
                } else {
                    in_quotes = false;
                    quote_closed = true;
                }
            } else {
                field.push_back(ch);
            }
            continue;
        }

        if (quote_closed && ch != ',' && ch != '\n' && ch != '\r') {
            throw SnapshotError{"unexpected character after closing CSV quote"};
        }
        if (ch == '"') {
            if (!field.empty()) {
                throw SnapshotError{"unexpected quote in unquoted CSV field"};
            }
            in_quotes = true;
        } else if (ch == ',') {
            finish_field();
        } else if (ch == '\n') {
            finish_record();
        } else if (ch == '\r') {
            if (input.peek() == '\n') {
                input.get(ch);
            }
            finish_record();
        } else {
            field.push_back(ch);
        }
    }

    if (in_quotes) {
        throw SnapshotError{"unterminated quoted CSV field"};
    }
    if (!record.empty() || !field.empty() || quote_closed) {
        finish_record();
    }
    if (!saw_anything || records.empty()) {
        throw SnapshotError{"portfolio snapshot is empty"};
    }
    return records;
}

auto parse_date(string_view value, string_view column,
                std::size_t row) -> std::chrono::year_month_day {
    auto fail = [&] {
        throw SnapshotError{"row " + std::to_string(row) + ": invalid " + string{column} +
                            " date " + string{value}};
    };
    if (value.size() != 10 || value[4] != '-' || value[7] != '-') {
        fail();
    }

    auto parse_part = [&](std::size_t offset, std::size_t length) {
        int result = 0;
        auto begin = value.data() + offset;
        auto end = begin + length;
        auto [ptr, ec] = std::from_chars(begin, end, result);
        if (ec != std::errc{} || ptr != end) {
            fail();
        }
        return result;
    };
    auto date = std::chrono::year{parse_part(0, 4)} /
                std::chrono::month{static_cast<unsigned>(parse_part(5, 2))} /
                std::chrono::day{static_cast<unsigned>(parse_part(8, 2))};
    if (!date.ok()) {
        fail();
    }
    return date;
}

auto parse_optional_date(string_view value, string_view column,
                         std::size_t row) -> optional<std::chrono::year_month_day> {
    if (value.empty()) {
        return std::nullopt;
    }
    return parse_date(value, column, row);
}

auto parse_number(string_view value, string_view column, std::size_t row) -> double {
    double result = 0.0;
    auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (value.empty() || ec != std::errc{} || ptr != value.data() + value.size() ||
        !std::isfinite(result)) {
        throw SnapshotError{"row " + std::to_string(row) + ": invalid " + string{column} +
                            " number " + string{value}};
    }
    return result;
}

auto parse_optional_number(string_view value, string_view column,
                           std::size_t row) -> optional<double> {
    if (value.empty()) {
        return std::nullopt;
    }
    return parse_number(value, column, row);
}

auto require_value(const string& value, string_view column, std::size_t row) -> string {
    if (value.empty()) {
        throw SnapshotError{"row " + std::to_string(row) + ": missing " + string{column}};
    }
    return value;
}

auto parse_currency(const string& value, std::size_t row) -> Currency {
    auto currency = finkit::types::string_to_currency(value);
    if (!currency) {
        throw SnapshotError{"row " + std::to_string(row) + ": unsupported currency " + value};
    }
    return *currency;
}

auto same_optional_number(const optional<double>& lhs, const optional<double>& rhs) -> bool {
    if (lhs.has_value() != rhs.has_value()) {
        return false;
    }
    if (!lhs) {
        return true;
    }
    auto scale = std::max({1.0, std::abs(*lhs), std::abs(*rhs)});
    return std::abs(*lhs - *rhs) <= 1e-12 * scale;
}

} // namespace detail

auto load_external_snapshot_v1(const fs::path& path) -> ExternalSnapshotV1 {
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        throw SnapshotError{"could not open portfolio snapshot " + path.string()};
    }

    auto records = detail::read_csv(input);
    const auto& header = records.front();
    if (header.size() != COLUMNS_V1.size() ||
        !std::equal(header.begin(), header.end(), COLUMNS_V1.begin())) {
        throw SnapshotError{"portfolio snapshot header does not match schema version 1"};
    }
    if (records.size() == 1) {
        throw SnapshotError{"portfolio snapshot contains no holdings"};
    }

    vector<ExternalHoldingV1> holdings;
    holdings.reserve(records.size() - 1);
    std::set<std::pair<string, string>> keys;
    optional<std::pair<string, string>> previous_key;
    optional<std::chrono::year_month_day> snapshot_date;

    for (std::size_t index = 1; index < records.size(); ++index) {
        const auto row_number = index + 1;
        const auto& row = records[index];
        if (row.size() != COLUMNS_V1.size()) {
            throw SnapshotError{"row " + std::to_string(row_number) + ": expected " +
                                std::to_string(COLUMNS_V1.size()) + " columns, found " +
                                std::to_string(row.size())};
        }
        if (row[0] != SCHEMA_VERSION_V1) {
            throw SnapshotError{"row " + std::to_string(row_number) +
                                ": unsupported schema version " + row[0]};
        }

        auto as_of = detail::parse_date(row[1], "as_of", row_number);
        if (!snapshot_date) {
            snapshot_date = as_of;
        } else if (*snapshot_date != as_of) {
            throw SnapshotError{"row " + std::to_string(row_number) +
                                ": mixed as_of dates are not allowed"};
        }

        auto account_type = [&] {
            if (row[4] == "Taxable") {
                return AccountType::Taxable;
            }
            if (row[4] == "Tax-free") {
                return AccountType::TaxFree;
            }
            throw SnapshotError{"row " + std::to_string(row_number) +
                                ": unsupported account_type " + row[4]};
        }();
        auto kind = [&] {
            if (row[5] == "security") {
                return HoldingKind::Security;
            }
            if (row[5] == "cash") {
                return HoldingKind::Cash;
            }
            throw SnapshotError{"row " + std::to_string(row_number) +
                                ": unsupported holding kind " + row[5]};
        }();

        auto key = std::pair{detail::require_value(row[2], "account_id", row_number),
                             detail::require_value(row[6], "symbol", row_number)};
        if (!keys.insert(key).second) {
            throw SnapshotError{"row " + std::to_string(row_number) +
                                ": duplicate account_id and symbol"};
        }
        if (previous_key && key < *previous_key) {
            throw SnapshotError{"row " + std::to_string(row_number) +
                                ": holdings are not ordered by account_id and symbol"};
        }
        previous_key = key;

        auto total_cost = detail::parse_optional_number(row[13], "total_cost", row_number);
        auto adjusted_cost = detail::parse_optional_number(row[14], "adjusted_cost", row_number);
        auto cost_basis = detail::parse_optional_number(row[15], "cost_basis", row_number);
        auto expected_basis = adjusted_cost ? adjusted_cost : total_cost;
        if (!detail::same_optional_number(cost_basis, expected_basis)) {
            throw SnapshotError{"row " + std::to_string(row_number) +
                                ": cost_basis must equal adjusted_cost when present, "
                                "otherwise total_cost"};
        }

        holdings.push_back(ExternalHoldingV1{
            .as_of = as_of,
            .account_id = row[2],
            .account_name = detail::require_value(row[3], "account_name", row_number),
            .account_type = account_type,
            .kind = kind,
            .symbol = row[6],
            .description = row[7],
            .quantity = detail::parse_optional_number(row[8], "quantity", row_number),
            .price = detail::parse_optional_number(row[9], "price", row_number),
            .priced_as_of = detail::parse_optional_date(row[10], "priced_as_of", row_number),
            .market_value = detail::parse_number(row[11], "market_value", row_number),
            .currency = detail::parse_currency(
                detail::require_value(row[12], "currency", row_number), row_number),
            .total_cost = total_cost,
            .adjusted_cost = adjusted_cost,
            .cost_basis = cost_basis,
            .category = detail::require_value(row[16], "category", row_number),
        });
    }

    return ExternalSnapshotV1{.as_of = *snapshot_date, .holdings = std::move(holdings)};
}

} // namespace finkit::portfolio
