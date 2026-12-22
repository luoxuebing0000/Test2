#pragma once

#include "disk_cleaner/config.hpp"

#include <sys/types.h>

#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <string>

namespace disk_cleaner {

// Caller owns the returned O_PATH descriptor. Reject links at every component.
int open_directory_fd(const std::string& absolute_path);

struct File {
    std::string relative;
    std::uint64_t size, allocated;
    std::time_t mtime;
    long mtime_ns;
    dev_t device;
    ino_t inode;
    timespec ctime;
    nlink_t nlink;
    ino_t parent_inode;
    std::uint64_t mount_id;
    std::string link_target{};  // Only populated for broken symlink candidates.
};

struct Space {
    std::uint64_t total, used, free, available;
    double percent() const;
};

// A managed directory pinned by descriptor for one cycle.
class Root {
public:
    using Candidate = std::function<void(const File&)>;
    using Report = std::function<void(const std::string& relative, const std::string& error)>;
    using Simulated = std::function<bool(const std::string& relative)>;
    using PlannedFile = std::function<bool(const File&)>;

    explicit Root(const DirectoryConfig& directory, bool cross_filesystem = false);
    Root(Root&&) noexcept;
    Root& operator=(Root&&) noexcept;
    ~Root();

    dev_t device() const;
    Space space() const;
    Space space(const File& file) const;  // via its parent after cross-device deletion

    // Sum logical file sizes, including protected entries. Stream only candidates.
    std::uint64_t scan(const Candidate& on_candidate = {}) const;

    // Empty return value means the action (or its dry-run validation) succeeded.
    // "file in use" and "file changed since scan" are ordinary skips.
    std::string remove(const File& file, bool execute) const;
    // Keep link deletion separate: ordinary scans and removal accept regular files only.
    void scan_broken_links(const Candidate& candidate, const PlannedFile& planned = {}) const;
    std::string remove_broken_link(const File& link, bool execute, const PlannedFile& planned = {}) const;
    void prune(bool execute, const Report& report, const Simulated& simulated_removed = {}) const;
    void preview_prune(const Report& report, const PlannedFile& planned) const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

class ProcessLock {
public:
    explicit ProcessLock(const char* path = "/run/lock/disk-cleaner.lock");
    ~ProcessLock();
    ProcessLock(const ProcessLock&) = delete;
    ProcessLock& operator=(const ProcessLock&) = delete;

private:
    int fd_;
};

}  // namespace disk_cleaner
