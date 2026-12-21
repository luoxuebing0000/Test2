#pragma once

#include "disk_cleaner/config.hpp"

namespace disk_cleaner {

struct Capacity {
    std::uint64_t max_bytes;
    std::uint64_t target_bytes;
};

Capacity dynamic_capacity(const DirectoryConfig& directory, const DynamicConfig& config,
                          double free_percent);

bool expired(const RetentionConfig& config, const std::string& basename,
             std::time_t mtime, std::time_t now);

}  // namespace disk_cleaner
