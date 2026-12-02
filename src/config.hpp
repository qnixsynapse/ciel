#pragma once

#include <string>

namespace tenso {

struct Config {
    std::string llama_url = "http://127.0.0.1:8912";
    std::string memory_url = "http://127.0.0.1:8128";
    std::string model = "";
    std::string venv_dir = "";
    int context_length = 0;       // 0 = auto-detect from llama-server
    int idle_compact_sec = 8;     // idle seconds before checking >50% compaction
    double compact_threshold = 0.50;
    double auto_compact_threshold = 0.80;
    int max_tool_iterations = 24;
    int max_request_retries = 10;
    int retry_base_sec = 3;
};

} // namespace tenso
