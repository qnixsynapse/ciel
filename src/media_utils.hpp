#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace ciel {

[[nodiscard]] inline std::string base64_encode(std::string_view raw) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((raw.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < raw.size()) {
        const uint32_t v = (static_cast<uint32_t>(static_cast<unsigned char>(raw[i])) << 16) |
                           (static_cast<uint32_t>(static_cast<unsigned char>(raw[i + 1])) << 8) |
                           static_cast<uint32_t>(static_cast<unsigned char>(raw[i + 2]));
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back(kTable[v & 0x3F]);
        i += 3;
    }
    if (i < raw.size()) {
        uint32_t v = static_cast<uint32_t>(static_cast<unsigned char>(raw[i])) << 16;
        const bool has_second = (i + 1 < raw.size());
        if (has_second) {
            v |= static_cast<uint32_t>(static_cast<unsigned char>(raw[i + 1])) << 8;
        }
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(has_second ? kTable[(v >> 6) & 0x3F] : '=');
        out.push_back('=');
    }
    return out;
}

[[nodiscard]] inline std::string infer_media_mime(
    std::string_view head,
    const std::filesystem::path& path = {}
) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });

    auto starts = [head](std::string_view prefix) {
        return head.size() >= prefix.size() && head.substr(0, prefix.size()) == prefix;
    };
    if (starts(std::string_view("\x89PNG\r\n\x1a\n", 8))) return "image/png";
    if (starts(std::string_view("\xff\xd8\xff", 3))) return "image/jpeg";
    if (starts("GIF87a") || starts("GIF89a")) return "image/gif";
    if (head.size() >= 12 && starts("RIFF") && head.substr(8, 4) == "WEBP") return "image/webp";
    if (head.size() >= 12 && starts("RIFF") && head.substr(8, 4) == "WAVE") return "audio/wav";
    if (starts("fLaC")) return "audio/flac";
    if (starts("OggS")) return "audio/ogg";
    if (starts("ID3")) return "audio/mpeg";
    if (head.size() >= 12 && head.substr(4, 4) == "ftyp") {
        if (ext == ".m4a") return "audio/mp4";
        if (ext == ".mov") return "video/quicktime";
        if (ext == ".m4v") return "video/x-m4v";
        return "video/mp4";
    }
    if (starts(std::string_view("\x1a\x45\xdf\xa3", 4))) {
        return (ext == ".mkv") ? "video/x-matroska" : "video/webm";
    }

    static constexpr std::pair<std::string_view, std::string_view> kExtMap[] = {
        {".png", "image/png"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"},
        {".webp", "image/webp"}, {".gif", "image/gif"}, {".wav", "audio/wav"},
        {".mp3", "audio/mpeg"}, {".flac", "audio/flac"}, {".ogg", "audio/ogg"},
        {".m4a", "audio/mp4"}, {".aac", "audio/aac"}, {".opus", "audio/opus"},
        {".mp4", "video/mp4"}, {".webm", "video/webm"}, {".mkv", "video/x-matroska"},
        {".mov", "video/quicktime"}, {".avi", "video/x-msvideo"}, {".m4v", "video/x-m4v"},
    };
    for (const auto& [e, mime] : kExtMap) {
        if (ext == e) return std::string(mime);
    }
    return {};
}

} // namespace ciel
