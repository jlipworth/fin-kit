module;

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sw/redis++/redis++.h>
#include <system_error>
#include <vector>

module finkit.stream;

namespace finkit::stream {

namespace {

constexpr long long MAXLEN = 10'000;
constexpr long long READ_COUNT = 100;

// Parse the whole string as a number; trailing garbage is an error.
template <typename T> auto parse_full(std::string_view text) -> std::optional<T> {
    T value{};
    const auto* end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end)
        return std::nullopt;
    return value;
}

void ensure_group(redis::Redis& r, const std::string& stream, const std::string& start) {
    try {
        r.xgroup_create(stream, GROUP, start, true); // mkstream=true
    } catch (const redis::ReplyError& e) {
        // Already existing is success; NOAUTH/WRONGTYPE/READONLY etc. are not.
        if (std::string_view{e.what()}.find("BUSYGROUP") == std::string_view::npos)
            throw;
    }
}

} // namespace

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

// The pipeline is wrapped in MULTI/EXEC because a bare pipeline would still run
// the XACKs after a rejected XADD (e.g. OOM), losing those inputs.
void flush(redis::Redis& r, const Batch& batch) {
    // Reuse the pooled connection; the default opens a new one per pipeline.
    auto pipe = r.pipeline(false);
    pipe.command("MULTI");
    Fields fields;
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

Processor::Processor(redis::Redis& r, const std::vector<std::string>& input_streams,
                     std::chrono::milliseconds window)
    : redis_{r}, window_{window}, last_calc_{Clock::now()} {
    for (const auto& s : input_streams) {
        pending_ids_.emplace_back(s, "0");
        new_ids_.emplace_back(s, ">");
    }
}

void Processor::step() {
    try {
        process();
    } catch (const std::exception& e) {
        // Drop in-memory state and rebuild it from the PEL.
        if (std::string_view{e.what()}.find("NOGROUP") != std::string_view::npos)
            groups_ready_ = false;
        batch_.clear();
        drain_pending_ = true;
        throw;
    }
}

void Processor::ensure_groups() {
    if (groups_ready_)
        return;
    for (const auto& [stream, id] : new_ids_)
        ensure_group(redis_, stream, group_start_);
    groups_ready_ = true;
    group_start_ = "0";
}

void Processor::process() {
    ensure_groups();

    // Reading pending entries never blocks. New reads block until data
    // arrives or, if a batch is accumulating, until its window expires.
    const auto& stream_ids = drain_pending_ ? pending_ids_ : new_ids_;
    auto block = window_;
    if (!batch_.empty()) {
        auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - last_calc_);
        // At least 1ms: BLOCK 0 would wait forever.
        block = std::clamp(window_ - elapsed, std::chrono::milliseconds(1), window_);
    }

    results_.clear();
    redis_.xreadgroup(GROUP, CONSUMER, stream_ids.begin(), stream_ids.end(), block, READ_COUNT,
                      std::inserter(results_, results_.end()));

    const auto item_count = collect(results_, batch_);
    if (drain_pending_ && item_count == 0)
        drain_pending_ = false;

    // New messages are conflated per window. Pending pages are flushed
    // immediately: the ACK is what advances the next "0" read.
    auto now = Clock::now();
    if (!batch_.empty() && (drain_pending_ || now - last_calc_ >= window_)) {
        flush(redis_, batch_);
        batch_.clear();
        last_calc_ = now;
    }
}

} // namespace finkit::stream
