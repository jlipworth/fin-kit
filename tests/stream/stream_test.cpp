#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <sw/redis++/redis++.h>
#include <unistd.h>
#include <utility>
#include <vector>

import finkit.stream;

namespace {

using namespace finkit::stream;
using namespace std::chrono_literals;

TEST(ParseQuoteTest, RequiresFinitePriceAndTimestamp) {
    auto quote = parse_quote({{"price", "110.5"}, {"timestamp", "17"}, {"other", "x"}});
    ASSERT_TRUE(quote.has_value());
    EXPECT_DOUBLE_EQ(quote->price, 110.5);
    EXPECT_EQ(quote->timestamp, 17);

    EXPECT_FALSE(parse_quote({{"price", "110.5"}}));
    EXPECT_FALSE(parse_quote({{"timestamp", "17"}}));
    for (const char* price : {"", "nan", "inf", "110.5x"})
        EXPECT_FALSE(parse_quote({{"price", price}, {"timestamp", "17"}})) << price;
    EXPECT_FALSE(parse_quote({{"price", "110.5"}, {"timestamp", "1.5"}}));
}

TEST(CollectTest, KeepsLatestQuoteAndAcksEverything) {
    ReadResults results;
    results["market:futures:TY"] = {
        {"1-0", Fields{{"price", "110"}, {"timestamp", "1"}}},
        {"2-0", Fields{{"price", "111"}, {"timestamp", "2"}}},
        {"3-0", Fields{{"price", "bad"}, {"timestamp", "3"}}},
        {"4-0", std::nullopt}, // trimmed
    };
    results["market:futures:US"] = {};

    Batch batch;
    EXPECT_EQ(collect(results, batch), 4U);
    ASSERT_EQ(batch.quotes.size(), 1U);
    EXPECT_DOUBLE_EQ(batch.quotes.at("TY").price, 111);
    EXPECT_EQ(batch.acks.at("market:futures:TY").size(), 4U);
}

// ============================================================================
// Integration Tests — require a throwaway Redis, e.g.
//   FINKIT_TEST_REDIS_URL=redis://127.0.0.1:6379
// Not REDIS_HOST, so that a real server in the environment is never used.
// One test limits the server's memory for a moment, which would disturb others.
// ============================================================================

class StreamRedisTest : public ::testing::Test {
protected:
    void SetUp() override {
        const char* url = std::getenv("FINKIT_TEST_REDIS_URL");
        if (url == nullptr || *url == '\0')
            GTEST_SKIP() << "Redis not configured (set FINKIT_TEST_REDIS_URL)";
        redis_ = std::make_unique<redis::Redis>(url);

        // Tests may run in parallel processes, so each has its own streams.
        const auto id = std::to_string(::getpid());
        codes_ = {"A" + id, "B" + id};
        for (const auto& code : codes_)
            inputs_.push_back("market:futures:" + code);
        delete_streams();
    }

    void TearDown() override {
        if (redis_) {
            redis_->command("CONFIG", "SET", "maxmemory", "0");
            delete_streams();
        }
    }

    void delete_streams() {
        for (std::size_t i = 0; i < codes_.size(); ++i)
            redis_->del({inputs_[i], output(i)});
    }

    auto output(std::size_t i) const -> std::string { return "calc:implied_rate:" + codes_[i]; }

    auto publish(std::size_t i, const std::string& price,
                 const std::string& timestamp = "1") -> std::string {
        Fields fields{{"price", price}, {"timestamp", timestamp}};
        return redis_->xadd(inputs_[i], "*", fields.begin(), fields.end());
    }

    // The "price" of each calculation published for an instrument.
    auto calculated(std::size_t i) -> std::vector<double> {
        std::vector<Item> items;
        redis_->xrange(output(i), "-", "+", std::back_inserter(items));
        std::vector<double> prices;
        for (const auto& [id, fields] : items)
            prices.push_back(parse_quote(*fields).value().price);
        return prices;
    }

    auto pending(std::size_t i) -> long long {
        auto reply = redis_->command("XPENDING", inputs_[i], GROUP);
        return reply->element[0]->integer;
    }

    auto processor() -> Processor { return {*redis_, inputs_, 1ms}; }

    // A batch of everything not yet delivered to the group.
    auto read_batch() -> Batch {
        std::vector<Field> ids;
        for (const auto& input : inputs_) {
            redis_->command("XGROUP", "CREATE", input, GROUP, "0", "MKSTREAM");
            ids.emplace_back(input, ">");
        }
        ReadResults results;
        redis_->xreadgroup(GROUP, CONSUMER, ids.begin(), ids.end(), 100,
                           std::inserter(results, results.end()));
        Batch batch;
        collect(results, batch);
        return batch;
    }

    std::unique_ptr<redis::Redis> redis_;
    std::vector<std::string> codes_;
    std::vector<std::string> inputs_;
};

TEST_F(StreamRedisTest, FlushPublishesAndAcks) {
    publish(0, "110.5", "17");
    publish(1, "bad");
    flush(*redis_, read_batch());

    std::vector<Item> items;
    redis_->xrange(output(0), "-", "+", std::back_inserter(items));
    ASSERT_EQ(items.size(), 1U);
    const Fields expected{{"rate", "-10.500000"}, {"price", "110.500000"}, {"timestamp", "17"}};
    EXPECT_EQ(*items[0].second, expected);
    EXPECT_EQ(pending(0), 0);
    EXPECT_TRUE(calculated(1).empty());
    EXPECT_EQ(pending(1), 0); // malformed input is not retried
}

TEST_F(StreamRedisTest, FlushKeepsInputsPendingWhenRedisIsOutOfMemory) {
    publish(0, "110.5");
    const auto batch = read_batch();
    redis_->command("CONFIG", "SET", "maxmemory", "1");
    try {
        flush(*redis_, batch);
        FAIL() << "expected an exception";
    } catch (const redis::Error& e) {
        EXPECT_NE(std::string{e.what()}.find("OOM"), std::string::npos) << e.what();
    }
    redis_->command("CONFIG", "SET", "maxmemory", "0");
    EXPECT_EQ(pending(0), 1);
    EXPECT_TRUE(calculated(0).empty());
}

TEST_F(StreamRedisTest, FlushSettlesInputsWhoseOutputCannotBeWritten) {
    publish(0, "110.5");
    publish(1, "111.5");
    redis_->set(output(0), "not a stream");
    flush(*redis_, read_batch());
    EXPECT_EQ(pending(0), 0);
    EXPECT_EQ(calculated(1), std::vector<double>{111.5});
}

TEST_F(StreamRedisTest, FlushThrowsWhenAcksFail) {
    publish(0, "110.5");
    const auto batch = read_batch();
    redis_->set(inputs_[0], "not a stream");
    EXPECT_THROW(flush(*redis_, batch), std::exception);
}

TEST_F(StreamRedisTest, ProcessorStartsWithNewMessagesOnly) {
    publish(0, "1");
    auto p = processor();
    p.step(); // creates the groups
    publish(0, "2");
    for (int i = 0; i < 3; ++i)
        p.step();
    EXPECT_EQ(calculated(0), std::vector<double>{2});
    EXPECT_EQ(pending(0), 0);
}

TEST_F(StreamRedisTest, ProcessorRecoversMessagesPendingFromAPreviousRun) {
    publish(0, "1");
    read_batch(); // delivered, but the process died before calculating
    auto p = processor();
    for (int i = 0; i < 3; ++i)
        p.step();
    EXPECT_EQ(calculated(0), std::vector<double>{1});
    EXPECT_EQ(pending(0), 0);
}

TEST_F(StreamRedisTest, ProcessorCalculatesMessagesPublishedWhileItsGroupWasLost) {
    auto p = processor();
    p.step();
    redis_->del(inputs_[0]); // Redis restarted without its data
    publish(0, "2");
    EXPECT_THROW(
        {
            for (int i = 0; i < 3; ++i)
                p.step();
        },
        redis::Error);
    publish(0, "3"); // while the caller waits before trying again
    for (int i = 0; i < 3; ++i)
        p.step();
    EXPECT_EQ(calculated(0), std::vector<double>{3}); // the latest in the window
    EXPECT_EQ(pending(0), 0);
}

} // namespace
