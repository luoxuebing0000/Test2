#include "disk_cleaner/audit.hpp"
#include "disk_cleaner/engine.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <thread>

namespace {

using namespace disk_cleaner;
constexpr const char* usage =
    "disk-cleaner [--config FILE] (--check|--status|--once|--daemon) [--execute]";
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }

struct Options {
    std::string action;
    std::string path = "/etc/disk-cleaner/config.yaml";
    bool execute = false;
};

Options parse(int argc, char** argv) {
    Options options;
    bool custom_path = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--config" && !custom_path && i + 1 < argc) {
            options.path = argv[++i];
            custom_path = true;
        } else if (arg == "--execute" && !options.execute) {
            options.execute = true;
        } else if (options.action.empty() && (arg == "--check" || arg == "--status" ||
                                             arg == "--once" || arg == "--daemon")) {
            options.action = arg;
        } else {
            throw std::invalid_argument(usage);
        }
    }
    if (options.action.empty() ||
        (options.execute && options.action != "--daemon" && options.action != "--once"))
        throw std::invalid_argument(usage);
    return options;
}

int run(const Options& options) {
    const auto config = load_config(options.path);
    const auto& g = config.global;
    spdlog::set_level(spdlog::level::from_str(g.log_level));
    if (options.action == "--check") {
        std::cout << "Configuration OK: " << options.path << '\n';
        return 0;
    }
    if (options.execute && g.dry_run)
        throw std::invalid_argument("--execute requires global.dry_run: false");
    const bool status = options.action == "--status";
    const bool daemon = options.action == "--daemon";
    const Mode mode = status ? Mode::Status : options.execute ? Mode::Execute : Mode::DryRun;
    std::optional<ProcessLock> lock;
    std::optional<AuditLogger> log;
    if (!status) {
        lock.emplace();
        log.emplace(g.audit_log);
        // A disconnected stdout reader must not interrupt the audit trail.
        std::signal(SIGPIPE, SIG_IGN);
    }
    const auto audit = [&](const std::string& event, const Fields& fields) {
        const auto line = json_event(event, fields);
        if (log) log->append(line);
        if (event == "deleted" || event == "would_delete" || event == "skipped")
            std::cout << line << std::flush;
        else if (!daemon) std::cout << line;
        else if (event == "error") spdlog::error("{}", line);
        else if (event == "warning") spdlog::warn("{}", line);
        else if (event == "cycle_result") spdlog::info("{}", line);
    };
    if (daemon) {
        std::signal(SIGTERM, stop);
        std::signal(SIGINT, stop);
    }
    audit("start", {{"action", options.action}, {"execute", options.execute ? "true" : "false"}});
    audit("config_loaded", {{"path", options.path}});
    using namespace std::chrono;
    const seconds period(g.check_interval_seconds);
    auto next = steady_clock::now();
    bool errors = false;
    do {
        errors = run_cycle(config, mode, audit).errors;
        if (!daemon) break;

        // Skip missed ticks. Never overlap cleanups or busy-loop after a long scan.
        const auto now = steady_clock::now();
        next += period * ((now - next) / period + 1);
        while (!stopping && steady_clock::now() < next)
            std::this_thread::sleep_until(std::min(next, steady_clock::now() + milliseconds(250)));
    } while (!stopping);
    audit("exit", {{"errors", errors ? "true" : "false"}});
    return errors && !daemon ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--help") {
            std::cout << usage << '\n';
            return 0;
        }
        return run(parse(argc, argv));
    } catch (const std::exception& e) {
        std::cerr << disk_cleaner::json_event("error", {{"reason", e.what()}});
        return 1;
    }
}
