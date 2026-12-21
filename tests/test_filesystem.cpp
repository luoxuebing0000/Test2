#include "disk_cleaner/filesystem.hpp"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <vector>

namespace disk_cleaner {
namespace {

namespace fs = std::filesystem;

class FilesystemTest : public ::testing::Test {
protected:
    fs::path base, tree;
    DirectoryConfig config;

    void SetUp() override {
        char pattern[] = "/tmp/disk-cleaner-test-XXXXXX";
        ASSERT_NE(::mkdtemp(pattern), nullptr);
        base = pattern;
        tree = base / "root";
        fs::create_directory(tree);
        config.path = tree;
    }

    void TearDown() override {
        if (!base.empty()) fs::remove_all(base);
    }

    File only_file(const Root& root) const {
        std::vector<File> files;
        root.scan([&](const File& file) { files.push_back(file); });
        if (files.size() != 1) throw std::runtime_error("expected one candidate");
        return files.front();
    }
};

TEST_F(FilesystemTest, AvailableSpaceUsesUnprivilegedBlocksAndActualDevice) {
    Root root(config);
    struct statvfs stats {};
    struct stat st {};
    ASSERT_EQ(::statvfs(tree.c_str(), &stats), 0);
    ASSERT_EQ(::stat(tree.c_str(), &st), 0);
    EXPECT_EQ(root.device(), st.st_dev);
    const auto disk = root.space();
    EXPECT_EQ(disk.total, stats.f_blocks * stats.f_frsize);
    EXPECT_EQ(disk.total, disk.used + disk.free);
    EXPECT_LE(disk.available, disk.free);
    EXPECT_NEAR(disk.percent(), 100.0 * stats.f_bavail / stats.f_blocks, 0.1);
    const Space reserved{100, 45, 55, 50};
    EXPECT_DOUBLE_EQ(reserved.percent(), 50.0);
}

TEST_F(FilesystemTest, CountsProtectedBytesButSkipsLinksAndSpecialFiles) {
    config.protected_paths = {{"current", "x/relative"}, {"*.pid", "x/*.tmp"}, {"active", "x/y"}};
    for (const auto* name : {"x/current", "x/relative", "x/p.pid", "x/a.tmp",
                             "z/active/old", "x/y/data", "relative"}) {
        const auto path = tree / name;
        fs::create_directories(path.parent_path());
        std::ofstream(path) << "abc";
    }
    std::ofstream(base / "outside") << "unsafe";
    fs::create_symlink(base / "outside", tree / "symlink");
    fs::create_directory_symlink(base, tree / "cycle");
    ASSERT_EQ(::mkfifo((tree / "pipe").c_str(), 0600), 0);
    Root root(config);
    EXPECT_EQ(root.scan(), 21u);
    const auto file = only_file(root);  // also exercises repeated directory traversal
    EXPECT_EQ(file.relative, "relative");
    EXPECT_EQ(file.size, 3u);
    EXPECT_TRUE(root.remove(file, true).empty());
    EXPECT_EQ(root.scan(), 18u);
    EXPECT_TRUE(fs::exists(base / "outside"));
    EXPECT_TRUE(fs::is_fifo(tree / "pipe"));
    EXPECT_TRUE(fs::is_symlink(tree / "symlink"));
}

TEST_F(FilesystemTest, RechecksProtectionAndScopeBeforeUnlink) {
    fs::create_directories(tree / "active");
    std::ofstream(tree / "active/data") << "payload";
    auto file = only_file(Root(config));
    config.recursive = false;
    Root flat(config);
    EXPECT_EQ(flat.scan(), 0u);
    EXPECT_FALSE(flat.remove(file, true).empty());
    config.recursive = true;
    config.protected_paths.directories = {"active"};
    EXPECT_FALSE(Root(config).remove(file, true).empty());
    config.protected_paths = {{"active/data"}, {}, {}};
    EXPECT_FALSE(Root(config).remove(file, true).empty());
    config.protected_paths = {{}, {"d*"}, {}};
    EXPECT_FALSE(Root(config).remove(file, true).empty());
    config.protected_paths = {};
    for (const auto* bad : {"", ".", "/active/data", "active/./data",
                            "active//data", "../root/active/data"}) {
        file.relative = bad;
        EXPECT_FALSE(Root(config).remove(file, true).empty());
    }
    EXPECT_TRUE(fs::exists(tree / "active/data"));
}

TEST_F(FilesystemTest, RejectsSymlinkAncestorsAndChangedRoot) {
    std::ofstream(tree / "victim") << "data";
    Root root(config);
    auto file = only_file(root);
    fs::create_directory_symlink(base, base / "alias");
    config.path = base / "alias/root";
    EXPECT_THROW((void)Root(config), std::system_error);
    fs::rename(tree, base / "moved");
    fs::create_directory(tree);
    EXPECT_FALSE(root.remove(file, true).empty());
    EXPECT_THROW(root.scan(), std::runtime_error);
    EXPECT_TRUE(fs::exists(base / "moved/victim"));
}

TEST_F(FilesystemTest, RefusesReplacedFileOrParentAndOpenOrUpdatedFile) {
    fs::create_directory(tree / "a");
    const auto path = tree / "a/f";
    std::ofstream(path) << "old";
    Root root(config);
    auto file = only_file(root);
    {
        std::ifstream reader(path);
        ASSERT_TRUE(reader);
        EXPECT_EQ(root.remove(file, true), "file in use");
    }
    std::ofstream(path) << "new content";
    EXPECT_FALSE(root.remove(file, true).empty());
    file = only_file(root);
    fs::rename(path, base / "moved");
    std::ofstream(path) << "replacement";
    EXPECT_FALSE(root.remove(file, true).empty());
    EXPECT_TRUE(fs::exists(path));
    fs::remove(path);
    fs::create_symlink(base / "moved", path);
    EXPECT_FALSE(root.remove(file, true).empty());
    EXPECT_TRUE(fs::is_symlink(path));
    fs::remove(path);
    fs::rename(base / "moved", path);
    file = only_file(root);
    fs::rename(tree / "a", base / "moved");
    fs::create_directory_symlink(base / "moved", tree / "a");
    EXPECT_FALSE(root.remove(file, true).empty());
    EXPECT_TRUE(fs::exists(base / "moved/f"));
}

TEST_F(FilesystemTest, SimulatesAndPrunesBottomUpButRetainsRootAndExcludedDirectories) {
    config.protected_paths.directories = {"keep"};
    fs::create_directories(tree / "a/b");
    fs::create_directories(tree / "keep/empty");
    std::ofstream(tree / "a/b/log") << "x";
    Root root(config);
    auto file = only_file(root);
    std::vector<std::string> removed;
    auto report = [&](const auto& name, const auto& error) {
        EXPECT_TRUE(error.empty()) << error;
        removed.push_back(name);
    };
    ASSERT_TRUE(root.remove(file, false).empty());
    root.prune(false, report, [&](const auto& name) { return name == file.relative; });
    EXPECT_EQ(removed, (std::vector<std::string>{"a/b", "a"}));
    EXPECT_TRUE(fs::exists(tree / file.relative));
    removed.clear();
    root.prune(true, report);
    EXPECT_TRUE(removed.empty());
    ASSERT_TRUE(root.remove(file, true).empty());
    root.prune(true, report);
    EXPECT_EQ(removed, (std::vector<std::string>{"a/b", "a"}));
    EXPECT_FALSE(fs::exists(tree / "a"));
    EXPECT_TRUE(fs::is_directory(tree / "keep/empty"));
    fs::remove_all(tree / "keep");
    root.prune(true, report);
    EXPECT_TRUE(fs::is_directory(tree));
}

TEST_F(FilesystemTest, ProcessLockRejectsContentionAndSymlinks) {
    const auto path = base / "lock";
    {
        ProcessLock first(path.c_str());
        EXPECT_THROW((void)ProcessLock(path.c_str()), std::system_error);
    }
    EXPECT_NO_THROW((void)ProcessLock(path.c_str()));
    fs::create_symlink(path, base / "link");
    EXPECT_THROW((void)ProcessLock((base / "link").c_str()), std::system_error);
}

}  // namespace
}  // namespace disk_cleaner
