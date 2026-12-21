#pragma once

#include <cstdint>
#include <ctime>
#include <optional>
#include <regex>
#include <string>
#include <vector>

namespace disk_cleaner {

struct GlobalConfig {
    int check_interval_seconds = 60;
    std::string log_level = "info";
    std::string audit_log = "/var/log/disk-cleaner/audit.jsonl";
    bool dry_run = true;
};

struct DiskConfig {
    double start_cleanup_percent = 20;
    double target_free_percent = 35;
};

struct EmergencyConfig {
    bool allow_delete_unexpired = false;
    double critical_free_percent = 5;
};

struct CleanerConfig {
    std::uint64_t max_files_per_cycle = 10000;
    std::uint64_t max_delete_bytes_per_cycle = 0;
    bool remove_empty_directories = true;
    bool cross_filesystem = false;
};

struct Protection {
    std::vector<std::string> files, patterns, directories;
};

struct DirectoryConfig {
    std::string path;
    bool enabled = true;
    int priority = 0;
    bool recursive = true;
    std::uint64_t max_bytes = 0;
    std::uint64_t target_bytes = 0;
    Protection protected_paths;
};

struct CapacityLevel {
    double free_percent_min;
    double factor;
};

struct DynamicConfig {
    bool enabled = false;
    std::vector<CapacityLevel> levels;  // Descending by free_percent_min
};

struct FilenameTime {
    std::regex regex;
    std::size_t date_group;
    std::size_t time_group;
    std::string format;
};

enum class MatchMode { And, Or };

struct RetentionConfig {
    bool enabled = false;
    bool mtime_enabled = true;
    std::time_t max_age_seconds = 7 * 86400;
    MatchMode match_mode = MatchMode::Or;
    std::optional<FilenameTime> filename_time;
};

struct Config {
    GlobalConfig global;
    DiskConfig disk;
    EmergencyConfig emergency;
    CleanerConfig cleaner;
    RetentionConfig retention;
    DynamicConfig dynamic_capacity;
    std::vector<DirectoryConfig> directories;
};

// Throws on malformed YAML or unsafe options, before any cleanup starts.
Config load_config(const std::string& path);

}  // namespace disk_cleaner
