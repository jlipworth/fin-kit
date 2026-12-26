module;

#include <algorithm>
#include <cctype>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <pqxx/pqxx>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <toml++/toml.hpp>
#include <type_traits>
#include <utility>
#include <vector>

export module finkit.data;

import finkit.core;

export namespace finkit::data {

using std::optional;
using std::string;
using std::string_view;
using std::unique_ptr;
using std::vector;
namespace fs = std::filesystem;

// ============================================================================
// Configuration
// ============================================================================

struct DatabaseConfig {
    string host;
    int port{5432};
    string database;
    string user;
    string password;
    string connection_string; // optional override — takes precedence if set
};

// Loaded but not applied: pass the level to finkit::core::set_log_level yourself.
struct LoggingConfig {
    string level{"info"};
};

struct BacktestConfig {
    string default_timezone{"America/New_York"};
};

struct Config {
    DatabaseConfig database;
    LoggingConfig logging;
    BacktestConfig backtest;
};

// Helper: read env var with primary/fallback prefix. An empty value counts as
// unset, so TSDB_HOST="" (e.g. a blank line in an env file) uses the fallback.
auto env_or(const char* primary, const char* fallback) -> optional<string> {
    for (const char* name : {primary, fallback}) {
        if (const char* v = std::getenv(name); v != nullptr && *v != '\0')
            return string{v};
    }
    return std::nullopt;
}

// Parse a TCP port: decimal digits only, in [1, 65535].
auto parse_port(string_view text) -> optional<int> {
    int port = 0;
    const char* end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, port);
    if (ec != std::errc{} || ptr != end || port < 1 || port > 65535)
        return std::nullopt;
    return port;
}

auto load_database_config_from_env() -> optional<DatabaseConfig> {
    auto host = env_or("TSDB_HOST", "POSTGRES_HOST");
    if (!host)
        return std::nullopt;

    DatabaseConfig cfg;
    cfg.host = *host;
    if (auto p = env_or("TSDB_PORT", "POSTGRES_PORT")) {
        if (auto port = parse_port(*p))
            cfg.port = *port;
        else
            spdlog::warn("Invalid port '{}', using default {}", *p, cfg.port);
    }
    cfg.database = env_or("TSDB_DATABASE", "POSTGRES_DB").value_or("finkit");
    cfg.user = env_or("TSDB_USER", "POSTGRES_USER").value_or("");
    cfg.password = env_or("TSDB_PASSWORD", "POSTGRES_PASSWORD").value_or("");
    return cfg;
}

// Quote a value for a libpq connection string (single-quote + escape).
// Empty values must be quoted too: libpq skips whitespace after '=', so a bare
// "user= password=x" parses as user "password=x".
auto pq_quote(const string& val) -> string {
    auto needs_quoting = [](unsigned char c) {
        return std::isspace(c) || c == '\'' || c == '\\';
    };
    if (!val.empty() && std::ranges::none_of(val, needs_quoting))
        return val;
    string out = "'";
    for (char c : val) {
        if (c == '\'' || c == '\\')
            out += '\\';
        out += c;
    }
    out += '\'';
    return out;
}

auto build_connection_string(const DatabaseConfig& cfg) -> string {
    if (!cfg.connection_string.empty())
        return cfg.connection_string;
    return "host=" + pq_quote(cfg.host) + " port=" + std::to_string(cfg.port) +
           " dbname=" + pq_quote(cfg.database) + " user=" + pq_quote(cfg.user) +
           " password=" + pq_quote(cfg.password);
}

auto default_config_paths() -> vector<fs::path> {
    return {
        finkit::core::expand_path("~/.config/finkit/config.toml"),
        finkit::core::expand_path("~/.finkit/config.toml"),
        fs::path{"finkit.toml"},
    };
}

auto load_config(const fs::path& path) -> optional<Config> {
    if (!fs::exists(path))
        return std::nullopt;

    try {
        auto tbl = toml::parse_file(path.string());
        Config cfg;

        if (auto db = tbl["database"].as_table()) {
            if (auto p = db->get("host"))
                cfg.database.host = p->value_or(string{});
            if (auto p = db->get("port")) {
                const auto text = p->value_exact<string>();
                const auto number = p->value_exact<int64_t>();
                if (auto port = parse_port(number ? std::to_string(*number) : text.value_or("")))
                    cfg.database.port = *port;
                else
                    spdlog::warn("Invalid port in {}, using default {}", path.string(),
                                 cfg.database.port);
            }
            cfg.database.database = (*db)["database"].value_or(string{"finkit"});
            if (auto p = db->get("user"))
                cfg.database.user = p->value_or(string{});
            if (auto p = db->get("password"))
                cfg.database.password = p->value_or(string{});
            if (auto p = db->get("connection_string"))
                cfg.database.connection_string = p->value_or(string{});
        }

        if (auto log = tbl["logging"].as_table()) {
            if (auto l = log->get("level"))
                cfg.logging.level = l->value_or(string{"info"});
        }

        if (auto bt = tbl["backtest"].as_table()) {
            if (auto tz = bt->get("default_timezone"))
                cfg.backtest.default_timezone = tz->value_or(string{"America/New_York"});
        }

        return cfg;
    } catch (const toml::parse_error& err) {
        spdlog::error("Failed to parse config {}: {}", path.string(), err.what());
        return std::nullopt;
    }
}

auto load_config() -> Config {
    Config cfg;
    auto env_db = load_database_config_from_env();

    if (env_db) {
        cfg.database = *env_db;
        spdlog::info("Loaded database config from environment variables");
    }

    // Load remaining config (logging, backtest) from TOML
    for (const auto& path : default_config_paths()) {
        if (auto file_cfg = load_config(path)) {
            spdlog::info("Loaded config from {}", path.string());
            if (!env_db) {
                cfg.database = file_cfg->database;
            }
            cfg.logging = file_cfg->logging;
            cfg.backtest = file_cfg->backtest;
            return cfg;
        }
    }

    spdlog::info("No config file found, using defaults");
    return cfg;
}

// ============================================================================
// Schema
// ============================================================================

// NOTE: market_ohlcv is NOT created here — use Python repo's timeseries_ohlcv
// table directly (it is source of truth).
inline constexpr string_view INPUT_SCHEMA_SQL = R"sql(
    CREATE TABLE IF NOT EXISTS rates_sofr_fixings (
        fixing_date DATE PRIMARY KEY,
        rate DOUBLE PRECISION NOT NULL,
        source VARCHAR
    );

    CREATE TABLE IF NOT EXISTS rates_sofr_futures (
        contract_code VARCHAR PRIMARY KEY,
        futures_type VARCHAR NOT NULL,
        price DOUBLE PRECISION,
        implied_rate DOUBLE PRECISION,
        reference_start DATE,
        reference_end DATE,
        last_trade_date DATE,
        convexity_adj DOUBLE PRECISION,
        as_of TIMESTAMPTZ
    );

    CREATE TABLE IF NOT EXISTS rates_ois_quotes (
        currency VARCHAR NOT NULL,
        tenor VARCHAR NOT NULL,
        rate DOUBLE PRECISION NOT NULL,
        effective_date DATE,
        maturity_date DATE,
        as_of TIMESTAMPTZ NOT NULL,
        PRIMARY KEY (currency, tenor, as_of)
    );

    CREATE TABLE IF NOT EXISTS rates_repo (
        as_of DATE NOT NULL,
        gc_rate DOUBLE PRECISION NOT NULL,
        term_days INTEGER DEFAULT 1,
        collateral_type VARCHAR DEFAULT 'Treasury',
        source VARCHAR,
        PRIMARY KEY (as_of, term_days, collateral_type)
    );

    CREATE TABLE IF NOT EXISTS bonds_reference (
        cusip VARCHAR(9) PRIMARY KEY,
        isin VARCHAR(12),
        coupon DOUBLE PRECISION NOT NULL,
        maturity DATE NOT NULL,
        issue_date DATE,
        first_coupon_date DATE,
        security_type VARCHAR DEFAULT 'Note'
    );

    CREATE TABLE IF NOT EXISTS bonds_prices (
        cusip VARCHAR(9) NOT NULL,
        as_of TIMESTAMPTZ NOT NULL,
        clean_price DOUBLE PRECISION NOT NULL,
        accrued_interest DOUBLE PRECISION,
        yield_to_maturity DOUBLE PRECISION,
        modified_duration DOUBLE PRECISION,
        source VARCHAR,
        PRIMARY KEY (cusip, as_of)
    );

    CREATE TABLE IF NOT EXISTS futures_treasury (
        contract_code VARCHAR PRIMARY KEY,
        product VARCHAR NOT NULL,
        price DOUBLE PRECISION,
        first_delivery DATE,
        last_delivery DATE,
        last_trade DATE,
        notional DOUBLE PRECISION,
        as_of TIMESTAMPTZ
    );

    CREATE TABLE IF NOT EXISTS fx_spot (
        base_ccy VARCHAR(3) NOT NULL,
        quote_ccy VARCHAR(3) NOT NULL,
        as_of TIMESTAMPTZ NOT NULL,
        mid DOUBLE PRECISION NOT NULL,
        bid DOUBLE PRECISION,
        ask DOUBLE PRECISION,
        spot_date DATE,
        PRIMARY KEY (base_ccy, quote_ccy, as_of)
    );

    CREATE TABLE IF NOT EXISTS fx_forwards (
        base_ccy VARCHAR(3) NOT NULL,
        quote_ccy VARCHAR(3) NOT NULL,
        tenor VARCHAR NOT NULL,
        as_of TIMESTAMPTZ NOT NULL,
        forward_points_mid DOUBLE PRECISION,
        forward_points_bid DOUBLE PRECISION,
        forward_points_ask DOUBLE PRECISION,
        outright_mid DOUBLE PRECISION,
        value_date DATE,
        spot_reference DOUBLE PRECISION,
        PRIMARY KEY (base_ccy, quote_ccy, tenor, as_of)
    );

    CREATE TABLE IF NOT EXISTS reference_fomc_meetings (
        meeting_date DATE PRIMARY KEY,
        has_press_conference BOOLEAN DEFAULT true,
        announcement_time TIME DEFAULT '14:00:00',
        decision_rate DOUBLE PRECISION,
        implied_move DOUBLE PRECISION
    );

    CREATE TABLE IF NOT EXISTS reference_holidays (
        calendar VARCHAR NOT NULL,
        holiday_date DATE NOT NULL,
        holiday_name VARCHAR,
        PRIMARY KEY (calendar, holiday_date)
    );
)sql";

inline constexpr string_view OUTPUT_SCHEMA_SQL = R"sql(
    CREATE TABLE IF NOT EXISTS runs (
        run_id UUID PRIMARY KEY DEFAULT gen_random_uuid(),
        created_at TIMESTAMPTZ DEFAULT now(),
        name VARCHAR,
        description TEXT,
        git_commit VARCHAR(40),
        config JSONB,
        status VARCHAR DEFAULT 'running',
        parent_run_id UUID,
        tags JSONB
    );

    CREATE TABLE IF NOT EXISTS trades (
        run_id UUID NOT NULL,
        trade_id BIGINT NOT NULL,
        timestamp TIMESTAMPTZ NOT NULL,
        symbol VARCHAR NOT NULL,
        side VARCHAR NOT NULL,
        quantity DOUBLE PRECISION NOT NULL,
        price DOUBLE PRECISION NOT NULL,
        commission DOUBLE PRECISION DEFAULT 0,
        signal_name VARCHAR,
        strategy_id VARCHAR,
        metadata JSONB,
        PRIMARY KEY (run_id, trade_id)
    );

    CREATE TABLE IF NOT EXISTS equity (
        run_id UUID NOT NULL,
        timestamp TIMESTAMPTZ NOT NULL,
        nav DOUBLE PRECISION NOT NULL,
        cash DOUBLE PRECISION,
        positions_value DOUBLE PRECISION,
        drawdown DOUBLE PRECISION,
        high_water_mark DOUBLE PRECISION,
        PRIMARY KEY (run_id, timestamp)
    );

    CREATE TABLE IF NOT EXISTS orders (
        run_id UUID NOT NULL,
        order_id BIGINT NOT NULL,
        created_at TIMESTAMPTZ NOT NULL,
        symbol VARCHAR NOT NULL,
        side VARCHAR NOT NULL,
        order_type VARCHAR NOT NULL,
        quantity DOUBLE PRECISION NOT NULL,
        limit_price DOUBLE PRECISION,
        stop_price DOUBLE PRECISION,
        status VARCHAR NOT NULL,
        filled_qty DOUBLE PRECISION DEFAULT 0,
        avg_fill_price DOUBLE PRECISION,
        rejection_reason VARCHAR,
        strategy_id VARCHAR,
        time_in_force VARCHAR DEFAULT 'Day',
        metadata JSONB,
        PRIMARY KEY (run_id, order_id)
    );

    CREATE TABLE IF NOT EXISTS positions (
        run_id UUID NOT NULL,
        timestamp TIMESTAMPTZ NOT NULL,
        symbol VARCHAR NOT NULL,
        quantity DOUBLE PRECISION NOT NULL,
        avg_cost DOUBLE PRECISION,
        market_price DOUBLE PRECISION,
        unrealized_pnl DOUBLE PRECISION,
        realized_pnl DOUBLE PRECISION,
        currency VARCHAR(3) DEFAULT 'USD',
        PRIMARY KEY (run_id, timestamp, symbol)
    );

    CREATE TABLE IF NOT EXISTS risk_events (
        run_id UUID NOT NULL,
        timestamp TIMESTAMPTZ NOT NULL,
        event_type VARCHAR NOT NULL,
        limit_name VARCHAR NOT NULL,
        symbol VARCHAR NOT NULL DEFAULT '', -- '' for portfolio-level events
        current_value DOUBLE PRECISION,
        limit_value DOUBLE PRECISION,
        breach_amount DOUBLE PRECISION,
        severity VARCHAR,
        action_taken VARCHAR,
        metadata JSONB,
        PRIMARY KEY (run_id, timestamp, limit_name, event_type, symbol)
    );

    CREATE TABLE IF NOT EXISTS signals (
        run_id UUID NOT NULL,
        timestamp TIMESTAMPTZ NOT NULL,
        signal_name VARCHAR NOT NULL,
        symbol VARCHAR NOT NULL,
        direction VARCHAR,
        strength DOUBLE PRECISION,
        confidence DOUBLE PRECISION,
        features JSONB,
        metadata JSONB,
        PRIMARY KEY (run_id, timestamp, signal_name, symbol)
    );

    CREATE TABLE IF NOT EXISTS calculated_curves (
        run_id UUID NOT NULL,
        as_of TIMESTAMPTZ NOT NULL,
        curve_type VARCHAR NOT NULL,
        currency VARCHAR(3) NOT NULL,
        pillar_dates JSONB,
        zero_rates JSONB,
        discount_factors JSONB,
        forward_rates JSONB,
        interpolation VARCHAR,
        success BOOLEAN DEFAULT true,
        error_message VARCHAR,
        PRIMARY KEY (run_id, as_of, curve_type, currency)
    );

    CREATE TABLE IF NOT EXISTS calculated_basis (
        run_id UUID NOT NULL,
        as_of TIMESTAMPTZ NOT NULL,
        basis_type VARCHAR NOT NULL,
        instrument_id VARCHAR NOT NULL,
        futures_code VARCHAR,
        gross_basis DOUBLE PRECISION,
        net_basis DOUBLE PRECISION,
        gross_basis_32nds DOUBLE PRECISION,
        net_basis_32nds DOUBLE PRECISION,
        implied_repo DOUBLE PRECISION,
        conversion_factor DOUBLE PRECISION,
        carry DOUBLE PRECISION,
        is_ctd BOOLEAN DEFAULT false,
        ctd_rank INTEGER,
        metadata JSONB,
        PRIMARY KEY (run_id, as_of, basis_type, instrument_id)
    );

    CREATE TABLE IF NOT EXISTS analytics_summary (
        run_id UUID NOT NULL,
        metric_name VARCHAR NOT NULL,
        metric_value DOUBLE PRECISION NOT NULL,
        as_of TIMESTAMPTZ NOT NULL,
        category VARCHAR,
        metadata JSONB,
        PRIMARY KEY (run_id, metric_name, as_of)
    );

    -- Tables created before symbol joined the key keep the old one, where two
    -- symbols breaching the same limit at the same time collide. Widen it.
    DO $$
    DECLARE
        old_key TEXT;
    BEGIN
        SELECT conname INTO old_key
        FROM pg_constraint c
        WHERE c.conrelid = 'risk_events'::regclass AND c.contype = 'p'
          AND NOT EXISTS (
              SELECT 1 FROM pg_attribute a
              WHERE a.attrelid = c.conrelid AND a.attname = 'symbol'
                AND a.attnum = ANY (c.conkey)
          );
        IF FOUND THEN
            -- Take the strongest lock first: a row with a NULL symbol inserted
            -- after the UPDATE would fail SET NOT NULL, and upgrading the
            -- UPDATE's lock could deadlock with other writers.
            LOCK TABLE risk_events IN ACCESS EXCLUSIVE MODE;
            UPDATE risk_events SET symbol = '' WHERE symbol IS NULL;
            EXECUTE format('ALTER TABLE risk_events DROP CONSTRAINT %I', old_key);
            ALTER TABLE risk_events
                ALTER COLUMN symbol SET DEFAULT '',
                ALTER COLUMN symbol SET NOT NULL,
                ADD PRIMARY KEY (run_id, timestamp, limit_name, event_type, symbol);
        END IF;
    END
    $$;
)sql";

// ============================================================================
// DataStore
// ============================================================================

class DataStore {
public:
    explicit DataStore(const DatabaseConfig& config) : conn_{build_connection_string(config)} {
        spdlog::info("Connected to PostgreSQL: {}:{}/{}", config.host, config.port,
                     config.database);
    }

    // Simple query — no parameters, no explicit transaction.
    // Use for DDL, simple SELECTs, and schema setup.
    auto query(pqxx::zview sql) -> pqxx::result {
        std::lock_guard lock{mutex_};
        pqxx::nontransaction ntx{conn_};
        return ntx.exec(sql);
    }

    // Parameterized query with transaction. Use for all writes
    // and parameterized reads. Commits on success, aborts on exception.
    template <typename... Args> auto execute(pqxx::zview sql, Args&&... args) -> pqxx::result {
        return with_transaction(
            [&](pqxx::work& txn) { return txn.exec_params(sql, std::forward<Args>(args)...); });
    }

    // Run fn(pqxx::work&) in one transaction with exclusive use of the
    // connection. Commits when fn returns, aborts if it throws.
    // fn must not call back into this DataStore: the lock is not recursive.
    template <std::invocable<pqxx::work&> Fn>
    auto with_transaction(Fn&& fn) -> std::invoke_result_t<Fn, pqxx::work&> {
        std::lock_guard lock{mutex_};
        pqxx::work txn{conn_};
        if constexpr (std::is_void_v<std::invoke_result_t<Fn, pqxx::work&>>) {
            std::invoke(std::forward<Fn>(fn), txn);
            txn.commit();
        } else {
            auto result = std::invoke(std::forward<Fn>(fn), txn);
            txn.commit();
            return result;
        }
    }

    // Bulk-load rows with COPY, in one transaction: either every row is written
    // or none. Each row is a tuple with one value per column (std::optional for
    // NULLs). Returns the number of rows written.
    template <typename Rows>
    auto bulk_insert(string_view table, std::initializer_list<string_view> columns,
                     const Rows& rows) -> std::size_t {
        return with_transaction([&](pqxx::work& txn) {
            auto stream = pqxx::stream_to::table(txn, {table}, columns);
            std::size_t count = 0;
            for (const auto& row : rows) {
                stream.write_row(row);
                ++count;
            }
            stream.complete();
            return count;
        });
    }

    // Creates all tables via CREATE TABLE IF NOT EXISTS, in one round trip.
    // PostgreSQL runs a multi-statement query as a single transaction, so a
    // failure leaves the schema untouched; all statements are idempotent.
    void ensure_schema() {
        // Concurrent CREATE TABLE IF NOT EXISTS can fail with a unique
        // violation; the lock (released with the transaction) serializes them.
        string sql = "SELECT pg_advisory_xact_lock(hashtext('finkit.ensure_schema'));";
        sql += INPUT_SCHEMA_SQL;
        sql += OUTPUT_SCHEMA_SQL;
        query(sql);
        spdlog::debug("Schema initialized");
    }

private:
    pqxx::connection conn_;
    std::mutex mutex_; // pqxx::connection is not thread-safe; serialize all access
};

// ============================================================================
// Run Management
// ============================================================================

struct RunInfo {
    string run_id;
    string name;
    string status;
    string git_commit;
};

// Returns the new run's id. Throws on failure.
auto start_run(DataStore& db, string_view name, string_view git_commit = "",
               string_view config_json = "{}") -> string {
    auto result = db.execute("INSERT INTO runs (name, git_commit, config) "
                             "VALUES ($1, $2, $3::jsonb) RETURNING run_id::text",
                             string{name}, string{git_commit}, string{config_json});

    if (result.empty()) {
        throw std::runtime_error{"failed to start run: INSERT returned no run_id"};
    }
    return result[0][0].as<string>();
}

void complete_run(DataStore& db, string_view run_id) {
    db.execute("UPDATE runs SET status = 'completed' WHERE run_id = $1::uuid", string{run_id});
}

void fail_run(DataStore& db, string_view run_id, string_view error_msg = "") {
    db.execute("UPDATE runs SET status = 'failed', description = $1 WHERE run_id = $2::uuid",
               string{error_msg}, string{run_id});
}

// ============================================================================
// Factory
// ============================================================================

auto create_data_store(const DatabaseConfig& config) -> unique_ptr<DataStore> {
    return std::make_unique<DataStore>(config);
}

auto create_data_store(const Config& config) -> unique_ptr<DataStore> {
    return std::make_unique<DataStore>(config.database);
}

auto create_data_store_from_env() -> unique_ptr<DataStore> {
    auto db_config = load_database_config_from_env();
    if (db_config) {
        return std::make_unique<DataStore>(*db_config);
    }
    auto config = load_config();
    return std::make_unique<DataStore>(config.database);
}

} // namespace finkit::data
