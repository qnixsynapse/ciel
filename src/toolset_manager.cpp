#include "toolset_manager.hpp"

#include <algorithm>
#include <sstream>

namespace ciel {

using json = nlohmann::json;

ToolsetManager::ToolsetManager(std::string auth_dir)
    : oauth_(std::move(auth_dir)) {}

ToolsetManager::~ToolsetManager() {
    disconnect_all();
}

void ToolsetManager::set_configs(const std::vector<ToolsetConfig>& configs) {
    std::lock_guard<std::mutex> lock(mu_);
    std::unordered_map<std::string, Entry> next;
    std::vector<std::string> next_order;

    for (const auto& cfg : configs) {
        if (cfg.name.empty() || cfg.url.empty()) continue;
        if (next.count(cfg.name)) continue;
        next_order.push_back(cfg.name);
        auto it = entries_.find(cfg.name);
        if (it != entries_.end() && it->second.config.url == cfg.url) {
            it->second.config = cfg;
            next.emplace(cfg.name, std::move(it->second));
        } else {
            Entry e;
            e.config = cfg;
            next.emplace(cfg.name, std::move(e));
        }
    }
    for (auto& [k, e] : entries_) {
        if (e.client && next.find(k) == next.end()) {
            e.client->close();
        }
    }
    entries_ = std::move(next);
    order_ = std::move(next_order);
    rebuild_tool_index_locked();
}

std::vector<ToolsetConfig> ToolsetManager::configs() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<ToolsetConfig> out;
    out.reserve(order_.size());
    for (const auto& name : order_) {
        auto it = entries_.find(name);
        if (it != entries_.end()) out.push_back(it->second.config);
    }
    return out;
}

std::vector<ToolsetRuntimeStatus> ToolsetManager::statuses() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<ToolsetRuntimeStatus> out;
    out.reserve(order_.size());
    for (const auto& name : order_) {
        auto it = entries_.find(name);
        if (it == entries_.end()) continue;
        ToolsetRuntimeStatus st;
        st.config = it->second.config;
        st.connected = it->second.connected;
        st.tool_count = it->second.tools.size();
        st.last_error = it->second.last_error;
        if (st.config.auth_mode == ToolsetAuthMode::Bearer) {
            st.authenticated = !st.config.bearer_token.empty();
        } else if (st.config.auth_mode == ToolsetAuthMode::OAuth) {
            auto tok = oauth_.store().load(st.config.name, st.config.url);
            st.authenticated = tok.has_value() && (!tok->access_token.empty() || !tok->refresh_token.empty());
        } else {
            st.authenticated = true;
        }
        out.push_back(std::move(st));
    }
    return out;
}

bool ToolsetManager::set_enabled(const std::string& name, bool enabled) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(name);
    if (it == entries_.end()) return false;
    it->second.config.enabled = enabled;
    rebuild_tool_index_locked();
    return true;
}

void ToolsetManager::rebuild_tool_index_locked() {
    tool_index_.clear();
    for (const auto& name : order_) {
        auto it = entries_.find(name);
        if (it == entries_.end() || !it->second.config.enabled) continue;
        for (const auto& tool : it->second.tools) {
            tool_index_[tool.qualified_name] = {it->second.config.name, tool.name};
        }
    }
}

bool ToolsetManager::authenticate(
    const std::string& name,
    const OAuthCallbacks& callbacks,
    std::string* out_error
) {
    ToolsetConfig cfg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(name);
        if (it == entries_.end()) {
            if (out_error) *out_error = "Unknown toolset: " + name;
            return false;
        }
        cfg = it->second.config;
    }

    std::string www_auth;
    {
        McpClient probe(cfg.name, cfg.url);
        probe.set_extra_headers(cfg.headers);
        long status = 0;
        probe.initialize(5000, callbacks.should_cancel, nullptr, &status, &www_auth);
    }

    OAuthTokenSet tok;
    std::string err;
    if (!oauth_.authorize(cfg, www_auth, callbacks, tok, &err)) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(name);
        if (it != entries_.end()) it->second.last_error = err;
        if (out_error) *out_error = err;
        return false;
    }
    return true;
}

bool ToolsetManager::connect_toolset(
    const std::string& name,
    const OAuthCallbacks& callbacks,
    std::string* out_error
) {
    ToolsetConfig cfg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(name);
        if (it == entries_.end()) {
            if (out_error) *out_error = "Unknown toolset: " + name;
            return false;
        }
        cfg = it->second.config;
    }

    std::string bearer;
    if (cfg.auth_mode == ToolsetAuthMode::Bearer) {
        bearer = cfg.bearer_token;
    } else if (cfg.auth_mode == ToolsetAuthMode::OAuth) {
        // Try cached/refreshed OAuth token if present; otherwise attempt unauthenticated
        // so public/free MCP servers work and protected servers surface HTTP 401 cleanly.
        oauth_.get_valid_access_token(cfg, callbacks, bearer, nullptr);
    }

    auto client = std::make_unique<McpClient>(cfg.name, cfg.url);
    client->set_extra_headers(cfg.headers);
    if (!bearer.empty()) {
        client->set_bearer_token(bearer);
    }

    std::string err;
    long status = 0;
    std::string www_auth;
    if (!client->initialize(15000, callbacks.should_cancel, &err, &status, &www_auth)) {
        if (status == 401 && cfg.auth_mode == ToolsetAuthMode::OAuth) {
            err = "Authentication required (HTTP 401). Click Authorize (or run `ciel toolset auth " + cfg.name + "`).";
        }
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(name);
        if (it != entries_.end()) {
            it->second.connected = false;
            it->second.last_error = err;
        }
        if (out_error) *out_error = err;
        return false;
    }

    std::vector<McpToolInfo> tools;
    if (!client->list_tools(tools, 15000, callbacks.should_cancel, &err, &status, &www_auth)) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(name);
        if (it != entries_.end()) {
            it->second.connected = false;
            it->second.last_error = err;
        }
        if (out_error) *out_error = err;
        return false;
    }

    std::sort(tools.begin(), tools.end(), [](const McpToolInfo& a, const McpToolInfo& b) {
        return a.qualified_name < b.qualified_name;
    });

    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(name);
        if (it != entries_.end()) {
            if (it->second.client) it->second.client->close();
            it->second.client = std::move(client);
            it->second.tools = std::move(tools);
            it->second.connected = true;
            it->second.last_error.clear();
            rebuild_tool_index_locked();
        }
    }
    return true;
}

void ToolsetManager::connect_enabled(const OAuthCallbacks& callbacks) {
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& name : order_) {
            auto it = entries_.find(name);
            if (it != entries_.end() && it->second.config.enabled) {
                names.push_back(name);
            }
        }
    }
    for (const auto& name : names) {
        connect_toolset(name, callbacks, nullptr);
    }
}

size_t ToolsetManager::connect_enabled_if_needed(const OAuthCallbacks& callbacks) {
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& name : order_) {
            auto it = entries_.find(name);
            if (it != entries_.end() && it->second.config.enabled && !it->second.connected) {
                names.push_back(name);
            }
        }
    }
    size_t count = 0;
    for (const auto& name : names) {
        if (connect_toolset(name, callbacks, nullptr)) ++count;
    }
    return count;
}

void ToolsetManager::disconnect_all() {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& [name, entry] : entries_) {
        if (entry.client) {
            entry.client->close();
            entry.client.reset();
        }
        entry.connected = false;
    }
}

json ToolsetManager::build_tool_schemas() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> sorted_names = order_;
    std::sort(sorted_names.begin(), sorted_names.end());
    json arr = json::array();
    for (const auto& name : sorted_names) {
        auto it = entries_.find(name);
        if (it == entries_.end()) continue;
        if (!it->second.config.enabled || !it->second.connected) continue;
        for (const auto& tool : it->second.tools) {
            arr.push_back(tool.to_openai_tool());
        }
    }
    return arr;
}

std::string ToolsetManager::build_compact_index() const {
    std::lock_guard<std::mutex> lock(mu_);
    if (order_.empty()) return "No toolsets configured.";
    std::ostringstream oss;
    oss << "Configured toolsets:\n";
    for (const auto& name : order_) {
        auto it = entries_.find(name);
        if (it == entries_.end()) continue;
        oss << "- " << it->second.config.name
            << " [" << (it->second.config.enabled ? "enabled" : "disabled")
            << ", " << (it->second.connected ? (std::to_string(it->second.tools.size()) + " tools") : "disconnected")
            << "]";
        if (!it->second.config.description.empty()) {
            oss << ": " << it->second.config.description;
        }
        oss << '\n';
    }
    return oss.str();
}

bool ToolsetManager::has_tool(const std::string& qualified_name) const {
    std::lock_guard<std::mutex> lock(mu_);
    return tool_index_.find(qualified_name) != tool_index_.end();
}

std::vector<McpToolInfo> ToolsetManager::list_all_tools() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<McpToolInfo> out;
    for (const auto& name : order_) {
        auto it = entries_.find(name);
        if (it == entries_.end() || !it->second.config.enabled) continue;
        out.insert(out.end(), it->second.tools.begin(), it->second.tools.end());
    }
    return out;
}

bool ToolsetManager::call_tool(
    const std::string& qualified_name,
    const json& arguments,
    const OAuthCallbacks& callbacks,
    McpCallResult& out_result
) {
    std::string ts_name;
    std::string raw_name;
    McpClient* client = nullptr;
    ToolsetConfig cfg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto idx = tool_index_.find(qualified_name);
        if (idx == tool_index_.end()) {
            out_result = McpCallResult{};
            out_result.ok = false;
            out_result.is_error = true;
            out_result.error = format_unknown_tool_error_locked(qualified_name);
            return false;
        }
        ts_name = idx->second.first;
        raw_name = idx->second.second;
        auto it = entries_.find(ts_name);
        if (it == entries_.end() || !it->second.client) {
            out_result = McpCallResult{};
            out_result.ok = false;
            out_result.is_error = true;
            out_result.error = "Toolset '" + ts_name + "' is not connected.";
            return false;
        }
        cfg = it->second.config;
        client = it->second.client.get();
    }

    if (cfg.auth_mode == ToolsetAuthMode::OAuth) {
        std::string fresh;
        if (oauth_.get_valid_access_token(cfg, callbacks, fresh, nullptr) && !fresh.empty()) {
            client->set_bearer_token(fresh);
        }
    }

    return client->call_tool(raw_name, arguments, out_result, 60000, callbacks.should_cancel);
}

std::string ToolsetManager::format_unknown_tool_error_locked(const std::string& tool_name) const {
    std::ostringstream oss;
    oss << "Error: unknown tool `" << tool_name << "`.";
    if (tool_index_.empty()) {
        oss << " Only `python_shell` is currently available.";
    } else {
        oss << " Available tools: `python_shell`";
        for (const auto& [qname, _] : tool_index_) {
            oss << ", `" << qname << "`";
        }
        oss << ".";
    }
    return oss.str();
}

std::string ToolsetManager::format_unknown_tool_error(const std::string& tool_name) const {
    std::lock_guard<std::mutex> lock(mu_);
    return format_unknown_tool_error_locked(tool_name);
}

} // namespace ciel
