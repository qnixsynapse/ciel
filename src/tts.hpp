#pragma once

#include "provider.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace ciel {

// Extracts clean spoken prose from assistant markdown, stripping code blocks,
// tables, math, URLs, images, HTML tags, and messy inline code.
[[nodiscard]] std::string extract_tts_prose(std::string_view markdown);

// Returns true if text contains Hiragana, Katakana, or CJK Unified Ideographs.
[[nodiscard]] bool contains_japanese(std::string_view text);

// Selects the TTS-capable model ID from listed provider models (preferring loaded models).
// Returns empty string if no model supports TTS.
[[nodiscard]] std::string select_tts_model_id(const std::vector<ProviderModelInfo>& models);

// Selects the STT-capable model ID from listed provider models (preferring a loaded
// model or preferred_model if it supports audio input, otherwise e.g. LFM3-Audio).
// Returns empty string if no model supports STT.
[[nodiscard]] std::string select_stt_model_id(
    const std::vector<ProviderModelInfo>& models,
    std::string_view preferred_model = ""
);

} // namespace ciel
