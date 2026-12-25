#pragma once

#include <chrono>

namespace finkit::test {

/// UTC timestamp. Unlike std::mktime this does not depend on the host timezone
/// or DST, matching the UTC day boundaries used by the trading, risk and
/// backtest engines.
[[nodiscard]] inline auto make_timestamp(int year, unsigned month, unsigned day, int hour = 0,
                                         int minute = 0)
    -> std::chrono::time_point<std::chrono::system_clock, std::chrono::nanoseconds> {
    const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{month},
                                           std::chrono::day{day}};
    return std::chrono::sys_days{date} + std::chrono::hours{hour} + std::chrono::minutes{minute};
}

} // namespace finkit::test
