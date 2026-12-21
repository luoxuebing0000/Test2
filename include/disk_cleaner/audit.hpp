#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace disk_cleaner {

using Fields = std::map<std::string, std::string>;
std::string json_event(const std::string& event, const Fields& fields);

class AuditLogger {
public:
    explicit AuditLogger(const std::string& path);
    ~AuditLogger();
    void append(const std::string& line);

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace disk_cleaner
