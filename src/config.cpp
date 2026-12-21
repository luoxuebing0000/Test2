#include "disk_cleaner/config.hpp"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <set>
#include <stdexcept>

namespace disk_cleaner {
namespace {

using YAML::Node;
namespace fs = std::filesystem;

void require(bool valid, const std::string& message) {
    if (!valid) throw std::invalid_argument(message);
}

// A misspelt protection rule or a duplicate dry_run must never silently fall back.
void keys(const Node& node, std::initializer_list<std::string> allowed) {
    require(node.IsMap(), "expected YAML map");
    std::set<std::string> seen;
    for (const auto& entry : node) {
        const auto key = entry.first.as<std::string>();
        require(std::find(allowed.begin(), allowed.end(), key) != allowed.end(),
                "unknown option: " + key);
        require(seen.insert(key).second, "duplicate option: " + key);
    }
}

template <typename T>
T read(const Node& node, const std::string& key) {
    const auto field = node[key];
    require(field && field.IsScalar() && field.Scalar().find('\0') == std::string::npos,
            "expected scalar: " + key);
    return field.as<T>();
}

template <typename T>
void option(const Node& node, const std::string& key, T& value) {
    if (node[key]) value = read<T>(node, key);
}

void percent(double value) {
    require(value >= 0 && value <= 100, "percentage must be in [0, 100]");
}

std::uint64_t bytes(const Node& node, const std::string& key) {
    const auto size = read<long double>(node, key) * (1ULL << 30);
    require(size >= 0 && size < std::ldexp(1.L, 64), "invalid size: " + key);
    return static_cast<std::uint64_t>(size);
}

std::string checked_path(const std::string& text, bool absolute, bool directory) {
    fs::path path(text);
    require(!text.empty() && text.find('\0') == std::string::npos &&
            path.is_absolute() == absolute, "invalid path: " + text);
    for (const auto& part : path)
        require(part != "." && part != "..", "unsafe path: " + text);
    if (directory && !path.has_filename()) path = path.parent_path();
    require(path.has_filename(), "missing name or unsafe root: " + text);
    return path.generic_string();
}

bool within(const std::string& path, const std::string& root) {
    return path == root || path.compare(0, root.size() + 1, root + "/") == 0;
}

std::vector<std::string> protected_paths(const Node& items, bool directory = false) {
    std::vector<std::string> result;
    if (items) {
        require(items.IsSequence(), "expected list of protection rules");
        for (const auto& item : items) {
            require(item.IsScalar(), "invalid protection rule");
            result.push_back(checked_path(item.Scalar(), false, directory));
        }
    }
    return result;
}

DirectoryConfig parse_directory(const Node& node) {
    keys(node, {"path", "enabled", "priority", "recursive", "max_size_gb", "target_size_gb",
                "protected"});
    DirectoryConfig dir;
    dir.path = checked_path(read<std::string>(node, "path"), true, true);
    option(node, "enabled", dir.enabled);
    option(node, "priority", dir.priority);
    option(node, "recursive", dir.recursive);
    dir.max_bytes = bytes(node, "max_size_gb");
    dir.target_bytes = bytes(node, "target_size_gb");
    require(dir.max_bytes > 0 && dir.target_bytes <= dir.max_bytes,
            "require 0 <= target_size_gb <= max_size_gb and nonzero maximum: " + dir.path);
    if (const auto rules = node["protected"]) {
        keys(rules, {"files", "patterns", "directories"});
        dir.protected_paths = {protected_paths(rules["files"]), protected_paths(rules["patterns"]),
                               protected_paths(rules["directories"], true)};
    }
    return dir;
}

DynamicConfig parse_dynamic(const Node& node) {
    keys(node, {"enabled", "levels"});
    DynamicConfig config;
    config.enabled = node["enabled"] ? read<bool>(node, "enabled") : true;
    if (!config.enabled && !node["levels"]) return config;
    const auto levels = node["levels"];
    require(levels && levels.IsSequence(), "dynamic_capacity.levels must be a list");
    for (const auto& level : levels) {
        keys(level, {"free_percent_min", "factor"});
        const auto threshold = read<double>(level, "free_percent_min");
        const auto factor = read<double>(level, "factor");
        percent(threshold);
        require(std::isfinite(factor) && factor > 0, "factor must be finite and positive");
        config.levels.push_back({threshold, factor});
    }
    auto& sorted = config.levels;
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        return a.free_percent_min > b.free_percent_min;
    });
    for (std::size_t i = 1; i < sorted.size(); ++i)
        require(sorted[i].free_percent_min != sorted[i - 1].free_percent_min,
                "duplicate dynamic capacity threshold");
    require(!config.enabled || (!sorted.empty() && sorted.back().free_percent_min == 0),
            "dynamic capacity requires a 0% tier");
    return config;
}

FilenameTime parse_filename(const Node& node) {
    const auto pattern = read<std::string>(node, "regex");
    const auto date = read<std::size_t>(node, "date_group");
    const auto time = read<std::size_t>(node, "time_group");
    const auto format = read<std::string>(node, "format");
    std::regex regex(pattern);
    require(date && time && date != time && std::max(date, time) <= regex.mark_count(),
            "filename_time requires two valid capture groups");

    // Probe the requested local calendar format, including all components.
    std::tm probe{};
    probe.tm_year = 124;
    probe.tm_mon = 1;
    probe.tm_mday = 29;
    probe.tm_hour = 23;
    probe.tm_min = 47;
    probe.tm_sec = 52;
    char rendered[256];
    std::tm parsed{};
    require(std::strftime(rendered, sizeof rendered, format.c_str(), &probe) != 0,
            "invalid filename_time.format");
    const auto* end = strptime(rendered, format.c_str(), &parsed);
    require(end && !*end && parsed.tm_year == probe.tm_year && parsed.tm_mon == probe.tm_mon &&
            parsed.tm_mday == probe.tm_mday && parsed.tm_hour == probe.tm_hour &&
            parsed.tm_min == probe.tm_min && parsed.tm_sec == probe.tm_sec,
            "filename_time.format needs a complete local date and time");
    return {std::move(regex), date, time, format};
}

RetentionConfig parse_retention(const Node& node) {
    keys(node, {"enabled", "max_age_days", "match_mode", "timezone", "filename_time", "mtime"});
    RetentionConfig config;
    config.enabled = node["enabled"] ? read<bool>(node, "enabled") : true;
    if (node["max_age_days"]) {
        const auto seconds = std::round(read<long double>(node, "max_age_days") * 86400);
        require(seconds >= 1 && seconds <= std::numeric_limits<std::time_t>::max(),
                "invalid retention.max_age_days");
        config.max_age_seconds = static_cast<std::time_t>(seconds);
    }
    if (node["match_mode"]) {
        const auto mode = read<std::string>(node, "match_mode");
        require(mode == "AND" || mode == "OR", "match_mode must be AND or OR");
        config.match_mode = mode == "AND" ? MatchMode::And : MatchMode::Or;
    }
    require(!node["timezone"] || read<std::string>(node, "timezone") == "local",
            "only local timezone supported");
    if (const auto name = node["filename_time"]) {
        keys(name, {"enabled", "regex", "date_group", "time_group", "format"});
        if (read<bool>(name, "enabled")) {
            config.filename_time = parse_filename(name);
            config.mtime_enabled = false;
        }
    }
    if (const auto mtime = node["mtime"]) {
        keys(mtime, {"enabled"});
        config.mtime_enabled = read<bool>(mtime, "enabled");
    }
    require(config.mtime_enabled || config.filename_time, "no retention time condition enabled");
    return config;
}

}  // namespace

Config load_config(const std::string& path) {
    const auto documents = YAML::LoadAllFromFile(path);
    require(documents.size() == 1, "expected exactly one YAML document");
    const auto& root = documents.front();
    keys(root, {"global", "disk", "emergency", "dynamic_capacity", "retention", "cleaner",
                "directories"});
    Config config;
    if (const auto global = root["global"]) {
        keys(global, {"check_interval_seconds", "log_level", "audit_log", "dry_run"});
        auto& g = config.global;
        option(global, "check_interval_seconds", g.check_interval_seconds);
        option(global, "log_level", g.log_level);
        option(global, "audit_log", g.audit_log);
        option(global, "dry_run", g.dry_run);
        require(g.check_interval_seconds > 0, "check interval must be positive");
        require(std::set<std::string>{"trace", "debug", "info", "warn", "error", "critical", "off"}
                    .count(g.log_level), "invalid log_level");
        g.audit_log = checked_path(g.audit_log, true, false);
    }
    if (const auto disk = root["disk"]) {
        keys(disk, {"start_cleanup_percent", "target_free_percent"});
        option(disk, "start_cleanup_percent", config.disk.start_cleanup_percent);
        option(disk, "target_free_percent", config.disk.target_free_percent);
    }
    percent(config.disk.start_cleanup_percent);
    percent(config.disk.target_free_percent);
    require(config.disk.target_free_percent > config.disk.start_cleanup_percent,
            "target_free_percent must be greater than start_cleanup_percent");
    if (const auto emergency = root["emergency"]) {
        keys(emergency, {"allow_delete_unexpired", "critical_free_percent"});
        option(emergency, "allow_delete_unexpired", config.emergency.allow_delete_unexpired);
        option(emergency, "critical_free_percent", config.emergency.critical_free_percent);
        percent(config.emergency.critical_free_percent);
    }
    if (root["dynamic_capacity"]) config.dynamic_capacity = parse_dynamic(root["dynamic_capacity"]);
    if (root["retention"]) config.retention = parse_retention(root["retention"]);
    if (const auto cleaner = root["cleaner"]) {
        keys(cleaner, {"max_files_per_cycle", "max_delete_bytes_per_cycle",
                       "remove_empty_directories", "follow_symlinks", "cross_filesystem"});
        auto& c = config.cleaner;
        option(cleaner, "max_files_per_cycle", c.max_files_per_cycle);
        option(cleaner, "max_delete_bytes_per_cycle", c.max_delete_bytes_per_cycle);
        option(cleaner, "remove_empty_directories", c.remove_empty_directories);
        option(cleaner, "cross_filesystem", c.cross_filesystem);
        require(c.max_files_per_cycle > 0, "max_files_per_cycle must be positive");
        require(!cleaner["follow_symlinks"] || !read<bool>(cleaner, "follow_symlinks"),
                "follow_symlinks must be false");
    }
    const auto directories = root["directories"];
    require(directories && directories.IsSequence() && directories.size(), "no directories");
    const std::string lock_path = "/run/lock/disk-cleaner.lock";
    const auto& log = config.global.audit_log;
    require(log != lock_path, "audit_log conflicts with lock");
    const auto source = fs::canonical(path);
    const auto spelling = fs::absolute(path).lexically_normal().generic_string();
    // Include relative paths, symlink targets and hard links to the selected YAML.
    for (const auto& candidate : {log, log + ".1"}) {
        std::error_code ec;
        require(candidate != spelling && candidate != source &&
                !fs::equivalent(source, candidate, ec), "configuration conflicts with audit log");
    }
    for (const auto& node : directories) {
        auto dir = parse_directory(node);
        for (const auto& level : config.dynamic_capacity.levels) {
            const auto scaled = static_cast<long double>(dir.max_bytes) * level.factor;
            require(scaled >= 1 && scaled < std::ldexp(1.L, 64),
                    "dynamic maximum outside byte range: " + dir.path);
        }
        require(!within(log, dir.path) && !within(lock_path, dir.path),
                "managed path contains audit log or lock: " + dir.path);
        require(!dir.enabled || (!within(source.generic_string(), dir.path) &&
                                !within(spelling, dir.path)),
                "configuration is inside managed directory: " + dir.path);
        for (const auto& other : config.directories)
            require(!within(dir.path, other.path) && !within(other.path, dir.path),
                    "overlapping directories: " + dir.path + " and " + other.path);
        config.directories.push_back(std::move(dir));
    }
    return config;
}

}  // namespace disk_cleaner
