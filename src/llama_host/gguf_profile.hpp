#pragma once

#include "engine/fit_planner.hpp"

#include <string>

namespace ciel::llama_host {

/// Inspects a GGUF file header (no tensor allocation) to populate `ModelMemoryProfile`.
[[nodiscard]] bool inspect_gguf_profile(
    const std::string& model_path,
    ciel::engine::ModelMemoryProfile& out_profile,
    std::string* out_error = nullptr
);

} // namespace ciel::llama_host
