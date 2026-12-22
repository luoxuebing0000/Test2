#include "disk_cleaner/engine.hpp"

#include "disk_cleaner/policy.hpp"

#include <algorithm>
#include <ctime>
#include <deque>
#include <filesystem>
#include <limits>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace disk_cleaner {
namespace {

using std::to_string;
using Fields = std::map<std::string, std::string>;

auto identity(const File& file) {
    return std::make_tuple(file.device, file.mount_id, file.parent_inode, file.inode,
                           file.ctime.tv_sec, file.ctime.tv_nsec);
}

struct Directory {
    Directory(const DirectoryConfig& cfg, bool cross) : config(cfg), root(cfg, cross) {}

    const DirectoryConfig& config;
    Root root;
    Capacity limit{};
    std::uint64_t initial = 0;
    std::uint64_t bytes = 0;
    bool usable = false;
    // Dry-run only, bounded by the cycle file limit. Replacements are not planned targets.
    std::unordered_map<std::string, decltype(identity(File{}))> planned;

    bool over_limit() const { return bytes > limit.max_bytes; }

    Root::PlannedFile planned_target() const {
        if (planned.empty()) return {};
        return [this](const File& file) {
            auto it = planned.find(file.relative);
            return it != planned.end() && it->second == identity(file);
        };
    }
};

struct Disk {
    std::vector<Directory*> directories;
    Space initial{};
    Space current{};
    bool usable = false;
};

enum class Rule { Capacity, Retention, Emergency, BrokenSymlink };

const char* name(Rule rule) {
    switch (rule) {
        case Rule::Capacity: return "capacity";
        case Rule::Retention: return "retention";
        case Rule::Emergency: return "emergency";
        case Rule::BrokenSymlink: return "broken_symlink";
    }
    throw std::logic_error("invalid rule");
}

bool older(const File& a, const File& b) {
    return std::tie(a.mtime, a.mtime_ns, a.relative) < std::tie(b.mtime, b.mtime_ns, b.relative);
}

// Bound candidate memory even when many of the oldest files cannot be removed.
// Resume after the last examined (mtime, path) on the next pass.
constexpr std::size_t page_size = 4096;

void consider(std::vector<File>& page, const File& file) {
    if (page.size() == page_size) {
        if (!older(file, page.front())) return;
        std::pop_heap(page.begin(), page.end(), older);
        page.pop_back();
    }
    page.push_back(file);
    std::push_heap(page.begin(), page.end(), older);
}

class Cycle {
public:
    Cycle(const Config& config, Mode mode, const Audit& audit, Monitor monitor)
        : config_(config), mode_(mode), audit_(audit), monitor_(std::move(monitor)) {}

    CycleResult run() {
        if (mode_ == Mode::Execute && config_.global.dry_run)
            throw std::invalid_argument("execution disabled by global.dry_run");

        inventory();
        if (mode_ == Mode::Status) return result_;

        for (auto& dir : directories_)
            if (dir.over_limit()) clean(dir, Rule::Capacity);
        if (config_.retention.enabled)
            for (auto& dir : directories_) clean(dir, Rule::Retention);
        for (auto& [device, disk] : disks_) {
            // Inventory/retention can take minutes even without a single deletion.
            if (disk.usable && mode_ == Mode::Execute) sample(disk, *disk.directories.front());
            if (disk.usable && disk.current.percent() <= config_.disk.start_cleanup_percent)
                emergency(device, disk);
        }
        for (auto& dir : directories_) clean(dir, Rule::BrokenSymlink);
        if (config_.cleaner.remove_empty_directories)
            for (auto& dir : directories_) prune(dir);

        summarize();
        return result_;
    }

private:
    const Config& config_;
    Mode mode_;
    const Audit& audit_;
    Monitor monitor_;
    const std::time_t now_ = std::time(nullptr);
    std::deque<Directory> directories_;  // Stable addresses, YAML order.
    std::map<dev_t, Disk> disks_;
    CycleResult result_;
    std::string budget_stop_;

    void error(const std::string& path, const std::string& reason) {
        result_.errors = true;
        audit_("error", {{"path", path}, {"reason", reason}});
    }

    void report_space(dev_t device, const Space& s, const char* event) const {
        audit_(event, {{"device", to_string(device)}, {"total_bytes", to_string(s.total)},
                       {"used_bytes", to_string(s.used)}, {"free_bytes", to_string(s.free)},
                       {"available_bytes", to_string(s.available)},
                       {"free_percent", to_string(s.percent())}});
    }

    void sample(Disk& disk, const Directory& dir) {
        try {
            disk.current = monitor_ ? monitor_(dir.root) : dir.root.space();
        } catch (const std::exception& ex) {
            disk.usable = false;
            error(dir.config.path, ex.what());
            return;
        }
        disk.usable = true;
        report_space(dir.root.device(), disk.current, "disk");
    }

    void inventory() {
        for (const auto& cfg : config_.directories) {
            if (!cfg.enabled) continue;
            try {
                directories_.emplace_back(cfg, config_.cleaner.cross_filesystem);
            } catch (const std::exception& ex) {
                error(cfg.path, ex.what());
                continue;
            }
            auto& dir = directories_.back();
            auto& disk = disks_[dir.root.device()];
            if (disk.directories.empty()) {
                sample(disk, dir);
                disk.initial = disk.current;
            }
            disk.directories.push_back(&dir);
            if (!disk.usable) continue;
            // Freeze these limits for the entire cycle, before any deletion.
            dir.limit = dynamic_capacity(cfg, config_.dynamic_capacity, disk.initial.percent());
            try {
                dir.initial = dir.bytes = dir.root.scan();
                dir.usable = true;
            } catch (const std::exception& ex) {
                error(cfg.path, ex.what());
                continue;
            }
            audit_("directory", {{"path", cfg.path}, {"device", to_string(dir.root.device())},
                                 {"priority", to_string(cfg.priority)}, {"bytes", to_string(dir.bytes)},
                                 {"dynamic_max_bytes", to_string(dir.limit.max_bytes)},
                                 {"dynamic_target_bytes", to_string(dir.limit.target_bytes)}});
        }
    }

    bool eligible(const File& file, Rule rule, const Disk& disk) const {
        if (rule == Rule::Capacity || rule == Rule::BrokenSymlink) return true;
        if (rule == Rule::Emergency && config_.emergency.allow_delete_unexpired &&
            disk.current.percent() <= config_.emergency.critical_free_percent)
            return true;
        return expired(config_.retention, std::filesystem::path(file.relative).filename().string(),
                       file.mtime, now_);
    }

    bool finished(const Directory& dir, Rule rule, const Disk& disk) const {
        if (!dir.usable || !disk.usable || !budget_stop_.empty()) return true;
        if (rule == Rule::Capacity) return dir.bytes <= dir.limit.target_bytes;
        return rule == Rule::Emergency && disk.current.percent() >= config_.disk.target_free_percent;
    }

    void clean(Directory& dir, Rule rule) {
        const auto& disk = disks_.at(dir.root.device());
        if (finished(dir, rule, disk)) return;
        audit_("cleanup_start", {{"rule", name(rule)}, {"directory", dir.config.path},
                                 {"priority", to_string(dir.config.priority)}});
        std::optional<File> cursor;
        while (!finished(dir, rule, disk)) {
            std::vector<File> page;
            try {
                std::uint64_t projected = 0;
                const auto collect = [&](const File& file) {
                    if (dir.planned.count(file.relative)) {
                        projected += file.size;
                        return;
                    }
                    if (rule == Rule::Emergency && file.device != dir.root.device()) return;
                    if (cursor && !older(*cursor, file)) return;
                    if (!eligible(file, rule, disk)) return;
                    consider(page, file);
                };
                if (rule == Rule::BrokenSymlink) {
                    dir.root.scan_broken_links(collect, dir.planned_target());
                } else {
                    const auto total = dir.root.scan(collect);
                    dir.bytes = total - projected;
                    if (rule == Rule::Capacity && !cursor && !dir.over_limit()) return;
                }
            } catch (const std::exception& ex) {
                dir.usable = false;
                error(dir.config.path, ex.what());
                return;
            }
            std::sort_heap(page.begin(), page.end(), older);
            for (const auto& file : page) {
                if (finished(dir, rule, disk)) return;
                // The previous deletion may have lifted us above the critical threshold.
                if (rule == Rule::Emergency && !eligible(file, rule, disk)) continue;
                act(dir, file, rule);
            }
            if (page.size() < page_size) return;
            cursor = std::move(page.back());
        }
    }

    void act(Directory& dir, const File& file, Rule rule) {
        const auto& limits = config_.cleaner;
        const auto max_bytes = limits.max_delete_bytes_per_cycle;
        const bool link = rule == Rule::BrokenSymlink;
        Fields fields{{"rule", name(rule)}, {"directory", dir.config.path},
                      {"priority", to_string(dir.config.priority)}, {"device", to_string(file.device)},
                      {"path", dir.config.path + "/" + file.relative}, {"bytes", to_string(file.size)}};
        if (max_bytes && file.size > max_bytes - result_.bytes) {
            fields["reason"] = "max_delete_bytes_per_cycle";
            audit_("skipped", fields);
            return;
        }
        if (file.size > std::numeric_limits<std::uint64_t>::max() - result_.bytes ||
            (!link && file.size > dir.bytes)) {
            dir.usable = false;
            error(dir.config.path, "inconsistent directory or cycle byte count");
            return;
        }
        if (mode_ == Mode::Execute) {
            // A candidate scan or previous skipped unlink may take a long time.
            // Reconfirm both the recovery target and permission to bypass age.
            if (rule == Rule::Emergency) {
                auto& disk = disks_.at(file.device);
                sample(disk, dir);
                if (finished(dir, rule, disk) || !eligible(file, rule, disk)) return;
            }
            audit_("delete_attempt", fields);
        }
        const auto reason = link
            ? dir.root.remove_broken_link(file, mode_ == Mode::Execute, dir.planned_target())
            : dir.root.remove(file, mode_ == Mode::Execute);
        if (!reason.empty()) {
            fields["reason"] = reason;
            if (reason != "file in use" && reason != "file changed since scan" &&
                reason != "link target no longer missing")
                result_.errors = true;
            audit_("skipped", fields);
            return;
        }
        ++result_.files;
        result_.bytes += file.size;
        if (!link) dir.bytes -= file.size;
        if (result_.files >= limits.max_files_per_cycle) budget_stop_ = "max_files_per_cycle";
        if (max_bytes && result_.bytes == max_bytes) budget_stop_ = "max_delete_bytes_per_cycle";
        audit_(mode_ == Mode::Execute ? "deleted" : "would_delete", fields);
        update_space(dir, file);
    }

    void update_space(Directory& dir, const File& file) {
        const auto disk = disks_.find(file.device);
        if (mode_ == Mode::DryRun) {
            dir.planned.emplace(file.relative, identity(file));
            if (!file.link_target.empty()) return;
            // Logical file size drives quotas; only allocated blocks on a last link
            // could be returned to the filesystem. The projection is approximate.
            if (disk == disks_.end() || file.nlink != 1) return;
            auto& s = disk->second.current;
            const auto release = std::min(s.used, file.allocated);
            s.used -= release;
            s.free += release;
            s.available += release;
            return;
        }
        if (disk != disks_.end()) {
            sample(disk->second, *disk->second.directories.front());
            return;
        }
        // A nested mount explicitly included via cross_filesystem can differ from
        // every configured root. Its released space must not be credited to the root.
        Space observed{};
        try {
            observed = dir.root.space(file);
        } catch (const std::exception& ex) {
            dir.usable = false;
            error(dir.config.path, ex.what());
            return;
        }
        report_space(file.device, observed, "disk");
    }

    void emergency(dev_t device, Disk& disk) {
        auto& dirs = disk.directories;
        std::stable_sort(dirs.begin(), dirs.end(), [](const Directory* a, const Directory* b) {
            if (a->over_limit() != b->over_limit()) return a->over_limit();
            return a->config.priority < b->config.priority;
        });
        for (auto* dir : dirs) {
            if (!disk.usable || disk.current.percent() >= config_.disk.target_free_percent) break;
            clean(*dir, Rule::Emergency);
        }
        const bool reached = disk.usable && disk.current.percent() >= config_.disk.target_free_percent;
        audit_("emergency_result", {{"device", to_string(device)},
                                    {"target_free_percent", to_string(config_.disk.target_free_percent)},
                                    {"free_percent", to_string(disk.current.percent())},
                                    {"target_reached", reached ? "true" : "false"}});
        if (!reached) warn("emergency", to_string(device), disk.usable);
    }

    void warn(const std::string& rule, const std::string& scope, bool usable) const {
        audit_("warning", {{"rule", rule}, {"scope", scope},
                           {"reason", !usable ? "measurement failed" : budget_stop_.empty()
                               ? "insufficient eligible files" : budget_stop_}});
    }

    void prune(Directory& dir) {
        if (!dir.usable || !dir.config.recursive || !disks_.at(dir.root.device()).usable) return;
        bool reporting = false;
        const auto report = [&](const std::string& relative, const std::string& reason) {
            reporting = true;
            const auto path = dir.config.path + "/" + relative;
            if (!reason.empty()) error(path, reason);
            else audit_(mode_ == Mode::Execute ? "removed_directory" : "would_remove_directory",
                        {{"path", path}});
            reporting = false;
        };
        try {
            if (mode_ == Mode::DryRun) dir.root.preview_prune(report, dir.planned_target());
            else dir.root.prune(true, report);
        } catch (const std::exception& ex) {
            if (reporting) throw;  // Never continue deleting after an audit failure.
            error(dir.config.path, ex.what());
        }
    }

    void summarize() const {
        for (const auto& dir : directories_) {
            if (!dir.usable) continue;
            const bool triggered = dir.initial > dir.limit.max_bytes;
            const bool reached = dir.bytes <= dir.limit.target_bytes;
            audit_("directory_result", {{"path", dir.config.path}, {"bytes", to_string(dir.bytes)},
                                        {"capacity_triggered", triggered ? "true" : "false"},
                                        {"target_reached", reached ? "true" : "false"}});
            if (triggered && !reached) warn("capacity", dir.config.path, disks_.at(dir.root.device()).usable);
        }
        for (const auto& [device, disk] : disks_) {
            if (!disk.usable) continue;
            const auto gain = disk.current.available - std::min(disk.initial.available, disk.current.available);
            audit_("disk_result", {{"device", to_string(device)},
                                  {"initial_available_bytes", to_string(disk.initial.available)},
                                  {"available_bytes", to_string(disk.current.available)},
                                  {"available_gain_bytes", to_string(gain)},
                                  {"free_percent", to_string(disk.current.percent())},
                                  {"projected", mode_ == Mode::DryRun ? "true" : "false"}});
        }
        audit_("cycle_result", {{"files", to_string(result_.files)}, {"bytes", to_string(result_.bytes)},
                                {"dry_run", mode_ == Mode::DryRun ? "true" : "false"},
                                {"budget_stop", budget_stop_}, {"errors", result_.errors ? "true" : "false"}});
    }
};

}  // namespace

CycleResult run_cycle(const Config& config, Mode mode, const Audit& audit, Monitor monitor) {
    return Cycle(config, mode, audit, std::move(monitor)).run();
}

}  // namespace disk_cleaner
