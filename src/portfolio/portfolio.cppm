module;

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <optional>
#include <span>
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

// Fields of every record, stored contiguously. The views point into the parsed
// buffer, which must outlive the table and not be modified.
struct CsvTable {
    vector<string_view> fields;
    vector<std::size_t> record_ends; // index into fields, one past each record

    auto size() const -> std::size_t { return record_ends.size(); }
    auto operator[](std::size_t record) const -> std::span<const string_view> {
        const auto begin = record == 0 ? 0 : record_ends[record - 1];
        return std::span{fields}.subspan(begin, record_ends[record] - begin);
    }
};

auto read_file(const fs::path& path) -> string {
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        throw SnapshotError{"could not open portfolio snapshot " + path.string()};
    }
    // The size is only a hint: it is unavailable for pipes and may be stale.
    std::error_code ec;
    const auto size_hint = fs::file_size(path, ec);
    string buffer(ec ? 0 : static_cast<std::size_t>(size_hint) + 1, '\0');
    std::size_t used = 0;
    while (input) {
        if (used == buffer.size()) {
            buffer.resize(std::max<std::size_t>(buffer.size() * 2, 64 * 1024));
        }
        input.read(buffer.data() + used, static_cast<std::streamsize>(buffer.size() - used));
        used += static_cast<std::size_t>(input.gcount());
    }
    if (input.bad()) {
        throw SnapshotError{"could not read portfolio snapshot " + path.string()};
    }
    buffer.resize(used);
    return buffer;
}

// Parse RFC 4180 CSV in place: quoted fields are unescaped by compacting them
// within the buffer, so no field needs its own allocation.
auto parse_csv(string& buffer) -> CsvTable {
    CsvTable table;
    table.fields.reserve(COLUMNS_V1.size() * 64);
    const auto size = buffer.size();
    std::size_t pos = 0;

    auto finish_record = [&] {
        table.record_ends.push_back(table.fields.size());
    };

    while (pos < size) {
        if (buffer[pos] == '"') {
            const auto begin = ++pos;
            auto out = begin;
            while (true) {
                if (pos == size) {
                    throw SnapshotError{"unterminated quoted CSV field"};
                }
                const char ch = buffer[pos++];
                if (ch == '"') {
                    if (pos == size || buffer[pos] != '"') {
                        break;
                    }
                    ++pos; // doubled quote: keep one
                }
                buffer[out++] = ch;
            }
            table.fields.emplace_back(buffer.data() + begin, out - begin);
            if (pos < size && buffer[pos] != ',' && buffer[pos] != '\n' && buffer[pos] != '\r') {
                throw SnapshotError{"unexpected character after closing CSV quote"};
            }
        } else {
            const auto end = std::min(string_view{buffer}.find_first_of(",\n\r\"", pos), size);
            if (end < size && buffer[end] == '"') {
                throw SnapshotError{"unexpected quote in unquoted CSV field"};
            }
            table.fields.emplace_back(buffer.data() + pos, end - pos);
            pos = end;
        }

        if (pos == size) {
            finish_record(); // last record has no trailing newline
            break;
        }
        const char delimiter = buffer[pos++];
        if (delimiter == ',') {
            if (pos == size) {
                table.fields.emplace_back(); // trailing comma: one last empty field
                finish_record();
            }
            continue;
        }
        if (delimiter == '\r' && pos < size && buffer[pos] == '\n') {
            ++pos;
        }
        finish_record();
    }

    if (table.size() == 0) {
        throw SnapshotError{"portfolio snapshot is empty"};
    }
    return table;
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
        // Unsigned, so from_chars rejects a sign: "-001-01-01" is not a date.
        unsigned result = 0;
        auto begin = value.data() + offset;
        auto end = begin + length;
        auto [ptr, ec] = std::from_chars(begin, end, result);
        if (ec != std::errc{} || ptr != end) {
            fail();
        }
        return result;
    };
    auto date = std::chrono::year{static_cast<int>(parse_part(0, 4))} /
                std::chrono::month{parse_part(5, 2)} / std::chrono::day{parse_part(8, 2)};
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

auto require_value(string_view value, string_view column, std::size_t row) -> string_view {
    if (value.empty()) {
        throw SnapshotError{"row " + std::to_string(row) + ": missing " + string{column}};
    }
    return value;
}

auto parse_currency(string_view value, std::size_t row) -> Currency {
    auto currency = finkit::types::string_to_currency(string{value});
    if (!currency) {
        throw SnapshotError{"row " + std::to_string(row) + ": unsupported currency " +
                            string{value}};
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
    auto buffer = detail::read_file(path);
    const auto records = detail::parse_csv(buffer);
    const auto header = records[0];
    if (header.size() != COLUMNS_V1.size() ||
        !std::equal(header.begin(), header.end(), COLUMNS_V1.begin())) {
        throw SnapshotError{"portfolio snapshot header does not match schema version 1"};
    }
    if (records.size() == 1) {
        throw SnapshotError{"portfolio snapshot contains no holdings"};
    }

    vector<ExternalHoldingV1> holdings;
    holdings.reserve(records.size() - 1);
    using Key = std::pair<string_view, string_view>;
    optional<Key> previous_key;
    optional<std::chrono::year_month_day> snapshot_date;

    for (std::size_t index = 1; index < records.size(); ++index) {
        const auto row_number = index + 1;
        const auto row = records[index];
        if (row.size() != COLUMNS_V1.size()) {
            throw SnapshotError{"row " + std::to_string(row_number) + ": expected " +
                                std::to_string(COLUMNS_V1.size()) + " columns, found " +
                                std::to_string(row.size())};
        }
        if (row[0] != SCHEMA_VERSION_V1) {
            throw SnapshotError{"row " + std::to_string(row_number) +
                                ": unsupported schema version " + string{row[0]}};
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
                                ": unsupported account_type " + string{row[4]}};
        }();
        auto kind = [&] {
            if (row[5] == "security") {
                return HoldingKind::Security;
            }
            if (row[5] == "cash") {
                return HoldingKind::Cash;
            }
            throw SnapshotError{"row " + std::to_string(row_number) +
                                ": unsupported holding kind " + string{row[5]}};
        }();

        const Key key{detail::require_value(row[2], "account_id", row_number),
                      detail::require_value(row[6], "symbol", row_number)};
        // Accepted rows are strictly ascending, so only a row that is not above
        // its predecessor can be a duplicate, and binary search finds it.
        if (previous_key && key <= *previous_key) {
            auto key_of = [](const ExternalHoldingV1& h) {
                return Key{h.account_id, h.symbol};
            };
            if (std::ranges::binary_search(holdings, key, {}, key_of)) {
                throw SnapshotError{"row " + std::to_string(row_number) +
                                    ": duplicate account_id and symbol"};
            }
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
            .account_id = string{row[2]},
            .account_name = string{detail::require_value(row[3], "account_name", row_number)},
            .account_type = account_type,
            .kind = kind,
            .symbol = string{row[6]},
            .description = string{row[7]},
            .quantity = detail::parse_optional_number(row[8], "quantity", row_number),
            .price = detail::parse_optional_number(row[9], "price", row_number),
            .priced_as_of = detail::parse_optional_date(row[10], "priced_as_of", row_number),
            .market_value = detail::parse_number(row[11], "market_value", row_number),
            .currency = detail::parse_currency(
                detail::require_value(row[12], "currency", row_number), row_number),
            .total_cost = total_cost,
            .adjusted_cost = adjusted_cost,
            .cost_basis = cost_basis,
            .category = string{detail::require_value(row[16], "category", row_number)},
        });
    }

    return ExternalSnapshotV1{.as_of = *snapshot_date, .holdings = std::move(holdings)};
}

} // namespace finkit::portfolio
