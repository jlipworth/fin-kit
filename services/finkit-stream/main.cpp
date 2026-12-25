#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sw/redis++/redis++.h>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace redis = sw::redis;
using Clock = std::chrono::steady_clock;

static std::atomic<bool> running{true};
void handle_signal(int) {
    running = false;
}

// ── Configuration ──────────────────────────────────────────────────────────

struct Config {
    std::string redis_host = "localhost";
    int redis_port = 6379;
    int calc_window_ms = 100;
};

Config load_config() {
    Config c;
    if (auto* v = std::getenv("REDIS_HOST"))
        c.redis_host = v;
    if (auto* v = std::getenv("REDIS_PORT"))
        c.redis_port = std::atoi(v);
    if (auto* v = std::getenv("FINKIT_STREAM_CALC_WINDOW_MS"))
        c.calc_window_ms = std::atoi(v);
    if (c.redis_port <= 0 || c.redis_port > 65535)
        c.redis_port = 6379;
    if (c.calc_window_ms <= 0)
        c.calc_window_ms = 100;
    return c;
}

// ── Stream helpers ─────────────────────────────────────────────────────────

static const std::string GROUP = "finkit";
static const std::string CONSUMER = "finkit-1";
static constexpr long long MAXLEN = 10'000;
static constexpr long long READ_COUNT = 100;
static constexpr auto ERROR_BACKOFF = std::chrono::seconds(2);

using Field = std::pair<std::string, std::string>;
using Fields = std::vector<Field>;
// Fields are nil when a pending entry has since been trimmed from the stream.
using Item = std::pair<std::string, redis::Optional<Fields>>;
using ReadResults = std::unordered_map<std::string, std::vector<Item>>;

void ensure_group(redis::Redis& r, const std::string& stream) {
    try {
        r.xgroup_create(stream, GROUP, "$", true); // mkstream=true
    } catch (const redis::ReplyError& e) {
        // Already existing is success; NOAUTH/WRONGTYPE/READONLY etc. are not.
        if (std::string_view{e.what()}.find("BUSYGROUP") == std::string_view::npos)
            throw;
    }
}

void ensure_groups(redis::Redis& r, const std::vector<std::string>& streams) {
    for (const auto& s : streams) {
        ensure_group(r, s);
    }
}

// ── Buffered market data ───────────────────────────────────────────────────

struct FuturesQuote {
    double price{};
    long long timestamp{};
};

// Parse the whole string as a number; trailing garbage is an error.
template <typename T> auto parse_full(std::string_view text) -> std::optional<T> {
    T value{};
    const auto* end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end)
        return std::nullopt;
    return value;
}

// A quote is usable only if both fields are present, well-formed and finite.
auto parse_quote(const Fields& fields) -> std::optional<FuturesQuote> {
    FuturesQuote quote;
    bool has_price = false;
    bool has_timestamp = false;
    for (const auto& [key, val] : fields) {
        if (key == "price") {
            auto price = parse_full<double>(val);
            if (!price || !std::isfinite(*price))
                return std::nullopt;
            quote.price = *price;
            has_price = true;
        } else if (key == "timestamp") {
            auto timestamp = parse_full<long long>(val);
            if (!timestamp)
                return std::nullopt;
            quote.timestamp = *timestamp;
            has_timestamp = true;
        }
    }
    if (!has_price || !has_timestamp)
        return std::nullopt;
    return quote;
}

// Messages read but not yet calculated and ACKed. Safe to discard at any time:
// everything in it is still in the group's pending entries list (PEL).
struct Batch {
    std::unordered_map<std::string, FuturesQuote> quotes;           // code → latest quote
    std::unordered_map<std::string, std::vector<std::string>> acks; // stream → entry ids

    auto empty() const -> bool { return quotes.empty() && acks.empty(); }
    void clear() {
        quotes.clear();
        acks.clear();
    }
};

// Merge a read into the batch. Returns the number of entries seen.
auto collect(const ReadResults& results, Batch& batch) -> std::size_t {
    std::size_t count = 0;
    for (const auto& [stream, items] : results) {
        if (items.empty())
            continue;
        // Extract instrument code from stream name: "market:futures:TY" → "TY"
        auto code = stream.substr(stream.rfind(':') + 1);
        auto& ids = batch.acks[stream];
        for (const auto& [id, fields] : items) {
            ++count;
            // Unusable entries are ACKed too; redelivery cannot fix them.
            ids.push_back(id);
            if (!fields)
                continue;
            if (auto quote = parse_quote(*fields)) {
                batch.quotes[code] = *quote;
            } else {
                std::cerr << "[finkit-stream] ignoring malformed quote " << id << " in " << stream
                          << "\n";
            }
        }
    }
    return count;
}

// ── Calculations ───────────────────────────────────────────────────────────

// Publish calculations for the batch and ACK its inputs in one round trip.
//
// The pipeline is wrapped in MULTI/EXEC because a bare pipeline would still run
// the XACKs after a rejected XADD (e.g. OOM), losing those inputs. If this
// throws, the inputs are still pending and will be redelivered.
void flush(redis::Redis& r, const Batch& batch, Fields& fields) {
    // Reuse the pooled connection; the default opens a new one per pipeline.
    auto pipe = r.pipeline(false);
    pipe.command("MULTI");
    for (const auto& [code, quote] : batch.quotes) {
        // PoC calculation: implied rate = 100 - price
        fields.clear();
        fields.emplace_back("rate", std::to_string(100.0 - quote.price));
        fields.emplace_back("price", std::to_string(quote.price));
        fields.emplace_back("timestamp", std::to_string(quote.timestamp));
        pipe.xadd("calc:implied_rate:" + code, "*", fields.begin(), fields.end(), MAXLEN, true);
    }
    for (const auto& [stream, ids] : batch.acks) {
        pipe.xack(stream, GROUP, ids.begin(), ids.end());
    }
    pipe.command("EXEC");

    auto replies = pipe.exec();
    // get() throws on an error reply. Check the queued commands before EXEC, so
    // the cause (OOM, READONLY, NOPERM, ...) is reported and not EXECABORT.
    const auto exec_index = replies.size() - 1;
    for (std::size_t i = 0; i < exec_index; ++i)
        replies.get(i);

    // EXEC returns one element per queued command: the XADDs, then the XACKs.
    const auto xack_offset = batch.quotes.size();
    const auto& result = replies.get(exec_index);
    if (result.type != REDIS_REPLY_ARRAY || result.elements != xack_offset + batch.acks.size())
        throw std::runtime_error{"unexpected EXEC reply"};

    for (std::size_t i = 0; i < result.elements; ++i) {
        const auto* reply = result.element[i];
        if (reply != nullptr && reply->type != REDIS_REPLY_ERROR)
            continue;
        const auto error = reply != nullptr ? std::string{reply->str, reply->len}
                                            : std::string{"missing reply in EXEC"};
        // The inputs are still pending. Throw so the caller backs off instead
        // of rereading and republishing them in a tight loop.
        if (i >= xack_offset)
            throw std::runtime_error{"XACK failed: " + error};
        // A failed XADD (e.g. WRONGTYPE on an output key) is permanent and does
        // not roll back the ACKs, so retrying would not help: report it.
        std::cerr << "[finkit-stream] command failed: " << error << "\n";
    }
}

// ── Main loop ──────────────────────────────────────────────────────────────

int main() {
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    auto config = load_config();
    const auto window = std::chrono::milliseconds(config.calc_window_ms);

    redis::ConnectionOptions conn_opts;
    conn_opts.host = config.redis_host;
    conn_opts.port = config.redis_port;
    conn_opts.connect_timeout = std::chrono::seconds(5);
    // Must outlast the XREADGROUP block time or every idle read times out.
    conn_opts.socket_timeout =
        std::max(std::chrono::milliseconds(5'000), window + std::chrono::milliseconds(2'000));
    conn_opts.keep_alive = true;

    redis::ConnectionPoolOptions pool_opts;
    pool_opts.size = 1;

    std::cout << "[finkit-stream] connecting to Redis at " << config.redis_host << ":"
              << config.redis_port << "\n";
    redis::Redis r(conn_opts, pool_opts);

    // Streams to consume — treasury futures from mock publisher or LSEG adapter
    const std::vector<std::string> input_streams = {
        "market:futures:TU",
        "market:futures:FV",
        "market:futures:TY",
        "market:futures:US",
    };
    std::vector<Field> pending_ids; // "0": this consumer's unacked entries
    std::vector<Field> new_ids;     // ">": never-delivered entries
    for (const auto& s : input_streams) {
        pending_ids.emplace_back(s, "0");
        new_ids.emplace_back(s, ">");
    }

    std::cout << "[finkit-stream] listening on " << input_streams.size()
              << " streams (window=" << config.calc_window_ms << "ms)\n";

    auto last_calc = Clock::now();
    auto last_heartbeat = Clock::now();
    ReadResults results;
    Batch batch;
    Fields fields;

    // Groups are created inside the loop so a Redis outage at startup, or a
    // restart that loses them, is retried like any other error.
    bool groups_ready = false;

    // Entries delivered but never ACKed (previous crash, lost reply, failed
    // flush) are reprocessed before new messages are read.
    bool drain_pending = true;

    // After any failure, drop in-memory state and rebuild it from the PEL.
    auto recover = [&](std::string_view what, const std::exception& e) {
        std::cerr << "[finkit-stream] " << what << " error: " << e.what() << "\n";
        if (std::string_view{e.what()}.find("NOGROUP") != std::string_view::npos)
            groups_ready = false;
        batch.clear();
        drain_pending = true;
        std::this_thread::sleep_for(ERROR_BACKOFF);
    };

    while (running) {
        if (!groups_ready) {
            try {
                ensure_groups(r, input_streams);
                groups_ready = true;
            } catch (const redis::Error& e) {
                recover("group create", e);
                continue;
            }
        }

        // Reading pending entries never blocks. New reads block until data
        // arrives or, if a batch is accumulating, until its window expires.
        const auto& stream_ids = drain_pending ? pending_ids : new_ids;
        auto block = window;
        if (!batch.empty()) {
            auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - last_calc);
            // At least 1ms: BLOCK 0 would wait forever.
            block = std::clamp(window - elapsed, std::chrono::milliseconds(1), window);
        }

        results.clear();
        try {
            r.xreadgroup(GROUP, CONSUMER, stream_ids.begin(), stream_ids.end(), block, READ_COUNT,
                         std::inserter(results, results.end()));
        } catch (const redis::Error& e) {
            recover("XREADGROUP", e);
            continue;
        }

        const auto item_count = collect(results, batch);
        if (drain_pending && item_count == 0)
            drain_pending = false;

        // New messages are conflated per window. Pending pages are flushed
        // immediately: the ACK is what advances the next "0" read.
        auto now = Clock::now();
        if (!batch.empty() && (drain_pending || now - last_calc >= window)) {
            try {
                flush(r, batch, fields);
            } catch (const std::exception& e) {
                recover("calculation/XACK", e);
                continue;
            }
            batch.clear();
            last_calc = now;
        }

        // Heartbeat every 2 seconds
        if (now - last_heartbeat >= std::chrono::seconds(2)) {
            auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
            fields.clear();
            fields.emplace_back("status", "ok");
            fields.emplace_back("timestamp", std::to_string(ts));
            try {
                r.xadd("heartbeat:finkit-stream", "*", fields.begin(), fields.end(), 1000LL, true);
            } catch (const redis::Error& e) {
                std::cerr << "[finkit-stream] heartbeat error: " << e.what() << "\n";
            }
            last_heartbeat = now;
        }
    }

    std::cout << "\n[finkit-stream] shutting down\n";
    return 0;
}
