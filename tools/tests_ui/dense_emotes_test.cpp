// Dense native inline pixels and viewport demand. Anonymous fake assets only.
#include "app_ui.h"
#include "emote_cache.h"
#include "lvgl.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static std::int64_t clock_us = 1000000;
static std::array<lv_color_t, 320 * 480> framebuffer{};
static lv_img_dsc_t square{}, wide{};
static std::array<std::uint8_t, 96 * 48 * 3> image_pixels{};
static bool ready = true, drawing = false;
static unsigned generation = 1, acquire_calls;
static std::map<std::string, unsigned> requests;
std::int64_t esp_timer_get_time() { return clock_us; }
bool emote_cache_init() { return true; }
bool emote_cache_request(const char *id) { assert(!drawing); ++requests[id]; return true; }
static const lv_img_dsc_t *asset(const char *id) { return !std::strncmp(id, "wide", 4) ? &wide : &square; }
bool emote_cache_dimensions(const char *id, unsigned &w, unsigned &h) {
    assert(!drawing); const auto *image = ready ? asset(id) : nullptr;
    w = image ? image->header.w : 0; h = image ? image->header.h : 0; return image;
}
const lv_img_dsc_t *emote_cache_acquire(const char *id) { assert(!drawing); ++acquire_calls; return ready ? asset(id) : nullptr; }
bool emote_cache_matches(const char *id, const lv_img_dsc_t *image) { assert(!drawing); return image == asset(id); }
void emote_cache_release(const lv_img_dsc_t *) { assert(!drawing); }
const lv_img_dsc_t *emote_cache_frame(const lv_img_dsc_t *image, std::uint32_t) { assert(!drawing); return image; }
EmoteCacheStats emote_cache_stats() { EmoteCacheStats s{}; s.generation = generation; s.ready = ready ? 2 : 0; return s; }
unsigned emote_cache_collect(const char *, const char *, forearm::MediaOccurrence *, unsigned count, unsigned) { return count; }
static void pump(unsigned ms = 64) {
    for (unsigned i = 0; i < ms; i += 8) {
        clock_us += 8000; lv_tick_inc(8);
        unsigned before = 0; for (const auto &request : requests) before += request.second;
        app_ui_tick();
        unsigned after = 0; for (const auto &request : requests) after += request.second;
        assert(after - before <= 8); // Cold bursts are bounded per UI turn.
        lv_timer_handler();
    }
}
static unsigned green_pixels() {
    lv_obj_invalidate(lv_scr_act()); lv_refr_now(nullptr);
    const auto green = lv_color_make(0, 255, 0).full;
    unsigned count = 0; for (const auto pixel : framebuffer) count += pixel.full == green;
    return count;
}
static unsigned image_objects(lv_obj_t *obj) {
    unsigned count = lv_obj_check_type(obj, &lv_img_class);
    for (unsigned i = 0; i < lv_obj_get_child_cnt(obj); ++i) count += image_objects(lv_obj_get_child(obj, i));
    return count;
}
static void clear() {
    app_ui_set_fixture_mode(false); app_ui_set_fixture_mode(true); app_ui_pause(); requests.clear();
    // Measure media pixels independently of deliberately overlaid corner controls.
    for (unsigned i = 0; i < lv_obj_get_child_cnt(lv_scr_act()); ++i) {
        auto *child = lv_obj_get_child(lv_scr_act(), i);
        if (lv_obj_check_type(child, &lv_btn_class) || lv_obj_check_type(child, &lv_label_class))
            lv_obj_add_flag(child, LV_OBJ_FLAG_HIDDEN);
    }
}
static void repeated(unsigned count, const char *id = "square", bool reverse = false,
                     const char *message_id = "dense", const char *user_id = "300") {
    std::string text;
    std::vector<AppUiEmote> occurrences;
    for (unsigned i = 0; i < count; ++i) {
        occurrences.push_back({id, "e", static_cast<std::uint16_t>(text.size()), 1, true}); text += "e ";
    }
    if (reverse) std::reverse(occurrences.begin(), occurrences.end());
    assert(app_ui_append_emotes("100", message_id, user_id, "viewer", text.c_str(), occurrences.data(), occurrences.size()));
}
int main() {
    lv_init(); static lv_disp_draw_buf_t buffer;
    lv_disp_draw_buf_init(&buffer, framebuffer.data(), nullptr, framebuffer.size());
    lv_disp_drv_t display; lv_disp_drv_init(&display); display.hor_res = 320; display.ver_res = 480;
    display.direct_mode = 1; display.draw_buf = &buffer;
    display.flush_cb = [](lv_disp_drv_t *d, const lv_area_t *, lv_color_t *) { lv_disp_flush_ready(d); };
    lv_disp_drv_register(&display);
    const auto green = lv_color_make(0, 255, 0).full;
    for (unsigned i = 0; i < image_pixels.size() / 3; ++i) {
        image_pixels[i * 3] = green & 255; image_pixels[i * 3 + 1] = green >> 8; image_pixels[i * 3 + 2] = 255;
    }
    square.header.cf = wide.header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
    square.header.w = square.header.h = 48; square.data_size = 48 * 48 * 3; square.data = image_pixels.data();
    wide.header.w = 96; wide.header.h = 24; wide.data_size = 96 * 24 * 3; wide.data = image_pixels.data();
    app_ui_init(); app_ui_set_authenticated("Synthetic owner", "synthetic_room");
    lv_obj_add_event_cb(lv_scr_act(), [](lv_event_t *) { drawing = true; }, LV_EVENT_DRAW_MAIN_BEGIN, nullptr);
    lv_obj_add_event_cb(lv_scr_act(), [](lv_event_t *) { drawing = false; }, LV_EVENT_DRAW_POST_END, nullptr);
    for (const auto scale : {67U,75U,80U,90U,100U,115U,125U,133U,150U}) {
        app_ui_set_ui_scale(scale); clear(); repeated(1); pump();
        const auto unit = green_pixels();
        assert(unit > 100);
        for (const auto count : {24U,48U,80U}) {
            clear(); repeated(count, "square", true); pump();
            const auto visible = app_ui_stats().visible_emote_images;
            assert(visible > 8 && visible <= count);
            const auto pixels = green_pixels();
            if (app_ui_stats().history_height <= 480) assert(visible == count && pixels == count * unit);
            else assert(pixels <= visible * unit && pixels >= (visible - 8) * unit);
            assert(image_objects(lv_scr_act()) <= 8); // Overflow never allocates more LVGL objects.
        }
    }
    // Beyond the cap remains normal text; the accepted80 spans still render.
    app_ui_set_ui_scale(67); clear(); repeated(kAppUiMaxEmotes + 1); pump();
    assert(app_ui_stats().visible_emote_images == kAppUiMaxEmotes);
    green_pixels(); unsigned literal_pixels = 0;
    for (const auto pixel : framebuffer) literal_pixels += pixel.full == lv_color_hex(0xEEEAF5).full;
    assert(literal_pixels > 0);
    // Untrusted text in the extended marker range is escaped to visible ink.
    clear(); assert(app_ui_append("100", "marker", "300", "viewer", "?")); pump(); green_pixels();
    const auto replacement = framebuffer;
    clear(); assert(app_ui_append("100", "marker", "300", "viewer", u8"\U000F004F")); pump(); green_pixels();
    assert(!std::memcmp(replacement.data(), framebuffer.data(), sizeof(framebuffer)));

    // New viewport demand is immediate and deduplicated, not held for one second.
    clear(); ready = false; ++generation; repeated(80, "cold-square"); pump(80);
    assert(requests["cold-square"] == 1 && app_ui_stats().visible_emote_images == 0);
    const auto before_arrival = app_ui_stats(); ready = true; ++generation; pump();
    assert(app_ui_stats().visible_emote_images == 80 && app_ui_stats().history_height == before_arrival.history_height &&
           app_ui_stats().anchor_sequence == before_arrival.anchor_sequence &&
           app_ui_stats().sprite_cache_builds == before_arrival.sprite_cache_builds);

    // A tall row requests only emotes on visible lines. Scroll to the bottom
    // without waiting for retry cadence; it immediately switches demand there.
    app_ui_set_ui_scale(100); clear();
    std::array<std::string, 80> ids{}; std::array<AppUiEmote, 80> spans{}; std::string text;
    for (unsigned i = 0; i < spans.size(); ++i) {
        ids[i] = "wide" + std::to_string(i);
        spans[i] = {ids[i].c_str(), "e", static_cast<std::uint16_t>(text.size()), 1, true}; text += "e ";
    }
    assert(app_ui_append_emotes("100", "tall", "300", "viewer", text.c_str(), spans.data(), spans.size()));
    ready = false; ++generation; pump(240); assert(!requests.empty());
    for (const auto &request : requests) assert(std::stoul(request.first.substr(4)) < 40 && request.second == 1);
    requests.clear(); const auto acquires_before = acquire_calls; app_ui_scroll(100000); assert(!requests.empty());
    pump(240);
    for (const auto &request : requests) assert(std::stoul(request.first.substr(4)) >= 40 && request.second == 1);
    // Pixel output at both ends includes overflow slots, without clipping into the row separator.
    ready = true; ++generation; pump(); assert(green_pixels() > 1000 && app_ui_stats().visible_emote_images > 8);
    app_ui_scroll(-100000); pump(); assert(green_pixels() > 1000 && app_ui_stats().visible_emote_images > 8);
    const auto acquires_settled = acquire_calls; for (unsigned i = 0; i < 20; ++i) { app_ui_scroll(1); pump(8); }
    assert(acquire_calls - acquires_settled < 8 && acquire_calls >= acquires_before);
    // Removed long messages must become compact tombstones rather than retain
    // several screens of empty height. Repeated deletion is layout-idempotent.
    clear(); repeated(80, "wide", false, "removed"); pump();
    assert(app_ui_stats().history_height > 480); app_ui_scroll(300);
    app_ui_delete_message("100", "removed"); pump();
    const auto removed = app_ui_stats();
    assert(removed.retained == 1 && removed.history_height < 100 && removed.scroll_y == 0 &&
           removed.visible_emote_images == 0 && removed.emote_rows == 0);
    app_ui_delete_message("100", "removed"); pump();
    assert(app_ui_stats().history_height == removed.history_height);
    clear(); const std::string long_text(500, 'W');
    assert(app_ui_append("100", "plain-removed", "300", "viewer", long_text.c_str())); pump();
    assert(app_ui_stats().history_height > 480);
    app_ui_delete_message("100", "plain-removed"); pump(); assert(app_ui_stats().history_height < 100);

    // A batch clear above and below the reader keeps the surviving row at the
    // same pixel offset while removing old image leases and excess whitespace.
    clear(); repeated(80, "wide", false, "before-anchor"); pump();
    const auto first_height = app_ui_stats().history_height;
    assert(app_ui_append("100", "anchor", "400", "reader", "Keep this row in place."));
    repeated(80, "wide", false, "after-anchor");
    for (unsigned i = 0; i < 10; ++i) {
        const auto id = "following-" + std::to_string(i);
        assert(app_ui_append("100", id.c_str(), "500", "reader", "Another retained row."));
    }
    pump(); app_ui_scroll(first_height + 11); pump(); const auto anchored = app_ui_stats();
    assert(anchored.anchor_sequence == 2);
    app_ui_clear_user("100", "300"); pump(); const auto cleared = app_ui_stats();
    assert(cleared.history_height < anchored.history_height && cleared.anchor_sequence == anchored.anchor_sequence &&
           cleared.anchor_offset == anchored.anchor_offset && cleared.unread == anchored.unread && cleared.emote_rows == 0);
    app_ui_clear_channel("100"); pump();
    assert(app_ui_stats().history_height <= cleared.history_height && app_ui_stats().anchor_sequence == cleared.anchor_sequence);
    std::puts("Dense inline pixels passed:24/48/80 spans across9sizes, reversed metadata order, cap fallback, bounded image objects, immediate deduplicated demand, stable square arrival, tall-row visibility, compact tombstones and anchored batch clears.");
}
