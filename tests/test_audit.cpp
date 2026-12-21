#include "disk_cleaner/audit.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

namespace disk_cleaner {
namespace {

namespace fs = std::filesystem;

class AuditTest : public testing::Test {
protected:
    fs::path directory;
    void SetUp() override {
        char pattern[] = "/tmp/disk-cleaner-audit-XXXXXX";
        ASSERT_NE(mkdtemp(pattern), nullptr);
        directory = pattern;
    }
    void TearDown() override {
        if (!directory.empty()) fs::remove_all(directory);
    }
};

TEST_F(AuditTest, RotatesBoundedLogAndPreservesSingleLineJson) {
    const auto path = directory / "logs" / "audit.jsonl";
    const auto entry = json_event("deleted", {{"path", "数据\n\\\"\xff"}});
    EXPECT_NE(entry.find("数据\\u000a\\\\\\\"\\u00ff"), std::string::npos);
    EXPECT_EQ(entry.find('\n'), entry.size() - 1);

    AuditLogger(path.string()).append(entry);
    fs::resize_file(path, 10 * 1024 * 1024);
    AuditLogger(path.string()).append(entry);
    EXPECT_EQ(fs::file_size(path), entry.size());
    EXPECT_EQ(fs::file_size(path.string() + ".1"), 10 * 1024 * 1024);
}

TEST_F(AuditTest, RejectsLinksAndSpecialBackupTargets) {
    const auto target = directory / "private";
    std::ofstream(target) << "original";
    const auto log = directory / "audit";
    fs::create_symlink(target, log);
    EXPECT_THROW(AuditLogger{log.string()}, std::exception);
    fs::remove(log);
    fs::create_hard_link(target, log);
    EXPECT_THROW(AuditLogger{log.string()}, std::exception);
    fs::remove(log);
    fs::create_directory_symlink(directory, log);
    EXPECT_THROW(AuditLogger{(log / "log").string()}, std::exception);
    fs::remove(log);
    std::ofstream(log) << "old";
    fs::resize_file(log, 10 * 1024 * 1024);
    fs::create_symlink(target, log.string() + ".1");
    AuditLogger logger(log.string());
    EXPECT_THROW(logger.append("{}\n"), std::exception);
    EXPECT_EQ(fs::file_size(target), 8);
}

}  // namespace
}  // namespace disk_cleaner
