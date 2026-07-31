#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>

import finkit.portfolio;
import finkit.types;

namespace {

using namespace finkit::portfolio;
namespace fs = std::filesystem;

constexpr auto HEADER =
    "schema_version,as_of,account_id,account_name,account_type,kind,symbol,description,"
    "quantity,price,priced_as_of,market_value,currency,total_cost,adjusted_cost,"
    "cost_basis,category\n";

auto write_snapshot(const fs::path& path, const std::string& rows) -> fs::path {
    std::ofstream output{path, std::ios::binary};
    output << HEADER << rows;
    return path;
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
    auto path =
        write_snapshot(fs::temp_directory_path() / "finkit-portfolio-quoted.csv",
                       "1,2026-07-31,A1,Account,Tax-free,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n"
                       "1,2026-07-31,A1,Account,Tax-free,security,SPY,\"ETF, quoted\",2,10.00,"
                       "2026-07-30,20.00,USD,15.00,16.00,16.00,Long US Beta\n");

    auto snapshot = load_external_snapshot_v1(path);
    ASSERT_EQ(snapshot.holdings.size(), 2);
    EXPECT_EQ(snapshot.holdings[0].kind, HoldingKind::Cash);
    EXPECT_FALSE(snapshot.holdings[0].quantity);
    EXPECT_EQ(snapshot.holdings[1].description, "ETF, quoted");
}

TEST(PortfolioSnapshotTest, RejectsUnknownSchemaVersion) {
    auto path = write_snapshot(fs::temp_directory_path() / "finkit-portfolio-version.csv",
                               "2,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,"
                               "5.00,USD,,,,Cash\n");
    EXPECT_THROW(load_external_snapshot_v1(path), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsHeaderDrift) {
    auto path = fs::temp_directory_path() / "finkit-portfolio-header.csv";
    std::ofstream output{path};
    output << "schema_version,as_of,account_id\n";
    output.close();
    EXPECT_THROW(load_external_snapshot_v1(path), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsMixedDates) {
    auto path =
        write_snapshot(fs::temp_directory_path() / "finkit-portfolio-mixed.csv",
                       "1,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n"
                       "1,2026-07-30,A2,Account,Taxable,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n");
    EXPECT_THROW(load_external_snapshot_v1(path), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsDuplicateAccountSymbol) {
    auto path =
        write_snapshot(fs::temp_directory_path() / "finkit-portfolio-duplicate.csv",
                       "1,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n"
                       "1,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,6.00,USD,,,,Cash\n");
    EXPECT_THROW(load_external_snapshot_v1(path), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsRowsOutsideContractOrder) {
    auto path =
        write_snapshot(fs::temp_directory_path() / "finkit-portfolio-order.csv",
                       "1,2026-07-31,A2,Account,Taxable,cash,$CASH.USD,Cash,,,,5.00,USD,,,,Cash\n"
                       "1,2026-07-31,A1,Account,Taxable,cash,$CASH.USD,Cash,,,,6.00,USD,,,,Cash\n");
    EXPECT_THROW(load_external_snapshot_v1(path), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsUnsupportedCurrency) {
    auto path = write_snapshot(fs::temp_directory_path() / "finkit-portfolio-currency.csv",
                               "1,2026-07-31,A1,Account,Taxable,cash,$CASH.BRL,Cash,,,,"
                               "5.00,BRL,,,,Cash\n");
    EXPECT_THROW(load_external_snapshot_v1(path), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsInvalidNumbers) {
    auto path = write_snapshot(fs::temp_directory_path() / "finkit-portfolio-number.csv",
                               "1,2026-07-31,A1,Account,Taxable,security,SPY,ETF,1,2,"
                               "2026-07-31,not-a-number,USD,1,1,1,Equity\n");
    EXPECT_THROW(load_external_snapshot_v1(path), SnapshotError);
}

TEST(PortfolioSnapshotTest, RejectsInconsistentEffectiveCostBasis) {
    auto path = write_snapshot(fs::temp_directory_path() / "finkit-portfolio-cost.csv",
                               "1,2026-07-31,A1,Account,Taxable,security,SPY,ETF,1,2,"
                               "2026-07-31,2.00,USD,1.00,1.50,1.00,Equity\n");
    EXPECT_THROW(load_external_snapshot_v1(path), SnapshotError);
}

} // namespace
