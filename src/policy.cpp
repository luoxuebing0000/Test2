#include "disk_cleaner/policy.hpp"

#include <algorithm>
#include <stdexcept>

namespace disk_cleaner {

Capacity dynamic_capacity(const DirectoryConfig& directory, const DynamicConfig& config,
                          double free_percent) {
    if (!config.enabled) return {directory.max_bytes, directory.target_bytes};
    for (const auto& level : config.levels) {
        if (free_percent >= level.free_percent_min) {
            const long double factor = level.factor;
            return {static_cast<std::uint64_t>(directory.max_bytes * factor),
                    static_cast<std::uint64_t>(directory.target_bytes * factor)};
        }
    }
    throw std::invalid_argument("no matching dynamic capacity tier");
}

namespace {

std::optional<std::time_t> filename_time(const FilenameTime& rule, const std::string& name) {
    std::smatch match;
    if (!std::regex_search(name, match, rule.regex)) return {};
    const auto& date = match[rule.date_group];
    const auto& time = match[rule.time_group];
    if (!date.length() || !time.length() ||
        (date.first < time.second && time.first < date.second)) return {};

    // Keep the separator between the two captures, e.g. 20261213-220726.
    const std::string input(std::min(date.first, time.first), std::max(date.second, time.second));
    std::tm local{};
    local.tm_isdst = -1;
    const auto* end = strptime(input.c_str(), rule.format.c_str(), &local);
    if (!end || *end) return {};

    // mktime normalizes impossible dates and gaps at DST changes. Reject them.
    const auto stamp = std::mktime(&local);
    char canonical[256];
    if (stamp == -1 || !std::strftime(canonical, sizeof canonical, rule.format.c_str(), &local) ||
        input != canonical) return {};
    return stamp;
}

}  // namespace

bool expired(const RetentionConfig& config, const std::string& basename,
             std::time_t mtime, std::time_t now) {
    if (!config.enabled) return false;
    const auto old = [&](std::time_t t) {
        return std::difftime(now, t) > config.max_age_seconds;
    };
    if (!config.filename_time) return config.mtime_enabled && old(mtime);
    const auto parsed = filename_time(*config.filename_time, basename);
    const bool by_name = parsed && old(*parsed);
    if (!config.mtime_enabled) return by_name;
    if (config.match_mode == MatchMode::And) return old(mtime) && by_name;
    return old(mtime) || by_name;
}

}  // namespace disk_cleaner
