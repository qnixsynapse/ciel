#include "watch/tray_sni.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unistd.h>

#ifdef CIEL_HAVE_SDBUS
#include <systemd/sd-bus.h>
#endif

namespace ciel::watch {

namespace {

constexpr double kPi = 3.14159265358979323846;

struct Rgb {
    double r;
    double g;
    double b;
};

Rgb state_accent_rgb(TrayState st) noexcept {
    switch (st) {
        case TrayState::Idle:      return {0.35, 0.72, 0.85}; // calm cyan/slate
        case TrayState::Listening: return {0.24, 0.68, 0.91}; // Breeze blue
        case TrayState::Thinking:  return {0.61, 0.45, 1.00}; // violet pulse
        case TrayState::Alert:     return {0.96, 0.50, 0.14}; // amber/coral alert
    }
    return {0.35, 0.72, 0.85};
}

uint8_t clamp_u8(double v) noexcept {
    if (v <= 0.0) return 0;
    if (v >= 255.0) return 255;
    return static_cast<uint8_t>(std::lround(v));
}

} // namespace

const char* tray_state_to_string(TrayState st) noexcept {
    switch (st) {
        case TrayState::Idle: return "idle";
        case TrayState::Listening: return "listening";
        case TrayState::Thinking: return "thinking";
        case TrayState::Alert: return "alert";
    }
    return "idle";
}

std::vector<uint8_t> StatusNotifierTray::render_orb_pixmap(TrayState state, double phase, int size) {
    const int sz = std::clamp(size, 16, 128);
    std::vector<uint8_t> buf(static_cast<size_t>(sz) * static_cast<size_t>(sz) * 4u, 0);

    const double pulse = 0.5 + 0.5 * std::sin(phase);
    const Rgb accent = state_accent_rgb(state);
    const double cx = (sz - 1) * 0.5;
    const double cy = (sz - 1) * 0.5;
    const double outer_r = sz * 0.44;
    const double inner_r = outer_r * (0.38 + 0.14 * pulse);

    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            const double dx = x - cx;
            const double dy = y - cy;
            const double dist = std::sqrt(dx * dx + dy * dy);
            if (dist > outer_r + 1.0) continue;

            // Anti-aliased outer sphere edge
            const double edge_alpha = std::clamp(outer_r + 0.75 - dist, 0.0, 1.0);

            // Obsidian base gradient with top-left specular highlight
            const double spec_dx = (x - (cx - outer_r * 0.28)) / outer_r;
            const double spec_dy = (y - (cy - outer_r * 0.28)) / outer_r;
            const double spec = std::exp(-(spec_dx * spec_dx + spec_dy * spec_dy) * 3.5) * 0.25;

            double r = 18.0 + spec * 180.0;
            double g = 22.0 + spec * 190.0;
            double b = 30.0 + spec * 210.0;

            // Glowing state core
            const double core = std::exp(-(dist * dist) / (2.0 * inner_r * inner_r));
            const double core_gain = (state == TrayState::Idle ? 0.55 : 0.85) + 0.35 * pulse;
            r += accent.r * 255.0 * core * core_gain;
            g += accent.g * 255.0 * core * core_gain;
            b += accent.b * 255.0 * core * core_gain;

            // Breathing outer rim ring
            const double ring_dist = std::abs(dist - (outer_r * 0.82));
            const double ring = std::exp(-(ring_dist * ring_dist) / 1.2) * (0.35 + 0.55 * pulse);
            r += accent.r * 255.0 * ring;
            g += accent.g * 255.0 * ring;
            b += accent.b * 255.0 * ring;

            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(sz) + static_cast<size_t>(x)) * 4u;
            // StatusNotifierItem IconPixmap expects ARGB32 in network byte order (big-endian: A, R, G, B).
            buf[idx + 0] = clamp_u8(edge_alpha * 255.0);
            buf[idx + 1] = clamp_u8(r);
            buf[idx + 2] = clamp_u8(g);
            buf[idx + 3] = clamp_u8(b);
        }
    }
    return buf;
}

StatusNotifierTray::StatusNotifierTray(ActivateCallback on_activate)
    : on_activate_(std::move(on_activate)) {}

StatusNotifierTray::~StatusNotifierTray() {
    stop();
}

void StatusNotifierTray::set_state(TrayState state, const std::string& tooltip_detail) {
    const TrayState prev = state_.exchange(state);
    bool detail_changed = false;
    if (!tooltip_detail.empty()) {
        std::lock_guard<std::mutex> lock(detail_mutex_);
        if (tooltip_detail_ != tooltip_detail) {
            tooltip_detail_ = tooltip_detail;
            detail_changed = true;
        }
    }
    if (prev != state || detail_changed) {
        state_dirty_.store(true);
    }
}

std::string StatusNotifierTray::tooltip_detail() const {
    std::lock_guard<std::mutex> lock(detail_mutex_);
    return tooltip_detail_;
}

#ifdef CIEL_HAVE_SDBUS
namespace {

struct SniContext {
    StatusNotifierTray* tray = nullptr;
    std::function<void()> on_activate;
    double phase = 0.0;
};

const char* sni_status_string(TrayState st) noexcept {
    switch (st) {
        case TrayState::Idle: return "Passive";
        case TrayState::Listening:
        case TrayState::Thinking: return "Active";
        case TrayState::Alert: return "NeedsAttention";
    }
    return "Passive";
}

int prop_get_string(sd_bus* /*bus*/, const char* /*path*/, const char* /*iface*/,
                    const char* property, sd_bus_message* reply, void* userdata, sd_bus_error* /*err*/) {
    auto* ctx = static_cast<SniContext*>(userdata);
    const std::string prop(property);
    if (prop == "Category") {
        return sd_bus_message_append(reply, "s", "ApplicationStatus");
    }
    if (prop == "Id") {
        return sd_bus_message_append(reply, "s", "ciel-watch");
    }
    if (prop == "Title") {
        return sd_bus_message_append(reply, "s", "Ciel Proactive Watcher");
    }
    if (prop == "Status") {
        return sd_bus_message_append(reply, "s", sni_status_string(ctx->tray->state()));
    }
    if (prop == "IconName" || prop == "AttentionIconName" || prop == "OverlayIconName" || prop == "AttentionMovieName") {
        return sd_bus_message_append(reply, "s", "");
    }
    if (prop == "IconThemePath") {
        return sd_bus_message_append(reply, "s", "");
    }
    return sd_bus_message_append(reply, "s", "");
}

int prop_get_bool(sd_bus* /*bus*/, const char* /*path*/, const char* /*iface*/,
                  const char* /*property*/, sd_bus_message* reply, void* /*userdata*/, sd_bus_error* /*err*/) {
    return sd_bus_message_append(reply, "b", 0);
}

int prop_get_int(sd_bus* /*bus*/, const char* /*path*/, const char* /*iface*/,
                 const char* /*property*/, sd_bus_message* reply, void* /*userdata*/, sd_bus_error* /*err*/) {
    return sd_bus_message_append(reply, "i", 0);
}

int prop_get_menu(sd_bus* /*bus*/, const char* /*path*/, const char* /*iface*/,
                  const char* /*property*/, sd_bus_message* reply, void* /*userdata*/, sd_bus_error* /*err*/) {
    return sd_bus_message_append(reply, "o", "/NO_DBUSMENU");
}

int append_pixmap_array(sd_bus_message* reply, TrayState st, double phase, bool empty = false) {
    int r = sd_bus_message_open_container(reply, 'a', "(iiay)");
    if (r < 0) return r;
    if (!empty) {
        constexpr int kSize = 24;
        const auto pixels = StatusNotifierTray::render_orb_pixmap(st, phase, kSize);
        r = sd_bus_message_open_container(reply, 'r', "iiay");
        if (r < 0) return r;
        r = sd_bus_message_append(reply, "ii", kSize, kSize);
        if (r < 0) return r;
        r = sd_bus_message_append_array(reply, 'y', pixels.data(), pixels.size());
        if (r < 0) return r;
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;
    }
    return sd_bus_message_close_container(reply);
}

int prop_get_pixmap(sd_bus* /*bus*/, const char* /*path*/, const char* /*iface*/,
                    const char* property, sd_bus_message* reply, void* userdata, sd_bus_error* /*err*/) {
    auto* ctx = static_cast<SniContext*>(userdata);
    const std::string prop(property);
    const bool empty = (prop == "OverlayIconPixmap");
    return append_pixmap_array(reply, ctx->tray->state(), ctx->phase, empty);
}

int prop_get_tooltip(sd_bus* /*bus*/, const char* /*path*/, const char* /*iface*/,
                     const char* /*property*/, sd_bus_message* reply, void* userdata, sd_bus_error* /*err*/) {
    auto* ctx = static_cast<SniContext*>(userdata);
    const TrayState st = ctx->tray->state();
    const std::string title = std::string("Ciel Watcher (") + tray_state_to_string(st) + ")";
    const std::string detail = ctx->tray->tooltip_detail();

    int r = sd_bus_message_open_container(reply, 'r', "sa(iiay)ss");
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "s", "");
    if (r < 0) return r;
    r = append_pixmap_array(reply, st, ctx->phase, /*empty=*/true);
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "ss", title.c_str(), detail.c_str());
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

int method_activate(sd_bus_message* msg, void* userdata, sd_bus_error* /*err*/) {
    auto* ctx = static_cast<SniContext*>(userdata);
    if (ctx && ctx->on_activate) {
        ctx->on_activate();
    }
    return sd_bus_reply_method_return(msg, "");
}

int method_scroll(sd_bus_message* msg, void* /*userdata*/, sd_bus_error* /*err*/) {
    return sd_bus_reply_method_return(msg, "");
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
static const sd_bus_vtable kSniVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Category", "s", prop_get_string, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Id", "s", prop_get_string, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Title", "s", prop_get_string, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Status", "s", prop_get_string, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("WindowId", "i", prop_get_int, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("IconName", "s", prop_get_string, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("IconPixmap", "a(iiay)", prop_get_pixmap, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("OverlayIconName", "s", prop_get_string, 0, 0),
    SD_BUS_PROPERTY("OverlayIconPixmap", "a(iiay)", prop_get_pixmap, 0, 0),
    SD_BUS_PROPERTY("AttentionIconName", "s", prop_get_string, 0, 0),
    SD_BUS_PROPERTY("AttentionIconPixmap", "a(iiay)", prop_get_pixmap, 0, 0),
    SD_BUS_PROPERTY("AttentionMovieName", "s", prop_get_string, 0, 0),
    SD_BUS_PROPERTY("ToolTip", "(sa(iiay)ss)", prop_get_tooltip, 0, 0),
    SD_BUS_PROPERTY("ItemIsMenu", "b", prop_get_bool, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Menu", "o", prop_get_menu, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_METHOD("Activate", "ii", "", method_activate, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SecondaryActivate", "ii", "", method_activate, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ContextMenu", "ii", "", method_activate, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Scroll", "is", "", method_scroll, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("NewTitle", "", 0),
    SD_BUS_SIGNAL("NewIcon", "", 0),
    SD_BUS_SIGNAL("NewAttentionIcon", "", 0),
    SD_BUS_SIGNAL("NewOverlayIcon", "", 0),
    SD_BUS_SIGNAL("NewToolTip", "", 0),
    SD_BUS_SIGNAL("NewStatus", "s", 0),
    SD_BUS_VTABLE_END
};
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

} // namespace
#endif // CIEL_HAVE_SDBUS

bool StatusNotifierTray::start() {
#ifdef CIEL_HAVE_SDBUS
    if (running_.load()) return true;
    const char* addr = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    if (!addr || !*addr) {
        return false;
    }
    stop_requested_.store(false);
    running_.store(true);
    thread_ = std::thread(&StatusNotifierTray::run_loop, this);
    return true;
#else
    return false;
#endif
}

void StatusNotifierTray::stop() {
    stop_requested_.store(true);
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false);
}

void StatusNotifierTray::run_loop() {
#ifdef CIEL_HAVE_SDBUS
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0 || !bus) {
        running_.store(false);
        return;
    }

    SniContext ctx;
    ctx.tray = this;
    ctx.on_activate = on_activate_;

    const std::string bus_name = "org.kde.StatusNotifierItem-" + std::to_string(static_cast<long>(getpid())) + "-1";
    sd_bus_slot* vtable_slot = nullptr;
    if (sd_bus_add_object_vtable(bus, &vtable_slot, "/StatusNotifierItem",
                                 "org.kde.StatusNotifierItem", kSniVtable, &ctx) >= 0) {
        (void)sd_bus_request_name(bus, bus_name.c_str(), 0);
        sd_bus_error err = SD_BUS_ERROR_NULL;
        (void)sd_bus_call_method(
            bus,
            "org.kde.StatusNotifierWatcher",
            "/StatusNotifierWatcher",
            "org.kde.StatusNotifierWatcher",
            "RegisterStatusNotifierItem",
            &err,
            nullptr,
            "s",
            bus_name.c_str()
        );
        sd_bus_error_free(&err);
    }

    auto last_pulse = std::chrono::steady_clock::now();
    while (!stop_requested_.load()) {
        int r = sd_bus_process(bus, nullptr);
        if (r > 0) continue;
        (void)sd_bus_wait(bus, 100000); // 100ms

        const auto now = std::chrono::steady_clock::now();
        const TrayState cur_state = state_.load();
        const int pulse_interval_ms = (cur_state == TrayState::Idle) ? 600 : 200;

        if (state_dirty_.exchange(false)) {
            (void)sd_bus_emit_signal(bus, "/StatusNotifierItem", "org.kde.StatusNotifierItem",
                                     "NewStatus", "s", sni_status_string(cur_state));
            (void)sd_bus_emit_signal(bus, "/StatusNotifierItem", "org.kde.StatusNotifierItem",
                                     "NewToolTip", "");
            (void)sd_bus_emit_signal(bus, "/StatusNotifierItem", "org.kde.StatusNotifierItem",
                                     "NewIcon", "");
            if (cur_state == TrayState::Alert) {
                (void)sd_bus_emit_signal(bus, "/StatusNotifierItem", "org.kde.StatusNotifierItem",
                                         "NewAttentionIcon", "");
            }
            last_pulse = now;
        } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_pulse).count() >= pulse_interval_ms) {
            const double step = (cur_state == TrayState::Thinking || cur_state == TrayState::Alert) ? 0.55 : 0.30;
            ctx.phase = std::fmod(ctx.phase + step, 2.0 * kPi);
            (void)sd_bus_emit_signal(bus, "/StatusNotifierItem", "org.kde.StatusNotifierItem",
                                     "NewIcon", "");
            last_pulse = now;
        }
    }

    sd_bus_slot_unref(vtable_slot);
    sd_bus_unref(bus);
#endif
    running_.store(false);
}

} // namespace ciel::watch
