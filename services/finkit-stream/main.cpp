#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <sw/redis++/redis++.h>
#include <thread>
#include <vector>

import finkit.stream;

namespace redis = sw::redis;
using Clock = std::chrono::steady_clock;

static constexpr auto ERROR_BACKOFF = std::chrono::seconds(2);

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

    std::cout << "[finkit-stream] listening on " << input_streams.size()
              << " streams (window=" << config.calc_window_ms << "ms)\n";

    finkit::stream::Processor processor{r, input_streams, window};
    auto last_heartbeat = Clock::now();

    while (running) {
        try {
            processor.step();
        } catch (const std::exception& e) {
            std::cerr << "[finkit-stream] error: " << e.what() << "\n";
            std::this_thread::sleep_for(ERROR_BACKOFF);
            continue;
        }

        // Heartbeat every 2 seconds
        const auto now = Clock::now();
        if (now - last_heartbeat >= std::chrono::seconds(2)) {
            auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
            const finkit::stream::Fields fields{{"status", "ok"},
                                                {"timestamp", std::to_string(ts)}};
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
