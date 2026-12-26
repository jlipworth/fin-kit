#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <pqxx/pqxx>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

import finkit.data;

namespace {

using namespace finkit::data;

// ============================================================================
// Unit Tests — no database required
// ============================================================================

TEST(DatabaseConfigTest, BuildConnectionStringFromFields) {
    DatabaseConfig cfg{
        .host = "localhost",
        .port = 5432,
        .database = "testdb",
        .user = "testuser",
        .password = "testpass",
    };
    auto cs = build_connection_string(cfg);
    EXPECT_NE(cs.find("host=localhost"), std::string::npos);
    EXPECT_NE(cs.find("port=5432"), std::string::npos);
    EXPECT_NE(cs.find("dbname=testdb"), std::string::npos);
    EXPECT_NE(cs.find("user=testuser"), std::string::npos);
    EXPECT_NE(cs.find("password=testpass"), std::string::npos);
}

TEST(DatabaseConfigTest, ConnectionStringOverrideTakesPrecedence) {
    DatabaseConfig cfg{
        .host = "ignored",
        .connection_string = "postgresql://override:5433/mydb",
    };
    EXPECT_EQ(build_connection_string(cfg), "postgresql://override:5433/mydb");
}

TEST(DatabaseConfigTest, DefaultPort) {
    DatabaseConfig cfg;
    EXPECT_EQ(cfg.port, 5432);
}

TEST(PqQuoteTest, LeavesPlainValuesUnquoted) {
    EXPECT_EQ(pq_quote("localhost"), "localhost");
    EXPECT_EQ(pq_quote("p@ss=word"), "p@ss=word");
}

TEST(PqQuoteTest, QuotesEmptyValues) {
    EXPECT_EQ(pq_quote(""), "''");
}

TEST(PqQuoteTest, QuotesEveryKindOfWhitespace) {
    for (char c : std::string{" \t\n\r\v\f"}) {
        auto value = std::string{"a"} + c + "b";
        EXPECT_EQ(pq_quote(value), "'" + value + "'") << "character code " << int{c};
    }
}

TEST(PqQuoteTest, EscapesQuotesAndBackslashes) {
    EXPECT_EQ(pq_quote("it's"), "'it\\'s'");
    EXPECT_EQ(pq_quote("a\\b"), "'a\\\\b'");
}

TEST(PqQuoteTest, HandlesNonAsciiBytes) {
    EXPECT_EQ(pq_quote("p\xc3\xa4ss"), "p\xc3\xa4ss");
}

TEST(DatabaseConfigTest, EmptyUserDoesNotSwallowPassword) {
    DatabaseConfig cfg{.host = "h", .database = "d", .password = "secret"};
    EXPECT_EQ(build_connection_string(cfg), "host=h port=5432 dbname=d user='' password=secret");
}

TEST(DatabaseConfigTest, WhitespaceCannotInjectParameters) {
    DatabaseConfig cfg{
        .host = "h", .database = "d", .user = "u", .password = "x\thost=evil.example"};
    EXPECT_EQ(build_connection_string(cfg),
              "host=h port=5432 dbname=d user=u password='x\thost=evil.example'");
}

// Sets (or, with nullopt, unsets) an environment variable for the test's scope.
class ScopedEnv {
public:
    ScopedEnv(std::string name, std::optional<std::string> value) : name_{std::move(name)} {
        if (const char* old = std::getenv(name_.c_str()))
            old_ = old;
        apply(value);
    }
    ~ScopedEnv() { apply(old_); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    void apply(const std::optional<std::string>& value) {
        if (value)
            setenv(name_.c_str(), value->c_str(), 1);
        else
            unsetenv(name_.c_str());
    }

    std::string name_;
    std::optional<std::string> old_;
};

class EnvConfigTest : public ::testing::Test {
protected:
    void set(const char* name, const char* value) {
        env_.push_back(std::make_unique<ScopedEnv>(name, value));
    }

    void SetUp() override {
        for (const char* name : {"TSDB_HOST", "TSDB_PORT", "TSDB_DATABASE", "TSDB_USER",
                                 "TSDB_PASSWORD", "POSTGRES_HOST", "POSTGRES_PORT", "POSTGRES_DB",
                                 "POSTGRES_USER", "POSTGRES_PASSWORD"}) {
            env_.push_back(std::make_unique<ScopedEnv>(name, std::nullopt));
        }
    }

    // Restore in reverse so repeated set() calls unwind to the original value.
    void TearDown() override {
        while (!env_.empty())
            env_.pop_back();
    }

    std::vector<std::unique_ptr<ScopedEnv>> env_;
};

TEST_F(EnvConfigTest, NoHostMeansNoConfig) {
    set("TSDB_USER", "someone");
    EXPECT_FALSE(load_database_config_from_env());
}

TEST_F(EnvConfigTest, DefaultsOptionalValues) {
    set("TSDB_HOST", "db");
    auto cfg = load_database_config_from_env();
    ASSERT_TRUE(cfg);
    EXPECT_EQ(cfg->host, "db");
    EXPECT_EQ(cfg->port, 5432);
    EXPECT_EQ(cfg->database, "finkit");
    EXPECT_EQ(cfg->user, "");
    EXPECT_EQ(cfg->password, "");
}

TEST_F(EnvConfigTest, PrimaryPrefixWinsOverFallback) {
    set("TSDB_HOST", "primary");
    set("POSTGRES_HOST", "fallback");
    set("POSTGRES_PORT", "6543");
    auto cfg = load_database_config_from_env();
    ASSERT_TRUE(cfg);
    EXPECT_EQ(cfg->host, "primary");
    EXPECT_EQ(cfg->port, 6543);
}

TEST_F(EnvConfigTest, InvalidPortFallsBackToDefault) {
    set("TSDB_HOST", "db");
    set("TSDB_PORT", "not-a-port");
    auto cfg = load_database_config_from_env();
    ASSERT_TRUE(cfg);
    EXPECT_EQ(cfg->port, 5432);
}

TEST_F(EnvConfigTest, PortMustBeAWholeNumberInRange) {
    set("TSDB_HOST", "db");
    for (const char* bad : {"0", "-1", "65536", "99999999999", "5433x", "5433 ", " 5433", "+5433",
                            "0x1538", "54.33"}) {
        set("TSDB_PORT", bad);
        auto cfg = load_database_config_from_env();
        ASSERT_TRUE(cfg);
        EXPECT_EQ(cfg->port, 5432) << "TSDB_PORT='" << bad << "'";
    }
    for (int good : {1, 5433, 65535}) {
        set("TSDB_PORT", std::to_string(good).c_str());
        auto cfg = load_database_config_from_env();
        ASSERT_TRUE(cfg);
        EXPECT_EQ(cfg->port, good);
    }
}

TEST_F(EnvConfigTest, EmptyPrimaryUsesFallback) {
    for (const char* name :
         {"TSDB_HOST", "TSDB_PORT", "TSDB_DATABASE", "TSDB_USER", "TSDB_PASSWORD"})
        set(name, "");
    set("POSTGRES_HOST", "fallback");
    set("POSTGRES_PORT", "6543");
    set("POSTGRES_DB", "prices");
    set("POSTGRES_USER", "reader");
    set("POSTGRES_PASSWORD", "pw");
    auto cfg = load_database_config_from_env();
    ASSERT_TRUE(cfg);
    EXPECT_EQ(cfg->host, "fallback");
    EXPECT_EQ(cfg->port, 6543);
    EXPECT_EQ(cfg->database, "prices");
    EXPECT_EQ(cfg->user, "reader");
    EXPECT_EQ(cfg->password, "pw");
}

TEST_F(EnvConfigTest, EmptyValuesCountAsUnset) {
    set("TSDB_HOST", "");
    set("POSTGRES_HOST", "");
    EXPECT_FALSE(load_database_config_from_env());

    set("TSDB_HOST", "db");
    set("TSDB_PORT", "");
    set("TSDB_DATABASE", "");
    set("TSDB_PASSWORD", "");
    auto cfg = load_database_config_from_env();
    ASSERT_TRUE(cfg);
    EXPECT_EQ(cfg->port, 5432);
    EXPECT_EQ(cfg->database, "finkit");
    EXPECT_EQ(cfg->password, "");
}

TEST(SchemaTest, RiskEventsMigrationLocksBeforeWriting) {
    const auto lock = OUTPUT_SCHEMA_SQL.find("LOCK TABLE risk_events IN ACCESS EXCLUSIVE MODE");
    const auto update = OUTPUT_SCHEMA_SQL.find("UPDATE risk_events");
    ASSERT_NE(lock, std::string_view::npos);
    ASSERT_NE(update, std::string_view::npos);
    EXPECT_LT(lock, update);
}

class ConfigFileTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto pattern =
            (std::filesystem::temp_directory_path() / "finkit-data-test-XXXXXX").string();
        ASSERT_NE(mkdtemp(pattern.data()), nullptr);
        dir_ = pattern;
    }
    void TearDown() override {
        std::error_code ec;
        if (!dir_.empty())
            std::filesystem::remove_all(dir_, ec);
    }

    auto write(std::string_view contents) -> std::filesystem::path {
        auto path = dir_ / "config.toml";
        std::ofstream{path} << contents;
        return path;
    }

    std::filesystem::path dir_;
};

TEST_F(ConfigFileTest, LoadsAllSections) {
    auto cfg = load_config(write(R"(
[database]
host = "db.local"
port = 6000
database = "prices"
user = "reader"
password = "pw"

[logging]
level = "debug"

[backtest]
default_timezone = "UTC"
)"));
    ASSERT_TRUE(cfg);
    EXPECT_EQ(cfg->database.host, "db.local");
    EXPECT_EQ(cfg->database.port, 6000);
    EXPECT_EQ(cfg->database.database, "prices");
    EXPECT_EQ(cfg->database.user, "reader");
    EXPECT_EQ(cfg->database.password, "pw");
    EXPECT_EQ(cfg->logging.level, "debug");
    EXPECT_EQ(cfg->backtest.default_timezone, "UTC");
}

TEST_F(ConfigFileTest, PortMayBeQuotedButMustBeValid) {
    const auto port = [this](std::string_view value) {
        const auto cfg = load_config(write("[database]\nport = " + std::string{value} + "\n"));
        return cfg ? cfg->database.port : -1;
    };
    EXPECT_EQ(port("\"5433\""), 5433);
    EXPECT_EQ(port("5433"), 5433);
    // Out of range or not a port at all: warned about, like TSDB_PORT
    for (const auto* value : {"0", "70000", "-1", "5433.5", "true", "\"abc\""}) {
        EXPECT_EQ(port(value), 5432) << value;
    }
}

TEST_F(ConfigFileTest, DatabaseNameDefaultsToFinkit) {
    const auto cfg = load_config(write("[database]\nhost = \"db.local\"\n"));
    ASSERT_TRUE(cfg);
    EXPECT_EQ(cfg->database.database, "finkit"); // libpq would use the user name
}

TEST_F(ConfigFileTest, MissingFileReturnsNullopt) {
    EXPECT_FALSE(load_config(dir_ / "absent.toml"));
}

TEST_F(ConfigFileTest, MalformedFileReturnsNullopt) {
    EXPECT_FALSE(load_config(write("[database\nhost = ")));
}

// ============================================================================
// Integration Tests — require TSDB connection
// ============================================================================

class DataStoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto config = load_database_config_from_env();
        if (!config) {
            GTEST_SKIP() << "TSDB not configured (set TSDB_HOST or POSTGRES_HOST)";
        }
        store_ = std::make_unique<DataStore>(*config);
    }

    void TearDown() override {
        if (store_ && !run_id_.empty()) {
            try {
                store_->execute("DELETE FROM runs WHERE run_id = $1::uuid", run_id_);
            } catch (...) {}
        }
    }

    std::unique_ptr<DataStore> store_;
    std::string run_id_;
};

TEST_F(DataStoreTest, ConnectsAndQueriesSuccessfully) {
    auto result = store_->query("SELECT 1 AS one");
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result[0][0].as<int>(), 1);
}

TEST_F(DataStoreTest, EnsureSchemaCreatesOutputTables) {
    store_->ensure_schema();

    // Verify a subset of tables exist by querying information_schema
    auto result = store_->query("SELECT table_name FROM information_schema.tables "
                                "WHERE table_schema = 'public' AND table_name IN "
                                "('runs', 'trades', 'equity', 'calculated_basis') "
                                "ORDER BY table_name");

    ASSERT_GE(result.size(), 4);
}

TEST_F(DataStoreTest, EnsureSchemaCreatesInputTables) {
    store_->ensure_schema();

    auto result =
        store_->query("SELECT table_name FROM information_schema.tables "
                      "WHERE table_schema = 'public' AND table_name IN "
                      "('rates_sofr_fixings', 'bonds_reference', 'reference_fomc_meetings') "
                      "ORDER BY table_name");

    ASSERT_GE(result.size(), 3);
}

TEST_F(DataStoreTest, EnsureSchemaIsIdempotent) {
    store_->ensure_schema();
    EXPECT_NO_THROW(store_->ensure_schema());
}

TEST_F(DataStoreTest, StartRunReturnsUUID) {
    store_->ensure_schema();
    run_id_ = start_run(*store_, "test_run", "abc123", "{}");

    EXPECT_FALSE(run_id_.empty());
    // UUID format: 8-4-4-4-12 hex chars
    EXPECT_EQ(run_id_.size(), 36);
    EXPECT_EQ(run_id_[8], '-');
}

TEST_F(DataStoreTest, CompleteRunUpdatesStatus) {
    store_->ensure_schema();
    run_id_ = start_run(*store_, "test_complete");

    complete_run(*store_, run_id_);

    auto result = store_->execute("SELECT status FROM runs WHERE run_id = $1::uuid", run_id_);
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result[0][0].as<std::string>(), "completed");
}

TEST_F(DataStoreTest, FailRunUpdatesStatusAndDescription) {
    store_->ensure_schema();
    run_id_ = start_run(*store_, "test_fail");

    fail_run(*store_, run_id_, "something broke");

    auto result =
        store_->execute("SELECT status, description FROM runs WHERE run_id = $1::uuid", run_id_);
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result[0]["status"].as<std::string>(), "failed");
    EXPECT_EQ(result[0]["description"].as<std::string>(), "something broke");
}

// The tests below write only to session-local temporary tables or to rolled-back
// transactions, so they are safe to run (concurrently) against a live database.

TEST_F(DataStoreTest, ParameterizedExecuteWorks) {
    store_->query("CREATE TEMP TABLE execute_test (day DATE PRIMARY KEY, rate DOUBLE PRECISION, "
                  "source VARCHAR)");

    store_->execute("INSERT INTO execute_test (day, rate, source) VALUES ($1::date, $2, $3)",
                    std::string{"2025-01-02"}, 4.55, std::string{"test"});

    auto result = store_->query("SELECT rate FROM execute_test WHERE day = '2025-01-02'");
    ASSERT_EQ(result.size(), 1);
    EXPECT_NEAR(result[0][0].as<double>(), 4.55, 1e-6);
}

TEST_F(DataStoreTest, WithTransactionCommitsAndReturnsValue) {
    store_->query("CREATE TEMP TABLE txn_test (n INTEGER)");

    auto inserted = store_->with_transaction([](pqxx::work& txn) {
        txn.exec("INSERT INTO txn_test VALUES (1)");
        return txn.exec("INSERT INTO txn_test VALUES (2), (3)").affected_rows();
    });

    EXPECT_EQ(inserted, 2);
    EXPECT_EQ(store_->query("SELECT COUNT(*) FROM txn_test")[0][0].as<int>(), 3);
}

TEST_F(DataStoreTest, WithTransactionRollsBackOnException) {
    store_->query("CREATE TEMP TABLE txn_test (n INTEGER)");

    EXPECT_THROW(store_->with_transaction([](pqxx::work& txn) {
        txn.exec("INSERT INTO txn_test VALUES (1)");
        throw std::runtime_error{"abort"};
    }),
                 std::runtime_error);

    // The rollback happened and the lock was released.
    EXPECT_EQ(store_->query("SELECT COUNT(*) FROM txn_test")[0][0].as<int>(), 0);
}

TEST_F(DataStoreTest, BulkInsertWritesRowsAndNulls) {
    store_->query("CREATE TEMP TABLE bulk_test (id BIGINT PRIMARY KEY, name VARCHAR, "
                  "price DOUBLE PRECISION)");
    std::vector<std::tuple<std::int64_t, std::string, std::optional<double>>> rows;
    for (std::int64_t i = 0; i < 1000; ++i)
        rows.emplace_back(i, "row\t" + std::to_string(i),
                          i % 2 ? std::optional{i * 0.5} : std::nullopt);

    EXPECT_EQ(store_->bulk_insert("bulk_test", {"id", "name", "price"}, rows), rows.size());

    auto result = store_->query("SELECT COUNT(*), COUNT(price), MAX(price) FROM bulk_test");
    EXPECT_EQ(result[0][0].as<int>(), 1000);
    EXPECT_EQ(result[0][1].as<int>(), 500);
    EXPECT_DOUBLE_EQ(result[0][2].as<double>(), 499.5);
    EXPECT_EQ(store_->query("SELECT name FROM bulk_test WHERE id = 7")[0][0].as<std::string>(),
              "row\t7");
}

TEST_F(DataStoreTest, BulkInsertIsAllOrNothing) {
    store_->query("CREATE TEMP TABLE bulk_test (id BIGINT PRIMARY KEY)");
    std::vector<std::tuple<std::int64_t>> rows{{1}, {2}, {1}};

    EXPECT_THROW(store_->bulk_insert("bulk_test", {"id"}, rows), std::exception);

    EXPECT_EQ(store_->query("SELECT COUNT(*) FROM bulk_test")[0][0].as<int>(), 0);
}

constexpr auto INSERT_RISK_EVENT =
    "INSERT INTO risk_events (run_id, timestamp, event_type, limit_name, symbol) "
    "VALUES ('00000000-0000-0000-0000-000000000001', '2025-01-02T00:00:00Z', 'breach', "
    "'max_position', $1)";

TEST_F(DataStoreTest, RiskEventsDistinguishSymbols) {
    store_->ensure_schema();
    // Shadow the real table with an empty copy of its definition.
    store_->query("CREATE TEMP TABLE risk_events (LIKE public.risk_events INCLUDING ALL)");

    store_->execute(INSERT_RISK_EVENT, std::string{"AAA"});
    EXPECT_NO_THROW(store_->execute(INSERT_RISK_EVENT, std::string{"BBB"}));
    EXPECT_THROW(store_->execute(INSERT_RISK_EVENT, std::string{"BBB"}), pqxx::unique_violation);
}

TEST_F(DataStoreTest, EnsureSchemaWidensOldRiskEventsKey) {
    // Unqualified names resolve to the temp table first, so ensure_schema()
    // migrates this one.
    store_->query("CREATE TEMP TABLE risk_events ("
                  "run_id UUID NOT NULL, timestamp TIMESTAMPTZ NOT NULL, "
                  "event_type VARCHAR NOT NULL, limit_name VARCHAR NOT NULL, symbol VARCHAR, "
                  "PRIMARY KEY (run_id, timestamp, limit_name, event_type))");
    store_->execute(INSERT_RISK_EVENT, std::optional<std::string>{});

    store_->ensure_schema();
    store_->ensure_schema(); // already migrated: no-op

    EXPECT_EQ(store_->query("SELECT symbol FROM risk_events")[0][0].as<std::string>(), "");
    EXPECT_NO_THROW(store_->execute(INSERT_RISK_EVENT, std::string{"AAA"}));
}

TEST_F(DataStoreTest, FactoryFromEnvConnects) {
    auto store = create_data_store_from_env();
    auto result = store->query("SELECT 1");
    EXPECT_EQ(result.size(), 1);
}

TEST_F(DataStoreTest, CanQueryPythonRepoOhlcvTable) {
    // Verify we can read from the Python repo's timeseries_ohlcv table.
    // This is the key table that proves shared data access works.
    if (store_->query("SELECT to_regclass('timeseries_ohlcv')")[0][0].is_null())
        GTEST_SKIP() << "timeseries_ohlcv does not exist (created by the Python repo)";
    auto result = store_->query("SELECT COUNT(*) FROM timeseries_ohlcv");
    EXPECT_GE(result[0][0].as<int64_t>(), 0);
}

} // namespace
