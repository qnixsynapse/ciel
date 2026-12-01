#include "memory_client.hpp"

#include <nlohmann/json.hpp>

namespace tenso {

using json = nlohmann::json;

MemoryClient::MemoryClient(std::string base_url) : base_url_(std::move(base_url)) {
    while (!base_url_.empty() && base_url_.back() == '/') {
        base_url_.pop_back();
    }
}

MemoryStatus MemoryClient::get_status() {
    MemoryStatus st;
    auto resp = http_.get(base_url_ + "/api/status", 2000);
    if (!resp.ok()) {
        return st;
    }
    try {
        auto j = json::parse(resp.body);
        st.reachable = (j.value("status", "") == "ok");
        if (j.contains("active_model") && j["active_model"].is_string()) {
            st.active_model = j["active_model"].get<std::string>();
        }
        st.unconsolidated_count = j.value("unconsolidated_count", 0);
        if (j.contains("last_dream") && j["last_dream"].is_string()) {
            st.last_dream = j["last_dream"].get<std::string>();
        }
    } catch (...) {
        st.reachable = false;
    }
    return st;
}

std::string MemoryClient::read_memory() {
    auto resp = http_.get(base_url_ + "/api/memory", 3000);
    if (!resp.ok()) {
        return "";
    }
    return resp.body;
}

std::vector<std::string> MemoryClient::list_topics() {
    std::vector<std::string> topics;
    auto resp = http_.get(base_url_ + "/api/topics", 3000);
    if (!resp.ok()) {
        return topics;
    }
    try {
        auto j = json::parse(resp.body);
        if (j.is_array()) {
            for (const auto& item : j) {
                if (item.is_string()) {
                    topics.push_back(item.get<std::string>());
                } else if (item.is_object() && item.contains("name") && item["name"].is_string()) {
                    topics.push_back(item["name"].get<std::string>());
                }
            }
        }
    } catch (...) {}
    return topics;
}

bool MemoryClient::record_journal(const std::string& content, const std::string& category, const std::string& importance) {
    if (content.empty()) {
        return false;
    }
    json payload = {
        {"content", content},
        {"category", category},
        {"importance", importance}
    };
    auto resp = http_.post_json(base_url_ + "/api/record", payload.dump(), 4000);
    return resp.ok();
}

std::string MemoryClient::trigger_dream(bool force) {
    json payload = {{"force", force}};
    auto resp = http_.post_json(base_url_ + "/api/dream", payload.dump(), 120000);
    if (!resp.ok()) {
        return resp.error.empty() ? ("HTTP " + std::to_string(resp.status) + ": " + resp.body) : resp.error;
    }
    return resp.body;
}

} // namespace tenso
