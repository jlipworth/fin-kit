#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

import finkit.portfolio;
import finkit.types;

namespace {

using namespace finkit::portfolio;
namespace fs = std::filesystem;

constexpr auto HEADER =
    "schema_version,as_of,account_id,account_name,account_type,kind,symbol,description,"
    "quantity,price,priced_as_of,market_value,currency,total_cost,adjusted_cost,"
    "cost_basis,category\n";

// Unique directory, removed with its contents at end of scope.
class TempDir {
public:
    TempDir() {
        auto pattern = (fs::temp_directory_path() / "finkit-portfolio-XXXXXX").string();
        if (mkdtemp(pattern.data()) == nullptr) {
            throw std::runtime_error{"could not create temporary directory"};
        }
        path_ = pattern;
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    auto path() const -> const fs::path& { return path_; }

private:
    fs::path path_;
};

auto load_contents(std::string_view contents) -> ExternalSnapshotV1 {
    TempDir dir;
    auto path = dir.path() / "snapshot.csv";
    std::ofstream{path, std::ios::binary} << contents;
    return load_external_snapshot_v1(path);
}

auto load_rows(const std::string& rows) -> ExternalSnapshotV1 {
    return load_contents(HEADER + rows);
}

// The error message from loading `contents`, or "" if it loads.
auto error_for(std::string_view contents) -> std::string {
    try {
        load_contents(contents);
    } catch (const SnapshotError& e) {
        return e.what();
    }
    return "";
}

auto cash_row(const std::string& account_id,
              const std::string& description = "Cash") -> std::string {
    return "1,2026-07-31," + account_id + ",Account,Taxable,cash,$CASH.USD," + description +
           ",,,,5.00,USD,,,,Cash";
}

TEST(PortfolioSnapshotTest, LoadsSyntheticPortfolioFeedV1) {
    auto path = fs::path{FINKIT_PORTFOLIO_FIXTURE_DIR} / "portfolio-feed-finkit-v1.csv";
    auto snapshot = load_external_snapshot_v1(path);

    EXPECT_TRUE(snapshot.as_of.ok());
    EXPECT_EQ(snapshot.holdings.size(), 10);
    EXPECT_EQ(snapshot.holdings.front().account_id, "1001");
    EXPECT_EQ(snapshot.holdings.front().account_type, AccountType::Taxable);
    EXPECT_EQ(snapshot.holdings.front().kind, HoldingKind::Cash);
    EXPECT_EQ(snapshot.holdings.front().currency, finkit::types::Currency::USD);
    EXPECT_EQ(snapshot.holdings.back().account_id, "2001");
    EXPECT_EQ(snapshot.holdings.back().kind, HoldingKind::Security);
}

TEST(PortfolioSnapshotTest, PreservesTotalAdjustedAndEffectiveCost) {
    auto path = fs::path{FINKIT_PORTFOLIO_FIXTURE_DIR} / "portfolio-feed-finkit-v1.csv";
    auto snapshot = load_external_snapshot_v1(path);
    auto holding =
        std::find_if(snapshot.holdings.begin(), snapshot.holdings.end(), [](const auto& row) {
            return row.account_id == "1001" && row.symbol == "000000AA1";
        });

    ASSERT_NE(holding, snapshot.holdings.end());
    ASSERT_TRUE(holding->total_cost);
    ASSERT_TRUE(holding->adjusted_cost);
    ASSERT_TRUE(holding->cost_basis);
    EXPECT_DOUBLE_EQ(*holding->total_cost, 24100.00);
    EXPECT_DOUBLE_EQ(*holding->adjusted_cost, 24380.25);
    EXPECT_DOUBLE_EQ(*holding->cost_basis, 24380.25);
}

TEST(PortfolioSnapshotTest, ParsesQuotedFieldsAndExplicitCash) {
    auto snapshot =
        load_rows("1,2026-07-31,A1,Account,Tax-free,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n"
                  "1,2026-07-31,A1,Account,Tax-free,security,SPY,\"ETF, quoted\",2,10.00,"
                  "2026-07-30,20.00,USD,15.00,16.00,16.00,Long US Beta\n");

    ASSERT_EQ(snapshot.holdings.size(), 2);
    EXPECT_EQ(snapshot.holdings[0].kind, HoldingKind::Cash);
    EXPECT_FALSE(snapshot.holdings[0].quantity);
    EXPECT_EQ(snapshot.holdings[1].description, "ETF, quoted");
}

TEST(PortfolioSnapshotTest, RejectsUnknownSchemaVersion) {
    auto rows = std::string{"2,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,"
                            "5.00,USD,,,,Cash\n"};
    EXPECT_THROW(load_rows(rows), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsHeaderDrift) {
    EXPECT_THROW(load_contents("schema_version,as_of,account_id\n"), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsMixedDates) {
    auto rows =
        std::string{"1,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n"
                    "1,2026-07-30,A2,Account,Taxable,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n"};
    EXPECT_THROW(load_rows(rows), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsMalformedDates) {
    for (std::string date : {"-001-01-01", "+001-01-01", "2026--1-01", "2026-01--1", "2026-1-001",
                             " 026-01-01", "2026-02-30", "2026-13-01", "2026/07/31", ""}) {
        auto row = "1," + date + ",A1,Account,Taxable,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n";
        EXPECT_EQ(error_for(HEADER + row), "row 2: invalid as_of date " + date);
    }
}

TEST(PortfolioSnapshotTest, RejectsDuplicateAccountSymbol) {
    auto rows =
        std::string{"1,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n"
                    "1,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,6.00,USD,,,,Cash\n"};
    EXPECT_THROW(load_rows(rows), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsRowsOutsideContractOrder) {
    auto rows =
        std::string{"1,2026-07-31,A2,Account,Taxable,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n"
                    "1,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,6.00,USD,,,,Cash\n"};
    EXPECT_THROW(load_rows(rows), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsUnsupportedCurrency) {
    auto rows = std::string{"1,2026-07-31,A1,Account,Taxable,cash,$CASH.BRL,Cash,,,,"
                            "5.00,BRL,,,,Cash\n"};
    EXPECT_THROW(load_rows(rows), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsInvalidNumbers) {
    auto rows = std::string{"1,2026-07-31,A1,Account,Taxable,security,SPY,ETF,1,2,"
                            "2026-07-31,not-a-number,USD,1,1,1,Equity\n"};
    EXPECT_THROW(load_rows(rows), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsInconsistentEffectiveCostBasis) {
    auto rows = std::string{"1,2026-07-31,A1,Account,Taxable,security,SPY,ETF,1,2,"
                            "2026-07-31,2.00,USD,1.00,1.50,1.00,Equity\n"};
    EXPECT_THROW(load_rows(rows), SnapshotError);
}

TEST(PortfolioSnapshotTest, ReportsDuplicatesAndMisorderingDistinctly) {
    auto file = [](std::initializer_list<const char*> accounts) {
        std::string contents = HEADER;
        for (const auto* account : accounts) {
            contents += cash_row(account) + "\n";
        }
        return contents;
    };
    EXPECT_EQ(error_for(file({"A1", "A1"})), "row 3: duplicate account_id and symbol");
    EXPECT_EQ(error_for(file({"A1", "A2", "A1"})), "row 4: duplicate account_id and symbol");
    EXPECT_EQ(error_for(file({"A1", "A3", "A2"})),
              "row 4: holdings are not ordered by account_id and symbol");
}

TEST(PortfolioCsvTest, UnescapesDoubledQuotesAndKeepsEmbeddedNewlines) {
    auto snapshot =
        load_rows(cash_row("A1", R"("say ""hi"", ok")") + "\n" +
                  cash_row("A2", "\"two\r\nlines\"") + "\n" + cash_row("A3", "\"\"") + "\n");
    ASSERT_EQ(snapshot.holdings.size(), 3);
    EXPECT_EQ(snapshot.holdings[0].description, "say \"hi\", ok");
    EXPECT_EQ(snapshot.holdings[1].description, "two\r\nlines");
    EXPECT_EQ(snapshot.holdings[2].description, "");
    EXPECT_EQ(snapshot.holdings[2].category, "Cash");
}

TEST(PortfolioCsvTest, AcceptsAnyLineEndingAndMissingFinalNewline) {
    for (std::string eol : {"\n", "\r\n", "\r"}) {
        std::string header = HEADER;
        header.pop_back();
        auto snapshot = load_contents(header + eol + cash_row("A1") + eol + cash_row("A2"));
        EXPECT_EQ(snapshot.holdings.size(), 2);
    }
}

TEST(PortfolioCsvTest, RejectsMalformedCsv) {
    const std::string header = HEADER;
    EXPECT_EQ(error_for(""), "portfolio snapshot is empty");
    EXPECT_EQ(error_for(header), "portfolio snapshot contains no holdings");
    EXPECT_EQ(error_for(header + "\"open"), "unterminated quoted CSV field");
    EXPECT_EQ(error_for(header + "\"open\"\""), "unterminated quoted CSV field");
    EXPECT_EQ(error_for(header + "\"a\"b"), "unexpected character after closing CSV quote");
    EXPECT_EQ(error_for(header + "a\"b"), "unexpected quote in unquoted CSV field");
    EXPECT_EQ(error_for(header + "\n"), "row 2: expected 17 columns, found 1");
    EXPECT_EQ(error_for(header + "1,"), "row 2: expected 17 columns, found 2");
    EXPECT_EQ(error_for(header + cash_row("A1") + ","), "row 2: expected 17 columns, found 18");
}

TEST(PortfolioCsvTest, RejectsMissingFile) {
    TempDir dir;
    EXPECT_THROW(load_external_snapshot_v1(dir.path() / "absent.csv"), SnapshotError);
}

} // namespace
