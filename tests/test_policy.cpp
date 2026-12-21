#include "disk_cleaner/policy.hpp"

#include <gtest/gtest.h>

namespace disk_cleaner {
namespace {

TEST(DynamicCapacity, MatchesHighestInclusiveThresholdAndScalesBothLimits) {
    const auto config = load_config("config/config.yaml");
    const auto& dir = config.directories.front();
    constexpr std::uint64_t gib = 1ULL << 30;
    for (const auto& [percent, expected_max, expected_target] :
         std::vector<std::tuple<double, double, double>>{
             {60, 20, 15}, {50, 20, 15}, {40, 16, 12}, {30, 16, 12},
             {20, 10, 7.5}, {15, 10, 7.5}, {10, 4, 3}, {0, 4, 3}}) {
        SCOPED_TRACE(percent);
        const auto limit = dynamic_capacity(dir, config.dynamic_capacity, percent);
        EXPECT_EQ(limit.max_bytes, expected_max * gib);
        EXPECT_EQ(limit.target_bytes, expected_target * gib);
    }
    EXPECT_EQ(dynamic_capacity(dir, DynamicConfig{}, 0).max_bytes, 20 * gib);
}

TEST(Retention, BoundaryIsStrictToSecond) {
    RetentionConfig rule;
    rule.enabled = true;
    const std::time_t now = 1700000000;
    const auto cutoff = now - rule.max_age_seconds;
    EXPECT_FALSE(expired(rule, "log", cutoff, now));
    EXPECT_TRUE(expired(rule, "log", cutoff - 1, now));
    EXPECT_FALSE(expired(rule, "log", now + 10, now));
    rule.enabled = false;
    EXPECT_FALSE(expired(rule, "log", 0, now));
}

TEST(Retention, FormatMayPlaceTimeBeforeDate) {
    RetentionConfig rule;
    rule.enabled = true;
    rule.mtime_enabled = false;
    rule.filename_time = FilenameTime{std::regex(R"((\d{6})_(\d{8}))"), 2, 1, "%H%M%S_%Y%m%d"};
    EXPECT_TRUE(expired(rule, "run-230101_20000101.log", 1700000000, 1700000000));
    EXPECT_FALSE(expired(rule, "run-230101_20500101.log", 0, 1700000000));
}

TEST(Retention, CombinesLocalCalendarAndMtimeWithoutNormalizingInvalidDates) {
    auto rule = load_config("config/config.yaml").retention;
    std::tm local{};
    local.tm_year = 126;
    local.tm_mon = 11;
    local.tm_mday = 13;
    local.tm_hour = 22;
    local.tm_min = 7;
    local.tm_sec = 26;
    local.tm_isdst = -1;
    const auto file_time = std::mktime(&local);
    const auto now = file_time + rule.max_age_seconds + 1;
    constexpr auto old = "control.ubuntu.nvidia.log.ERROR.20261213-220726.5845";
    constexpr auto young = "control.INFO.20261213-220727.55";
    EXPECT_TRUE(expired(rule, old, now, now));
    EXPECT_TRUE(expired(rule, young, file_time, now));
    EXPECT_FALSE(expired(rule, young, now, now));
    EXPECT_TRUE(expired(rule, "bad", file_time, now));

    rule.match_mode = MatchMode::And;
    EXPECT_TRUE(expired(rule, old, file_time, now));
    EXPECT_FALSE(expired(rule, young, file_time, now));
    EXPECT_FALSE(expired(rule, old, now, now));
    EXPECT_FALSE(expired(rule, "bad", file_time, now));

    rule.mtime_enabled = false;
    EXPECT_TRUE(expired(rule, old, now, now));
    EXPECT_FALSE(expired(rule, young, file_time, now));
    EXPECT_FALSE(expired(rule, "control.ERROR.20250229-000000.1", file_time, now));
    EXPECT_FALSE(expired(rule, "control.ERROR.20010101-250000.1", file_time, now));
    EXPECT_TRUE(expired(rule, "control.ERROR.20240229-000000.1", now, now));
}

}  // namespace
}  // namespace disk_cleaner
