module;

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <sw/redis++/redis++.h>
#include <unordered_map>
#include <utility>
#include <vector>

export module finkit.stream;

export namespace finkit::stream {

namespace redis = sw::redis;
using Clock = std::chrono::steady_clock;

using Field = std::pair<std::string, std::string>;
using Fields = std::vector<Field>;
// Fields are nil when a pending entry has since been trimmed from the stream.
using Item = std::pair<std::string, redis::Optional<Fields>>;
using ReadResults = std::unordered_map<std::string, std::vector<Item>>;

inline const std::string GROUP = "finkit";
inline const std::string CONSUMER = "finkit-1";

struct FuturesQuote {
    double price{};
    long long timestamp{};
};

// A quote is usable only if both fields are present, well-formed and finite.
auto parse_quote(const Fields& fields) -> std::optional<FuturesQuote>;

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
auto collect(const ReadResults& results, Batch& batch) -> std::size_t;

// Publish calculations for the batch and ACK its inputs in one round trip.
// If this throws, the inputs are still pending and will be redelivered.
void flush(redis::Redis& r, const Batch& batch);

// Consumes quote streams and publishes "calc:implied_rate:<code>".
class Processor {
public:
    // New messages are conflated: only the latest quote per code in each window
    // is calculated.
    Processor(redis::Redis& r, const std::vector<std::string>& input_streams,
              std::chrono::milliseconds window);

    // One iteration: read, and calculate if the window has passed. Blocks for
    // at most the window. After an exception, call it again to resume: nothing
    // read so far is lost, but wait first, because the cause may persist.
    void step();

private:
    void process();
    void ensure_groups();

    redis::Redis& redis_;
    std::vector<Field> pending_ids_; // "0": this consumer's unacked entries
    std::vector<Field> new_ids_;     // ">": never-delivered entries
    std::chrono::milliseconds window_;
    Clock::time_point last_calc_;
    ReadResults results_;
    Batch batch_;

    // Groups are created by step() so that a Redis outage at startup, or a
    // restart that loses them, is retried like any other error.
    bool groups_ready_{false};

    // Where a new group starts reading. The first time, only new messages
    // matter. If a group is lost later, start from the beginning, because
    // messages may have arrived since; some may be calculated twice.
    std::string group_start_{"$"};

    // Entries delivered but never ACKed (previous crash, lost reply, failed
    // flush) are reprocessed before new messages are read.
    bool drain_pending_{true};
};

} // namespace finkit::stream
