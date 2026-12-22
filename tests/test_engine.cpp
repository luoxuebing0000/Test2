#include "disk_cleaner/engine.hpp"

#include <gtest/gtest.h>
#include <unistd.h>
#include <utime.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace disk_cleaner {
namespace {

namespace fs = std::filesystem;

Space space_at(std::uint64_t percent) {
    return {100, 100 - percent, percent, percent};
}

class EngineTest : public ::testing::Test {
protected:
    Config config;
    using Event = std::pair<std::string, std::map<std::string, std::string>>;
    std::vector<Event> events;
    std::vector<fs::path> scratch;
    const std::time_t now = std::time(nullptr);
    Monitor monitor = [](const Root&) { return space_at(60); };

    void SetUp() override {
        config.global.dry_run = false;
        config.retention.enabled = true;
    }

    void TearDown() override {
        for (const auto& path : scratch) fs::remove_all(path);
    }

    fs::path directory(int priority = 1, const std::string& parent = "/tmp") {
        std::string pattern = parent + "/disk-cleaner-engine-XXXXXX";
        if (!::mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp failed");
        scratch.emplace_back(pattern);
        DirectoryConfig dir;
        dir.path = pattern;
        dir.priority = priority;
        dir.max_bytes = 20;
        dir.target_bytes = 15;
        config.directories.push_back(dir);
        return pattern;
    }

    void file(const fs::path& path, int bytes, int age_seconds = 0) {
        fs::create_directories(path.parent_path());
        std::ofstream out(path);
        out << std::string(bytes, 'x');
        out.close();
        ASSERT_TRUE(out);
        utimbuf times{now, now - age_seconds};
        ASSERT_EQ(0, ::utime(path.c_str(), &times));
    }

    CycleResult cycle(Mode mode = Mode::Execute) {
        events.clear();
        return run_cycle(config, mode, [this](const auto& event, const auto& fields) {
            events.emplace_back(event, fields);
        }, monitor);
    }

    std::vector<std::string> values(const std::string& event, const std::string& key) const {
        std::vector<std::string> result;
        for (const auto& [kind, fields] : events)
            if (kind == event) result.push_back(fields.at(key));
        return result;
    }
};

TEST_F(EngineTest, PlentyOfSpaceStillCleansOldestUnexpiredFilesToTarget) {
    const auto dir = directory();
    file(dir / "new", 15);
    file(dir / "a", 5, 60);
    file(dir / "z", 5, 100);
    const auto result = cycle();
    EXPECT_FALSE(result.errors);
    EXPECT_EQ(10u, result.bytes);
    EXPECT_EQ((std::vector<std::string>{"capacity", "capacity"}), values("deleted", "rule"));
    EXPECT_EQ((std::vector<std::string>{dir / "z", dir / "a"}), values("deleted", "path"));
    EXPECT_TRUE(fs::exists(dir / "new"));
    EXPECT_TRUE(values("emergency_result", "target_reached").empty());
}

TEST_F(EngineTest, AtMaxRequiresNoCapacityCleanupAndDisabledRootsStayOut) {
    const auto dir = directory();
    file(dir / "fresh", 20);
    const auto other = directory();
    config.directories.back().enabled = false;
    file(other / "old", 50, 8 * 86400);
    EXPECT_EQ(0u, cycle().files);
    EXPECT_TRUE(fs::exists(other / "old"));
    EXPECT_EQ((std::vector<std::string>{dir}), values("directory", "path"));
}

TEST_F(EngineTest, ProtectedFilesCountButNeverBecomeCandidates) {
    const auto dir = directory();
    config.directories.back().protected_paths.directories = {"active"};
    file(dir / "active" / "keep", 22, 8 * 86400);
    file(dir / "archive" / "ordinary", 1);
    EXPECT_EQ(1u, cycle().files);
    EXPECT_TRUE(fs::exists(dir / "active" / "keep"));
    EXPECT_FALSE(fs::exists(dir / "archive"));
    EXPECT_EQ((std::vector<std::string>{"capacity"}), values("warning", "rule"));
    EXPECT_EQ((std::vector<std::string>{"22"}), values("directory_result", "bytes"));
}

TEST_F(EngineTest, DryRunProjectsAllPhasesWithoutCountingATargetTwiceOrPruning) {
    const auto age = directory();
    const auto quota = directory();
    file(age / "sub" / "old", 3, 8 * 86400);
    file(quota / "old", 6, 9 * 86400);
    file(quota / "new", 15);
    config.global.dry_run = true;
    EXPECT_THROW(cycle(), std::invalid_argument);
    EXPECT_EQ(0u, cycle(Mode::Status).files);
    EXPECT_TRUE(values("would_delete", "path").empty());
    EXPECT_EQ(9u, cycle(Mode::DryRun).bytes);
    EXPECT_EQ((std::vector<std::string>{"capacity", "retention"}), values("would_delete", "rule"));
    EXPECT_EQ((std::vector<std::string>{age / "sub"}), values("would_remove_directory", "path"));
    EXPECT_TRUE(fs::exists(age / "sub" / "old"));
    EXPECT_TRUE(fs::exists(quota / "old"));
}

TEST_F(EngineTest, RecursesIntoBothSiblingLogRootsWithIndependentRules) {
    const auto parent = directory() / ".infore";
    const auto log = parent / "log";
    const auto logs = parent / "logs";
    config.directories.front().path = log;
    auto other = config.directories.front();
    other.path = logs;
    config.directories.push_back(other);

    const auto expired = log / "localization/2026-11-19/viewer__gs1-001_20261118t193722__002.log";
    const auto over_quota = logs / "archive/daily/ordinary.log";
    file(expired, 3, 8 * 86400);
    file(over_quota, 6, 60);
    file(logs / "current", 15);

    const auto result = cycle();
    ASSERT_FALSE(result.errors);
    EXPECT_EQ((std::vector<std::string>{over_quota, expired}), values("deleted", "path"));
    EXPECT_EQ((std::vector<std::string>{"capacity", "retention"}), values("deleted", "rule"));
    EXPECT_TRUE(fs::is_empty(log));
    EXPECT_FALSE(fs::exists(logs / "archive"));
    EXPECT_TRUE(fs::exists(logs / "current"));
}

TEST_F(EngineTest, OneReadingPerFilesystemAndIndependentDynamicLimits) {
    const auto a = directory();
    const auto b = directory();
    if (::access("/dev/shm", W_OK) != 0) GTEST_SKIP() << "no writable /dev/shm";
    const auto c = directory(1, "/dev/shm");
    const auto device = Root(config.directories[0]).device();
    if (device == Root(config.directories[2]).device()) GTEST_SKIP() << "single device";
    config.dynamic_capacity = {true, {{50, 1}, {0, 0.2}}};
    for (const auto& path : {a, b, c}) file(path / "log", 6);
    int reads = 0;
    monitor = [&](const Root& root) {
        ++reads;
        return space_at(root.device() == device ? 60 : 10);
    };
    EXPECT_FALSE(cycle(Mode::Status).errors);
    EXPECT_EQ(2, reads);
    EXPECT_EQ((std::vector<std::string>{"20", "20", "4"}), values("directory", "dynamic_max_bytes"));
    EXPECT_EQ(1u, cycle().files);
    EXPECT_TRUE(fs::exists(a / "log"));
    EXPECT_TRUE(fs::exists(b / "log"));
    EXPECT_FALSE(fs::exists(c / "log"));
}

TEST_F(EngineTest, EmergencyUsesPriorityStableTiesOldestFirstAndStopsAtTarget) {
    const auto last = directory(9);
    const auto first = directory(1);
    const auto next = directory(1);
    file(last / "last", 1, 90);
    file(first / "young", 1);
    file(first / "old", 1, 10);
    file(next / "next", 1);
    config.emergency = {true, 20};
    monitor = [&](const Root&) { return space_at(fs::exists(next / "next") ? 20 : 35); };
    EXPECT_EQ(3u, cycle().files);
    EXPECT_EQ((std::vector<std::string>{first / "old", first / "young", next / "next"}),
              values("deleted", "path"));
    EXPECT_EQ((std::vector<std::string>{"emergency", "emergency", "emergency"}),
              values("deleted", "rule"));
    EXPECT_TRUE(fs::exists(last / "last"));
    EXPECT_EQ((std::vector<std::string>{"true"}), values("emergency_result", "target_reached"));
}

TEST_F(EngineTest, EmergencyRequiresExplicitBypassAndCurrentCriticalReading) {
    const auto dir = directory();
    file(dir / "older", 1, 120);
    file(dir / "newer", 1, 90);
    monitor = [&](const Root&) { return space_at(fs::exists(dir / "older") ? 5 : 6); };
    EXPECT_EQ(0u, cycle().files);
    EXPECT_EQ((std::vector<std::string>{"emergency"}), values("warning", "rule"));
    config.emergency.allow_delete_unexpired = true;
    EXPECT_EQ(1u, cycle().files);
    EXPECT_TRUE(fs::exists(dir / "newer"));
    EXPECT_EQ((std::vector<std::string>{"false"}), values("emergency_result", "target_reached"));
}

TEST_F(EngineTest, EmergencyChecksAgainAfterInventoryBeforeDeleting) {
    file(directory() / "log", 1);
    config.emergency.allow_delete_unexpired = true;
    int reads = 0;
    monitor = [&](const Root&) { return space_at(++reads == 1 ? 5 : 60); };
    EXPECT_EQ(0u, cycle().files);
    EXPECT_TRUE(values("emergency_result", "target_reached").empty());
}

TEST_F(EngineTest, CriticalPermissionDoesNotSurviveRecoveryDuringCandidateScan) {
    const auto path = directory() / "recent";
    file(path, 1);
    config.emergency.allow_delete_unexpired = true;
    int reads = 0;
    monitor = [&](const Root&) { return space_at(++reads <= 2 ? 5 : 6); };
    EXPECT_EQ(0u, cycle().files);
    EXPECT_TRUE(fs::exists(path));
    EXPECT_EQ((std::vector<std::string>{"false"}), values("emergency_result", "target_reached"));
}

TEST_F(EngineTest, FailedRemeasurementStopsFurtherActionsOnDevice) {
    const auto first = directory();
    const auto second = directory();
    file(first / "old", 21);
    file(second / "log", 21);
    monitor = [&](const Root&) {
        if (!fs::exists(first / "old")) throw std::runtime_error("measurement unavailable");
        return space_at(60);
    };
    EXPECT_TRUE(cycle().errors);
    EXPECT_TRUE(fs::exists(second / "log"));
    EXPECT_EQ((std::vector<std::string>{"measurement unavailable"}), values("error", "reason"));
}

TEST_F(EngineTest, AuditFailureBeforeUnlinkPreservesTheFile) {
    const auto path = directory() / "old";
    file(path, 25);
    const Audit unavailable = [](const std::string& event, const auto&) {
        if (event == "delete_attempt") throw std::runtime_error("audit unavailable");
    };
    EXPECT_THROW(run_cycle(config, Mode::Execute, unavailable, monitor), std::runtime_error);
    EXPECT_TRUE(fs::exists(path));
}

TEST_F(EngineTest, FileAndByteLimitsAreGlobalAndOversizeCannotStarveOtherRoots) {
    const auto dir = directory();
    const auto second = directory();
    file(dir / "oversize", 21, 60);
    file(dir / "small", 2);
    file(second / "oldest", 3, 9 * 86400);
    file(second / "older", 2, 8 * 86400);
    config.cleaner.max_delete_bytes_per_cycle = 5;
    config.cleaner.max_files_per_cycle = 1;
    EXPECT_EQ(2u, cycle(Mode::DryRun).bytes);
    config.cleaner.max_files_per_cycle = 4;
    EXPECT_EQ(5u, cycle().bytes);
    EXPECT_TRUE(fs::exists(dir / "oversize"));
    EXPECT_TRUE(fs::exists(second / "older"));
    EXPECT_EQ((std::vector<std::string>{"capacity", "retention"}), values("deleted", "rule"));
}

}  // namespace
}  // namespace disk_cleaner
