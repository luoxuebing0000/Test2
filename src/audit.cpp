#include "disk_cleaner/audit.hpp"
#include "disk_cleaner/filesystem.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <ctime>
#include <filesystem>
#include <stdexcept>
#include <system_error>

namespace disk_cleaner {
namespace {

[[noreturn]] void io_error(const char* message) {
    throw std::system_error(errno, std::generic_category(), message);
}

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() { if (fd_ >= 0) close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;

    int get() const { return fd_; }
    void reset(int fd) {
        if (fd < 0) io_error("open audit path");
        if (fd_ >= 0) close(fd_);
        fd_ = fd;
    }

private:
    int fd_;
};

// Retain valid UTF-8, escape arbitrary bytes in Linux filenames.
std::size_t utf8_length(const unsigned char* p, std::size_t remaining) {
    if (*p < 0x80) return 1;
    if (*p < 0xc2 || *p > 0xf4) return 0;
    const std::size_t n = *p < 0xe0 ? 2 : *p < 0xf0 ? 3 : 4;
    if (n > remaining) return 0;
    for (std::size_t i = 1; i < n; ++i)
        if ((p[i] & 0xc0) != 0x80) return 0;
    if ((*p == 0xe0 && p[1] < 0xa0) || (*p == 0xed && p[1] > 0x9f) ||
        (*p == 0xf0 && p[1] < 0x90) || (*p == 0xf4 && p[1] > 0x8f)) return 0;
    return n;
}

std::string quote(const std::string& s) {
    constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (std::size_t i = 0; i < s.size();) {
        const auto* p = reinterpret_cast<const unsigned char*>(s.data() + i);
        auto n = utf8_length(p, s.size() - i);
        if (!n || *p < 32) {
            out += "\\u00";
            out += hex[*p >> 4];
            out += hex[*p & 15];
            ++i;
        } else {
            if (*p == '"' || *p == '\\') out += '\\';
            out.append(s, i, n);
            i += n;
        }
    }
    return out + '"';
}

void validate(const struct stat& file) {
    if (!S_ISREG(file.st_mode) || file.st_nlink != 1 || file.st_uid != geteuid())
        throw std::runtime_error("unsafe audit file");
}

}  // namespace

std::string json_event(const std::string& event, const Fields& fields) {
    std::string line = "{\"timestamp\":" + std::to_string(std::time(nullptr)) +
                       ",\"event\":" + quote(event);
    for (const auto& field : fields)
        line += "," + quote(field.first) + ":" + quote(field.second);
    return line + "}\n";
}

struct AuditLogger::State {
    Fd parent{open_directory_fd("/")};
    Fd file;
    std::string name;
    std::uint64_t size = 0;

    explicit State(const std::filesystem::path& path) : name(path.filename()) {
        if (!path.is_absolute() || name.empty() || name == "." || name == "..")
            throw std::invalid_argument("invalid audit path");
        for (const auto& part : path.parent_path().relative_path()) {
            if (part == "." || part == "..") throw std::invalid_argument("unsafe audit directory");
            if (mkdirat(parent.get(), part.c_str(), 0750) < 0 && errno != EEXIST)
                io_error("create audit directory");
            parent.reset(openat(parent.get(), part.c_str(), O_PATH | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
        }
        open_log();
    }

    void open_log() {
        struct stat st{};
        if (fstatat(parent.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) validate(st);
        else if (errno != ENOENT) io_error("check audit file");
        file.reset(openat(parent.get(), name.c_str(),
                          O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0640));
        if (fstat(file.get(), &st) < 0) io_error("stat audit log");
        validate(st);
        size = st.st_size;
    }

    void rotate() {
        const std::string backup = name + ".1";
        struct stat st{}, current{};
        if (fstatat(parent.get(), backup.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) validate(st);
        else if (errno != ENOENT) io_error("check audit backup");
        if (fstatat(parent.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) < 0 ||
            fstat(file.get(), &current) < 0) io_error("check audit rotation");
        validate(st);
        if (st.st_dev != current.st_dev || st.st_ino != current.st_ino)
            throw std::runtime_error("audit file changed");
        if (renameat(parent.get(), name.c_str(), parent.get(), backup.c_str()) < 0)
            io_error("rotate audit log");
        open_log();
    }
};

AuditLogger::AuditLogger(const std::string& path) : state_(std::make_unique<State>(path)) {}
AuditLogger::~AuditLogger() = default;

void AuditLogger::append(const std::string& line) {
    constexpr std::uint64_t limit = 10 * 1024 * 1024;
    if (state_->size && state_->size + line.size() > limit) state_->rotate();
    for (std::size_t offset = 0; offset < line.size();) {
        const auto n = write(state_->file.get(), line.data() + offset, line.size() - offset);
        if (n == -1 && errno == EINTR) continue;
        if (n <= 0) io_error("write audit log");
        offset += n;
        state_->size += n;
    }
}

}  // namespace disk_cleaner
