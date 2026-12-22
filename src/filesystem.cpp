#include "disk_cleaner/filesystem.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace disk_cleaner {
namespace {

[[noreturn]] void fail(const std::string& operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

struct Fd {
    int value;
    explicit Fd(int fd) : value(fd) {}
    Fd(const Fd&) = delete;
    Fd(Fd&& from) noexcept : value(std::exchange(from.value, -1)) {}
    Fd& operator=(Fd other) noexcept {
        std::swap(value, other.value);
        return *this;
    }
    int release() { return std::exchange(value, -1); }
    ~Fd() {
        if (value >= 0) ::close(value);
    }
};

struct CloseDir {
    void operator()(DIR* stream) const { ::closedir(stream); }
};
using Stream = std::unique_ptr<DIR, CloseDir>;

Stream entries(int fd) {
    Fd readable(::openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (readable.value < 0) fail("open directory");
    Stream stream(::fdopendir(readable.value));
    if (!stream) fail("fdopendir");
    readable.release();
    return stream;
}

const char* next(DIR* stream) {
    for (;;) {
        errno = 0;
        const auto* entry = ::readdir(stream);
        if (!entry) {
            if (errno) fail("readdir");
            return nullptr;
        }
        if (std::strcmp(entry->d_name, ".") && std::strcmp(entry->d_name, ".."))
            return entry->d_name;
    }
}

Fd open_dir(int parent, const std::string& name) {
    Fd dir(::openat(parent, name.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (dir.value < 0) fail("open directory " + name);
    return dir;
}

struct stat info(int fd) {
    struct stat st {};
    if (::fstat(fd, &st) < 0) fail("fstat");
    return st;
}

bool same_object(const struct stat& a, const struct stat& b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

// st_dev alone cannot distinguish a bind mount of another tree on the same disk.
// fdinfo also works on Jetson kernels predating STATX_MNT_ID.
std::uint64_t mount_id(int fd) {
    std::ifstream input("/proc/self/fdinfo/" + std::to_string(fd));
    std::string key;
    std::uint64_t id;
    while (input >> key) {
        if (key == "mnt_id:" && input >> id) return id;
        input.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
    throw std::runtime_error("cannot verify mount ID via /proc/self/fdinfo");
}

struct Directory {
    Fd fd;
    struct stat st;
    std::uint64_t mount;

    explicit Directory(Fd handle)
        : fd(std::move(handle)), st(info(fd.value)), mount(mount_id(fd.value)) {}

    bool allows(const Directory& child, bool cross) const {
        // Do not enter same-device bind mounts, even with cross-device scans.
        return child.mount == mount || (cross && child.st.st_dev != st.st_dev);
    }
};

bool protected_entry(const Protection& rules, const std::string& relative, bool directory) {
    const auto name = relative.substr(relative.rfind('/') + 1);
    const auto& exact = directory ? rules.directories : rules.files;
    for (const auto& value : exact) {
        if (name == value || relative == value) return true;
    }
    for (const auto& pattern : rules.patterns) {
        const auto& subject = pattern.find('/') == std::string::npos ? name : relative;
        if (::fnmatch(pattern.c_str(), subject.c_str(), FNM_PATHNAME) != FNM_NOMATCH) return true;
    }
    return false;
}

std::uint64_t bytes(std::uint64_t count, std::uint64_t unit) {
    if (!unit || count > std::numeric_limits<std::uint64_t>::max() / unit)
        throw std::overflow_error("invalid block count or size");
    return count * unit;
}

Space read_space(int fd) {
    struct statvfs v {};
    if (::fstatvfs(fd, &v) < 0) fail("fstatvfs");
    if (!v.f_blocks || v.f_blocks < v.f_bfree || v.f_bfree < v.f_bavail)
        throw std::runtime_error("inconsistent filesystem statistics");
    return {bytes(v.f_blocks, v.f_frsize), bytes(v.f_blocks - v.f_bfree, v.f_frsize),
            bytes(v.f_bfree, v.f_frsize), bytes(v.f_bavail, v.f_frsize)};
}

// Best effort: descriptors in other PID namespaces or hidden by permissions are invisible.
// Only procfs descriptor references are dereferenced here, never managed pathnames.
bool in_use(const File& file) {
    Stream proc(::opendir("/proc"));
    if (!proc) fail("open /proc");
    while (const auto* pid = next(proc.get())) {
        if (pid[0] < '0' || pid[0] > '9') continue;
        Stream fds(::opendir((std::string("/proc/") + pid + "/fd").c_str()));
        if (!fds) {
            if (errno == EACCES || errno == EPERM || errno == ENOENT || errno == ESRCH) continue;
            fail("open process descriptor list");
        }
        while (const auto* entry = next(fds.get())) {
            struct stat st {};
            if (::fstatat(::dirfd(fds.get()), entry, &st, 0) == 0 &&
                st.st_dev == file.device && st.st_ino == file.inode) return true;
        }
    }
    return false;
}

File entry(const Directory& parent, const std::string& relative, const struct stat& st) {
    if (st.st_size < 0) throw std::overflow_error("negative file size");
    return {relative, static_cast<std::uint64_t>(st.st_size), bytes(st.st_blocks, 512),
            st.st_mtim.tv_sec, st.st_mtim.tv_nsec, st.st_dev, st.st_ino, st.st_ctim,
            st.st_nlink, parent.st.st_ino, parent.mount};
}

std::string link_text(int fd, const char* name, std::uint64_t size) {
    char buffer[PATH_MAX];
    const auto length = ::readlinkat(fd, name, buffer, sizeof(buffer));
    if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(buffer) ||
        static_cast<std::uint64_t>(length) != size)
        return {};  // Unreadable, truncated, or replaced.
    return {buffer, static_cast<std::size_t>(length)};
}

void verify_file(const File& file, const Directory& parent, const std::string& name,
                 mode_t type = S_IFREG) {
    struct stat st {};
    if (::fstatat(parent.fd.value, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) < 0)
        fail("verify file");
    if ((st.st_mode & S_IFMT) != type || st.st_dev != file.device || st.st_ino != file.inode ||
        st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) != file.size ||
        st.st_mtim.tv_sec != file.mtime || st.st_mtim.tv_nsec != file.mtime_ns ||
        st.st_ctim.tv_sec != file.ctime.tv_sec || st.st_ctim.tv_nsec != file.ctime.tv_nsec)
        throw std::runtime_error("file changed since scan");
}

}  // namespace

int open_directory_fd(const std::string& absolute_path) {
    const std::filesystem::path path(absolute_path);
    if (!path.is_absolute() || absolute_path.find('\0') != std::string::npos)
        throw std::invalid_argument("expected absolute directory path");
    Fd fd = open_dir(AT_FDCWD, "/");
    for (const auto& part : path.relative_path()) {
        if (part == "." || part == "..") throw std::invalid_argument("unsafe directory component");
        if (!part.empty()) fd = open_dir(fd.value, part.native());
    }
    return fd.release();
}

double Space::percent() const {
    if (!total) throw std::runtime_error("empty filesystem");
    return 100.0 * static_cast<double>(available) / static_cast<double>(total);
}

struct Root::State {
    DirectoryConfig config;
    bool cross;
    Directory root;

    State(const DirectoryConfig& directory, bool cross_filesystem)
        : config(directory), cross(cross_filesystem), root(Fd(open_directory_fd(config.path))) {
        if (!config.enabled || config.path.find_first_not_of('/') == std::string::npos)
            throw std::invalid_argument("disabled or unsafe management root");
    }

    Directory checked_root() const {
        Directory current(Fd(open_directory_fd(config.path)));
        if (!same_object(root.st, current.st) || current.mount != root.mount)
            throw std::runtime_error("management root changed");
        return current;
    }

    Directory parent_of(const std::string& relative, bool directory) const {
        if (relative.empty() || relative.find('\0') != std::string::npos)
            throw std::invalid_argument("invalid relative path");
        Directory parent = checked_root();
        std::size_t pos = 0;
        for (;;) {
            auto end = relative.find('/', pos);
            auto part = relative.substr(pos, end - pos);
            if (part.empty() || part == "." || part == "..")
                throw std::invalid_argument("unsafe relative component");
            if (protected_entry(config.protected_paths, relative.substr(0, end),
                                directory || end != std::string::npos))
                throw std::runtime_error("protected path");
            if (end == std::string::npos) return parent;
            if (!config.recursive) throw std::runtime_error("recursion disabled");
            Directory child(open_dir(parent.fd.value, part));
            if (!parent.allows(child, cross)) throw std::runtime_error("unexpected mount");
            parent = std::move(child);
            pos = end + 1;
        }
    }

    Directory file_parent(const File& file) const {
        if (!file.link_target.empty() && protected_entry(config.protected_paths, file.relative, true))
            throw std::runtime_error("protected path");
        Directory parent = parent_of(file.relative, false);
        if (parent.st.st_dev != file.device || parent.st.st_ino != file.parent_inode ||
            parent.mount != file.mount_id)
            throw std::runtime_error("file parent changed since scan");
        return parent;
    }

    bool missing_target(const File& link, const PlannedFile& planned) const {
        namespace fs = std::filesystem;
        fs::path target(link.link_target);
        fs::path relative;
        if (target.is_absolute()) {
            const auto prefix = config.path + "/";
            if (link.link_target.compare(0, prefix.size(), prefix) != 0) return false;
            target = link.link_target.substr(prefix.size());
            if (target.is_absolute()) return false;
        } else {
            relative = fs::path(link.relative).parent_path();
        }

        // Only unwind known ancestors of the link. Collapsing e.g. jump/../file
        // lexically could hide a symlink and misclassify a live target as missing.
        bool descending = false;
        for (const auto& part : target) {
            if (part.empty() || part == ".") continue;
            if (part == "..") {
                if (descending || relative.empty()) return false;
                relative = relative.parent_path();
            } else {
                relative /= part;
                descending = true;
            }
        }
        if (!descending) return false;

        // Never ask the kernel to follow a link. Only ENOENT from a specific
        // in-scope component is evidence of absence, not EACCES, ENOTDIR, etc.
        auto parent = checked_root();
        for (auto part = relative.begin(); part != relative.end(); ++part) {
            struct stat st {};
            if (::fstatat(parent.fd.value, part->c_str(), &st, AT_SYMLINK_NOFOLLOW) < 0)
                return errno == ENOENT;
            if (std::next(part) == relative.end())
                return planned && S_ISREG(st.st_mode) && planned(entry(parent, relative.native(), st));
            if (!S_ISDIR(st.st_mode) || !config.recursive) return false;
            Directory child(open_dir(parent.fd.value, part->native()));
            if (!same_object(child.st, st) || !parent.allows(child, cross)) return false;
            parent = std::move(child);
        }
        return false;
    }

    std::string remove_empty(const std::string& relative, const Directory& original,
                             const Directory& expected_parent, bool execute) const {
        try {
            auto parent = parent_of(relative, true);
            if (!same_object(parent.st, expected_parent.st) || parent.mount != expected_parent.mount ||
                original.mount != parent.mount)
                throw std::runtime_error("directory moved or mounted");
            auto name = relative.substr(relative.rfind('/') + 1);
            struct stat st {};
            if (::fstatat(parent.fd.value, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) < 0)
                fail("verify directory");
            if (!S_ISDIR(st.st_mode) || !same_object(st, original.st))
                throw std::runtime_error("directory changed");
            if (execute && ::unlinkat(parent.fd.value, name.c_str(), AT_REMOVEDIR) < 0)
                fail("remove empty directory");
            return {};
        } catch (const std::exception& e) {
            return e.what();
        }
    }

    struct Walk {
        const State& state;
        Candidate candidate;
        Report report;
        PlannedFile planned;
        bool execute;
        bool links = false;
        std::uint64_t total = 0;

        bool file(const Directory& parent, const std::string& relative, const struct stat& st,
                  bool protect) {
            if (st.st_dev != parent.st.st_dev) return false;  // mounted file
            if (report) return !protect && !execute && planned && planned(entry(parent, relative, st));
            if (links != S_ISLNK(st.st_mode)) return false;
            if (!links) {
                if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) >
                                          std::numeric_limits<std::uint64_t>::max() - total)
                    throw std::overflow_error("invalid directory size");
                total += st.st_size;
            }
            if (!protect && candidate) {
                auto item = entry(parent, relative, st);
                if (links) {
                    const auto name = relative.substr(relative.rfind('/') + 1);
                    item.link_target = link_text(parent.fd.value, name.c_str(), item.size);
                    if (item.link_target.empty() || !state.missing_target(item, planned)) return false;
                }
                candidate(item);
            }
            return false;
        }

        struct Branch {
            std::string name;
            dev_t device;
            ino_t inode;
            bool guarded;
        };

        struct Frame {
            Directory dir;
            std::size_t prefix_size;
            std::vector<Branch> pending;
            bool empty = true;
        };

        // Stream files; only unvisited subdirectories need a queue.
        Frame read(Directory directory, const std::string& prefix, bool protect) {
            Frame frame{std::move(directory), prefix.size(), {}};
            auto stream = entries(frame.dir.fd.value);
            while (const auto* name = next(stream.get())) {
                struct stat st {};
                if (::fstatat(frame.dir.fd.value, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
                    if (errno == ENOENT) continue;
                    fail("scan " + prefix + name);
                }
                const auto relative = prefix + name;
                const auto& rules = state.config.protected_paths;
                const bool guarded = protect || protected_entry(rules, relative, S_ISDIR(st.st_mode)) ||
                                     (S_ISLNK(st.st_mode) && protected_entry(rules, relative, true));
                if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
                    frame.empty &= file(frame.dir, relative, st, guarded);
                } else if (S_ISDIR(st.st_mode) && state.config.recursive && !((report || links) && guarded)) {
                    frame.pending.push_back({name, st.st_dev, st.st_ino, guarded});
                } else {
                    frame.empty = false;  // special files and excluded trees are retained
                }
            }
            return frame;
        }

        // Never ascend through "..": a directory may have moved since descent.
        // Unlike parent_of (for deletion), inventory must include protected trees.
        Directory reopen(const std::vector<Frame>& stack, const std::string& prefix) const {
            auto dir = state.checked_root();
            for (std::size_t i = 1; i < stack.size(); ++i) {
                const auto start = stack[i - 1].prefix_size;
                const auto name = prefix.substr(start, stack[i].prefix_size - start - 1);
                const auto& expected = stack[i].dir;
                dir = Directory(open_dir(dir.fd.value, name));
                if (!same_object(dir.st, expected.st) || dir.mount != expected.mount)
                    throw std::runtime_error("directory changed while walking");
            }
            return dir;
        }

        void visit() {
            std::string prefix;
            std::vector<Frame> stack;
            stack.push_back(read(state.checked_root(), prefix, false));
            while (!stack.empty()) {
                auto& frame = stack.back();
                if (!frame.pending.empty()) {
                    if (frame.dir.fd.value < 0) frame.dir = reopen(stack, prefix);
                    auto branch = std::move(frame.pending.back());
                    frame.pending.pop_back();
                    Directory child(open_dir(frame.dir.fd.value, branch.name));
                    if (branch.device != child.st.st_dev || branch.inode != child.st.st_ino)
                        throw std::runtime_error("directory replaced");
                    if (!frame.dir.allows(child, state.cross)) {
                        frame.empty = false;
                        continue;
                    }
                    if (child.mount != frame.dir.mount) {
                        // A bind mount across devices may lead back to an ancestor.
                        for (const auto& ancestor : stack) {
                            if (same_object(ancestor.dir.st, child.st))
                                throw std::runtime_error("mount revisits ancestor: " + prefix + branch.name);
                        }
                    }
                    // Keep the identity, but no open descriptor per ancestor.
                    frame.dir.fd = Fd(-1);
                    prefix += branch.name + "/";
                    stack.push_back(read(std::move(child), prefix, branch.guarded));
                    continue;
                }

                if (stack.size() == 1) return;  // Never prune the managed root.
                auto& parent = stack[stack.size() - 2];
                prefix.pop_back();  // strip the trailing slash for removal
                if (report && frame.empty && frame.dir.mount == parent.dir.mount) {
                    const auto error = state.remove_empty(prefix, frame.dir, parent.dir, execute);
                    report(prefix, error);
                    parent.empty &= error.empty();
                } else {
                    parent.empty = false;
                }
                prefix.resize(parent.prefix_size);
                stack.pop_back();
            }
        }
    };
};

Root::Root(const DirectoryConfig& directory, bool cross_filesystem)
    : state_(std::make_unique<State>(directory, cross_filesystem)) {}
Root::Root(Root&&) noexcept = default;
Root& Root::operator=(Root&&) noexcept = default;
Root::~Root() = default;

dev_t Root::device() const { return state_->root.st.st_dev; }

Space Root::space() const { return read_space(state_->root.fd.value); }

Space Root::space(const File& file) const { return read_space(state_->file_parent(file).fd.value); }

std::uint64_t Root::scan(const Candidate& candidate) const {
    State::Walk walk{*state_, candidate, {}, {}, false};
    walk.visit();
    return walk.total;
}

std::string Root::remove(const File& file, bool execute) const {
    try {
        if (in_use(file)) return "file in use";
        auto parent = state_->file_parent(file);
        auto name = file.relative.substr(file.relative.rfind('/') + 1);
        Fd pinned(::openat(parent.fd.value, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        if (pinned.value < 0) fail("open candidate");
        const auto st = info(pinned.value);
        if (!S_ISREG(st.st_mode) || st.st_ino != file.inode || st.st_dev != file.device ||
            mount_id(pinned.value) != parent.mount)
            return "file changed since scan";
        // Linux unlinkat is name-based: keep verification adjacent to the operation.
        verify_file(file, parent, name);
        if (execute && ::unlinkat(parent.fd.value, name.c_str(), 0) < 0) fail("unlinkat");
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}

void Root::scan_broken_links(const Candidate& candidate, const PlannedFile& planned) const {
    State::Walk walk{*state_, candidate, {}, planned, false, true};
    walk.visit();
}

std::string Root::remove_broken_link(const File& link, bool execute, const PlannedFile& planned) const {
    try {
        auto parent = state_->file_parent(link);
        const auto name = link.relative.substr(link.relative.rfind('/') + 1);
        Fd pinned(::openat(parent.fd.value, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        if (pinned.value < 0) fail("open link candidate");
        const auto st = info(pinned.value);
        if (!S_ISLNK(st.st_mode) || st.st_dev != link.device || st.st_ino != link.inode ||
            mount_id(pinned.value) != parent.mount || link.link_target.empty() ||
            link_text(pinned.value, "", link.size) != link.link_target)
            return "file changed since scan";
        // Never let a simulated removal authorize an actual unlink.
        if (!state_->missing_target(link, execute ? PlannedFile{} : planned))
            return "link target no longer missing";
        parent = state_->file_parent(link);
        verify_file(link, parent, name, S_IFLNK);
        if (execute && ::unlinkat(parent.fd.value, name.c_str(), 0) < 0) fail("unlinkat symlink");
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}

void Root::prune(bool execute, const Report& report, const Simulated& simulated_removed) const {
    if (!state_->config.recursive || !report) return;
    PlannedFile planned;
    if (!execute && simulated_removed)
        planned = [&](const File& file) { return simulated_removed(file.relative); };
    State::Walk walk{*state_, {}, report, planned, execute};
    walk.visit();
}

void Root::preview_prune(const Report& report, const PlannedFile& planned) const {
    if (!state_->config.recursive || !report) return;
    State::Walk walk{*state_, {}, report, planned, false};
    walk.visit();
}

ProcessLock::ProcessLock(const char* path) {
    constexpr int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    Fd lock(::open(path, flags));
    if (lock.value < 0 && errno == ENOENT)
        lock = Fd(::open(path, flags | O_CREAT | O_EXCL, 0644));
    if (lock.value < 0) fail("open disk-cleaner lock");
    const auto st = info(lock.value);
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || (st.st_uid != 0 && st.st_uid != ::geteuid()))
        throw std::runtime_error("unsafe disk-cleaner lock");
    if (::flock(lock.value, LOCK_EX | LOCK_NB) < 0) fail("lock disk-cleaner");
    fd_ = lock.release();
}

ProcessLock::~ProcessLock() { ::close(fd_); }

}  // namespace disk_cleaner
