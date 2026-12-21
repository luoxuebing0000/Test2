#pragma once

#include "disk_cleaner/config.hpp"
#include "disk_cleaner/filesystem.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace disk_cleaner {

enum class Mode { Status, DryRun, Execute };

using Audit = std::function<void(const std::string&, const std::map<std::string, std::string>&)>;
using Monitor = std::function<Space(const Root&)>;

struct CycleResult {
    // Successful file actions and logical bytes (projected in DryRun).
    std::uint64_t files = 0;
    std::uint64_t bytes = 0;
    bool errors = false;
};

// The caller holds the process lock across all cycles.
CycleResult run_cycle(const Config& config, Mode mode, const Audit& audit, Monitor monitor = {});

}  // namespace disk_cleaner
