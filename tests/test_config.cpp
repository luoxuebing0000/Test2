#include "disk_cleaner/config.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <unistd.h>

namespace disk_cleaner {
namespace {

constexpr auto directory = R"(directories:
  - path: /data/log
    max_size_gb: 1.5
    target_size_gb: 1
)";

class ConfigTest : public testing::Test {
protected:
    Config load(const std::string& yaml) {
        char file[] = "/tmp/disk-cleaner-config-XXXXXX";
        int fd = mkstemp(file);
        if (fd < 0) throw std::runtime_error("mkstemp");
        close(fd);
        std::ofstream(file) << yaml;
        try {
            auto config = load_config(file);
            std::filesystem::remove(file);
            return config;
        } catch (...) {
            std::filesystem::remove(file);
            throw;
        }
    }
};

TEST_F(ConfigTest, DefaultsAreSafeAndCapacityUsesBinaryUnits) {
    const auto config = load(directory);
    EXPECT_TRUE(config.global.dry_run);
    EXPECT_FALSE(config.emergency.allow_delete_unexpired);
    EXPECT_FALSE(config.cleaner.cross_filesystem);
    EXPECT_EQ(config.directories.at(0).max_bytes, 1536ULL << 20);
}

TEST_F(ConfigTest, RejectsAmbiguousOrUnsafeOptions) {
    for (const std::string prefix : {
            "global: {dry_run: false, dry_run: true}",
            "global: {check_interval_seconds: 0}",
            "global: {audit_log: /data//log/audit}",
            "cleaner: {follow_symlinks: true}",
            "cleaner: {max_delete_bytes_per_cycle: -1}",
            "cleaner: {max_files_per_cycle: 0}",
            "disk: {start_cleanup_percent: 50, target_free_percent: 50}",
            "dynamic_capacity: {levels: [{free_percent_min: 2, factor: 0.2}]}",
            "dynamic_capacity: {levels: [{free_percent_min: 0, factor: .nan}]}",
            "dynamic_capacity: {levels: [{free_percent_min: 0, factor: 1e20}]}",
            "retention: {match_mode: and}",
            "retention: {mtime: {enabled: false}, filename_time: {enabled: false}}",
            "retention: {max_age_days: -2}",
            "retention: {filename_time: {enabled: true, regex: '(', date_group: 1, time_group: 2, format: '%F-%T'}}",
            "retention: {filename_time: {enabled: true, regex: '(a)(b)', date_group: 1, time_group: 3, format: '%F-%T'}}",
            "retention: {filename_time: {enabled: true, regex: '(a)(b)', date_group: 1, time_group: 2, format: '%F'}}"
        }) {
        SCOPED_TRACE(prefix);
        EXPECT_THROW(load(prefix + "\n" + directory), std::exception);
    }
}

TEST_F(ConfigTest, RejectsOverlapsAndProtectionTypos) {
    for (const std::string suffix : {
            "    protected: {file: [important]}",
            "    protected: {directories: [../other]}",
            "    protected: {files: [/data/log/important]}",
            "  - {path: /data/log/cache, enabled: false, max_size_gb: 1, target_size_gb: 0}",
            "  - {path: /run/lock, max_size_gb: 1, target_size_gb: 0}",
            "  - {path: /, max_size_gb: 1, target_size_gb: 0}",
            "  - {path: /data/../tmp, max_size_gb: 1, target_size_gb: 0}",
            "  - {path: tmp, max_size_gb: 1, target_size_gb: 0}",
            "  - {path: /tmp, max_size_gb: 1, target_size_gb: 2}",
            "---\nother: true"
        }) {
        SCOPED_TRACE(suffix);
        EXPECT_THROW(load(directory + suffix), std::exception);
    }
}

TEST_F(ConfigTest, RejectsSelfDeletionAndAuditAliasesIncludingRotationTarget) {
    namespace fs = std::filesystem;
    char pattern[] = "/tmp/disk-cleaner-isolation-XXXXXX";
    ASSERT_NE(mkdtemp(pattern), nullptr);
    const fs::path dir(pattern);
    const auto file = dir / "config.yaml";
    const auto relative = fs::relative(file);
    std::ofstream(file) << "directories: [{path: " << dir.string()
                        << ", max_size_gb: 1, target_size_gb: 0}]\n";
    EXPECT_THROW(load_config(relative), std::invalid_argument);
    std::ofstream(file) << "global: {audit_log: " << file.string() << "}\n" << directory;
    EXPECT_THROW(load_config(relative), std::invalid_argument);
    std::ofstream(file) << "global: {audit_log: " << (dir / "audit").string() << "}\n" << directory;
    fs::create_hard_link(file, dir / "audit.1");
    EXPECT_THROW(load_config(relative), std::invalid_argument);
    fs::remove_all(dir);
}

TEST_F(ConfigTest, OrdersUnsortedTiersAndDoesNotImplyMtimeForFilenameOnly) {
    const auto config = load(R"(
dynamic_capacity:
  levels: [{free_percent_min: 0, factor: 0.5}, {free_percent_min: 50, factor: 1.2}]
retention:
  filename_time: {enabled: true, regex: '(.*) (.*)', date_group: 1, time_group: 2, format: '%F %T'}
)" + std::string(directory));
    EXPECT_EQ(config.dynamic_capacity.levels.front().free_percent_min, 50);
    EXPECT_FALSE(config.retention.mtime_enabled);
}

}  // namespace
}  // namespace disk_cleaner
