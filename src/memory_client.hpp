#pragma once

#include "http_client.hpp"
#include <string>
#include <vector>

namespace tenso {

struct MemoryStatus {
    bool reachable = false;
    std::string active_model;
    int unconsolidated_count = 0;
    std::string last_dream;
};

class MemoryClient {
public:
    explicit MemoryClient(std::string base_url);

    MemoryStatus get_status();
    std::string read_memory();
    std::vector<std::string> list_topics();
    bool record_journal(const std::string& content, const std::string& category = "session", const std::string& importance = "normal");
    std::string trigger_dream(bool force = true);

private:
    std::string base_url_;
    HttpClient http_;
};

} // namespace tenso
