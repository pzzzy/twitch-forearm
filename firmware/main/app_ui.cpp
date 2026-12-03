#include "app_ui.h"
#include "forearm/chat_header.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <new>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "emote_cache.h"
#include "forearm/chat_store.h"
#include "forearm_fonts.h"
#include "lvgl.h"

namespace {
constexpr std::size_t kHistory = 512;
constexpr std::size_t kVisibleRows = 14;
int kSide = 12;
int kAuthorWidth = 224; // Keeps every author clear of the floating cog.
int row_top = 8, header_gap = 16, body_bottom = 12, minimum_row_height = 76, line_space = 4;
constexpr std::array<unsigned, 9> kScalePercent{67, 75, 80, 90, 100, 115, 125, 133, 150};
constexpr std::array<unsigned, 9> kBodySizes{16, 18, 20, 22, 24, 28, 30, 32, 36};
unsigned scale_index = 4;
const lv_font_t *ascii_author_font = &lv_font_montserrat_20;
const lv_font_t *custom_fallback = nullptr;
void (*scale_change_handler)(unsigned) = nullptr;
unsigned requested_scale = 100;
bool scale_update_requested = false, scale_commit_requested = false, scale_contact = false;
void (*startup_preview_callback)() = nullptr;
bool startup_preview_requested = false;
static_assert(sizeof(lv_color_t) == 2, "Native row sprites require RGB565 pixels");
constexpr std::size_t kBodyBytes = 2057 + 3 * kAppUiMaxEmotes;
constexpr std::size_t kImageObjects = 8;
static_assert(kAppUiMaxEmotes <= 256, "Compact emote ID indices require at most256 occurrences");
constexpr std::uint32_t kEmoteMarker = 0xF0000;
constexpr bool kSpriteCacheDefault = true;
constexpr std::size_t kSpriteEntries = 32;
constexpr std::size_t kSpriteBudget = 2 * 1024 * 1024;
constexpr std::size_t kSpriteMaximumEntry = 1024 * 1024;
constexpr std::size_t kAuthorEntries = 16;
constexpr std::size_t kAuthorBudget = 256 * 1024;
constexpr std::size_t kAuthorMaximumEntry = 64 * 1024;
constexpr auto kTag = "chat-ui";
constexpr std::uint32_t kInk = 0x08090C;
constexpr std::uint32_t kSurface = 0x111017;
constexpr std::uint32_t kText = 0xEEEAF5;
constexpr std::uint32_t kMuted = 0xB9B0C8;
constexpr std::uint32_t kViolet = 0xBE98F1;
constexpr std::uint32_t kAmber = 0xEBC17E;
using Store = forearm::ChatStore<kHistory>;

struct EmoteSpan {
    std::uint16_t offset = 0, length = 0;
    std::uint16_t width = 0, height = 0;
    std::uint8_t id = 0;
    bool ready = false;
};
// Variable-size PSRAM record: advances[count], spans[count], unique IDs[][129].
// Repeated emotes retain one ID rather than80 copies of the same CDN key.
struct EmoteRow {
    unsigned count = 0, id_count = 0;
    std::uint16_t *advances() { return reinterpret_cast<std::uint16_t *>(this + 1); }
    const std::uint16_t *advances() const { return reinterpret_cast<const std::uint16_t *>(this + 1); }
    EmoteSpan *spans() { return reinterpret_cast<EmoteSpan *>(advances() + count); }
    const EmoteSpan *spans() const { return reinterpret_cast<const EmoteSpan *>(advances() + count); }
    char *id(unsigned index) { return reinterpret_cast<char *>(spans() + count) + spans()[index].id * 129; }
    const char *id(unsigned index) const { return reinterpret_cast<const char *>(spans() + count) + spans()[index].id * 129; }
};
struct RowMedia {
    std::array<std::uint16_t, kAppUiMaxEmotes> advances{};
    std::array<lv_point_t, kAppUiMaxEmotes> positions{};
    std::array<const lv_img_dsc_t *, kAppUiMaxEmotes> sources{}, frames{};
    std::array<bool, kAppUiMaxEmotes> visible{};
    std::array<bool, kAppUiMaxEmotes> positioned{};
    unsigned count = 0;
    std::uint64_t sequence = 0;
    std::uint16_t revision = 0;
    std::uint32_t font_generation = 0;
    std::array<std::uint32_t, kAppUiMaxEmotes> acquire_generation{};
};
struct ModerationMetadata {
    char source_channel_id[33]{};
    char source_message_id[65]{};
    bool protected_target = false;
};

struct Layout {
    std::uint64_t sequence = 0;
    char badges[96]{};
    std::uint32_t name_color = 0;
    std::int32_t height = 0;
    EmoteRow *emotes = nullptr;
    ModerationMetadata *moderation = nullptr;
    std::uint16_t author_height = 27;
    std::uint16_t revision = 1;
    std::uint32_t catalog_generation = 0;
    bool presented = false;
    bool tombstone = false;
};
struct Row {
    lv_obj_t *button = nullptr;
    lv_obj_t *author = nullptr;
    lv_obj_t *body = nullptr;
    lv_obj_t *badges = nullptr;
    forearm::HeaderBadges badge_icons{};
    char *body_text = nullptr;
    lv_draw_label_hint_t text_hint{-1, 0, 0};
    std::uint64_t sequence = 0;
    std::int32_t top = -1;
    std::int32_t height = -1;
    std::int32_t body_height = -1;
    std::uint16_t body_y = 43;
    std::uint16_t revision = 0;
    std::uint32_t font_generation = 0;
    bool deleted = false;
    bool sprite_attempted = false;
    bool author_attempted = false;
    RowMedia *media = nullptr;
    std::array<lv_obj_t *, kImageObjects> images{};
};

Store *store = nullptr;
Layout *layout = nullptr; // One lifetime PSRAM allocation; visible rows stay internal.
std::array<Row, kVisibleRows> rows{};
std::size_t layout_count = 0;
std::int32_t total_height = 0;
std::int32_t scroll_y = 0;
int width = 320;
int height = 480;
int chat_height = 480;
lv_font_t message_font = lv_font_montserrat_24;
lv_font_t inline_font = lv_font_montserrat_24;
const std::uint16_t *active_emote_advances = nullptr;
struct InlineMetrics {
    const std::uint16_t *previous = active_emote_advances;
    explicit InlineMetrics(const std::uint16_t *advances) { active_emote_advances = advances; }
    ~InlineMetrics() { active_emote_advances = previous; }
};
bool update_guard = false;
bool layout_dirty = false;
bool follow_dirty = false;
bool history_expired = false;
bool demo = false;
bool fixture_mode = false;
bool authenticated = false;
bool login_visible = false;
std::uint32_t appended = 0;
std::uint32_t rejected = 0;
std::uint32_t taps = 0;
std::uint32_t scrolls = 0;
std::uint32_t emote_rows = 0;
std::uint32_t last_ready_emotes = 0;
std::uint32_t last_media_generation = 0, last_catalog_generation = 0;
std::uint32_t media_availability_epoch = 1;
std::uint64_t next_media_request_ms = 0, catalog_scan_sequence = 0;
bool catalog_scan_active = false, media_replan_pending = false;
std::uint32_t font_generation = 1;
std::uint32_t label_updates = 0;
struct BodySprite {
    std::uint64_t sequence = 0;
    std::uint64_t last_used = 0;
    std::uint32_t font_generation = 0;
    bool deleted = false;
    std::uint16_t revision = 0;
    int width = 0;
    int height = 0;
    std::size_t bytes = 0;
    lv_color_t *pixels = nullptr;
    lv_img_dsc_t image{};
};
std::array<BodySprite, kSpriteEntries> body_sprites{};
bool sprite_cache_enabled = kSpriteCacheDefault;
bool backdrop_culling_enabled = true;
std::uint64_t backdrop_pixels_skipped = 0;
std::uint32_t backdrop_culled_draws = 0;
std::uint32_t backdrop_fallback_draws = 0;
std::size_t sprite_cache_bytes = 0;
std::uint64_t sprite_clock = 0;
std::uint32_t sprite_cache_hits = 0;
std::uint32_t sprite_cache_misses = 0;
std::uint32_t sprite_cache_builds = 0;
std::uint32_t sprite_cache_evictions = 0;
std::uint32_t sprite_cache_rejected = 0;
std::uint64_t sprite_cache_build_total_us = 0;
std::uint32_t sprite_cache_build_max_us = 0;
lv_obj_t *sprite_canvas = nullptr;
lv_color_t sprite_canvas_dummy{};
struct AuthorSprite {
    char name[101]{};
    const lv_font_t *font = nullptr;
    std::uint32_t font_generation = 0;
    std::uint64_t last_used = 0;
    std::uint16_t height = 0;
    std::uint8_t gutter = 0;
    lv_color_t text_color{};
    lv_color_t *pixels = nullptr;
    std::size_t bytes = 0;
    lv_img_dsc_t image{};
};
std::array<AuthorSprite, kAuthorEntries> author_sprites{};
bool author_cache_enabled = true;
std::uint32_t author_cache_bytes = 0, author_cache_hits = 0, author_cache_misses = 0;
std::uint32_t author_cache_builds = 0, author_cache_evictions = 0, author_cache_rejected = 0;
std::uint64_t author_cache_clock = 0, author_cache_build_total_us = 0;
std::uint32_t author_cache_build_max_us = 0;
std::uint64_t demo_serial = 0;
std::uint64_t next_demo_ms = 0;
std::uint64_t pressed_sequence = 0;
std::uint32_t pressed_tick = 0;
lv_point_t pressed_point{};
bool gesture_cancelled = false;
char channel[96]{};
char network_status[128] = "Offline";
char account_name[96] = "Not connected";
char transient_status[128] = "";
void (*login_callback)() = nullptr;

lv_obj_t *screen = nullptr;
lv_obj_t *chat = nullptr;
lv_obj_t *content = nullptr;
lv_obj_t *empty_hint = nullptr;
lv_obj_t *follow_button = nullptr;
lv_obj_t *follow_label = nullptr;
lv_obj_t *settings_hit = nullptr;
lv_obj_t *settings_visual = nullptr;
bool settings_requested = false;
bool settings_contact = false;
bool settings_dragged = false;
lv_point_t settings_pressed_point{};
std::uint32_t settings_pressed_tick = 0;
lv_obj_t *overlay = nullptr;
lv_obj_t *fixture_badge = nullptr;
bool selection_visible = false;
bool account_visible = false;
bool account_refresh = false;
lv_obj_t *size_slider = nullptr, *size_caption = nullptr;
lv_obj_t *size_preview_author = nullptr, *size_preview_body = nullptr, *size_preview = nullptr;
lv_obj_t *settings_account = nullptr, *settings_network = nullptr, *settings_detail = nullptr, *settings_connect = nullptr, *settings_credits = nullptr, *settings_startup = nullptr;
bool read_only_profile = true;
std::uint32_t profile_generation = 1;
std::uint32_t target_profile_generation = 0;
std::uint32_t pending_profile_generation = 0;
bool close_requested = false;
bool connect_requested = false;
bool upgrade_requested = false;
enum class ModerationView { None, Selection, Timeout, Confirm, Pending, Result };
enum class ModerationNavigation { None, Selection, Timeout, Delete, Ban, Seconds30, Seconds60, Seconds600, Submit, Undo, Result };
ModerationView moderation_view = ModerationView::None;
ModerationNavigation moderation_navigation = ModerationNavigation::None;
forearm::ModerationCapabilities moderation_caps{};
forearm::ModerationRequest moderation_target{};
forearm::ModerationRequest pending_moderation{};
forearm::ModerationResult moderation_result{};
char selected_author[224]{};
char selected_channel[224]{};
char pending_author[224]{};
char pending_channel[224]{};
bool selected_metadata_verified = false;
bool pending_metadata_verified = false;
bool moderation_pending = false;
bool moderation_refresh = false;
bool moderation_result_ready = false;
std::uint32_t next_moderation_request = 1;
std::uint32_t moderation_submitted = 0;
std::uint32_t modal_generation = 0;
std::uint32_t modal_ready_tick = 0;
lv_obj_t *confirmation_button = nullptr;
lv_obj_t *modal_pressed_button = nullptr;
std::uint32_t modal_pressed_generation = 0;
std::uint32_t modal_pressed_tick = 0;
lv_point_t modal_pressed_point{};
bool modal_dragged = false;
bool (*moderation_callback)(const forearm::ModerationRequest &) = nullptr;
void (*moderation_login_callback)() = nullptr;

struct Duration {
    std::uint32_t last = 0;
    std::uint32_t maximum = 0;
    std::uint64_t total = 0;
    std::uint32_t calls = 0;
};
Duration tick_duration, layout_duration, render_duration, measure_duration;
Duration backdrop_draw_duration, author_draw_duration, author_style_duration;
Duration opaque_body_duration, author_blit_duration;
std::uint64_t text_draw_total_us = 0;
std::uint32_t text_draw_calls = 0;
std::uint32_t text_draw_max_us = 0;
void record(Duration &duration, std::uint32_t elapsed) {
    duration.last = elapsed;
    duration.maximum = std::max(duration.maximum, elapsed);
    duration.total += elapsed;
    ++duration.calls;
}
struct ScopedDuration {
    Duration &duration;
    std::int64_t start = esp_timer_get_time();
    ~ScopedDuration() { record(duration, static_cast<std::uint32_t>(esp_timer_get_time() - start)); }
};

std::uint64_t now_ms() { return static_cast<std::uint64_t>(esp_timer_get_time() / 1000); }
lv_color_t color(std::uint32_t value) { return lv_color_hex(value); }

lv_obj_t *plain(lv_obj_t *parent, int x, int y, int w, int h, std::uint32_t bg) {
    auto *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(obj, color(bg), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    return obj;
}

lv_obj_t *label(lv_obj_t *parent, const char *text, int x, int y, int w,
                const lv_font_t *font, std::uint32_t foreground) {
    auto *obj = lv_label_create(parent);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_width(obj, w);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, color(foreground), 0);
    lv_obj_set_style_text_line_space(obj, line_space, 0);
    lv_label_set_text(obj, text ? text : "");
    return obj;
}

lv_obj_t *button(lv_obj_t *parent, const char *text, int x, int y, int w, int h,
                 lv_event_cb_t callback, std::uint32_t bg = 0x241B32) {
    auto *obj = lv_btn_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(obj, color(bg), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, 10, 0);
    lv_obj_set_style_bg_color(obj, color(0x49315E), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(obj, LV_OPA_50, LV_STATE_DISABLED);
    auto *caption = label(obj, text, 0, 0, w - 12, ascii_author_font, kText);
    lv_obj_clear_flag(caption, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_text_align(caption, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(caption);
    if (callback) lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, nullptr);
    return obj;
}

std::int32_t max_scroll() { return std::max<std::int32_t>(0, total_height - chat_height); }

std::size_t first_visible(std::int32_t *top_out = nullptr) {
    std::int32_t top = 0;
    std::size_t index = 0;
    while (index + 1 < layout_count && top + layout[index].height <= scroll_y) {
        top += layout[index].height;
        ++index;
    }
    if (top_out) *top_out = top;
    return index;
}

void synchronize_anchor() {
    if (!store || !store->paused() || layout_count == 0) return;
    const auto index = first_visible();
    store->pauseAt(layout[index].sequence);
}

void update_status() {
    if (!store || !follow_label) return;
    char caption[64];
    static char previous_caption[64] = "";
    static bool previous_paused = false;
    const bool paused = store->paused();
    if (paused) {
        if (store->unread() > 9999) std::snprintf(caption, sizeof(caption), LV_SYMBOL_DOWN " Go live / 9999+");
        else if (store->unread()) std::snprintf(caption, sizeof(caption), LV_SYMBOL_DOWN " Go live / %lu", static_cast<unsigned long>(store->unread()));
        else std::snprintf(caption, sizeof(caption), LV_SYMBOL_DOWN "  Go live");
    } else std::snprintf(caption, sizeof(caption), LV_SYMBOL_PAUSE);
    if (paused == previous_paused && !std::strcmp(caption, previous_caption)) return;
    std::snprintf(previous_caption, sizeof(previous_caption), "%s", caption);
    previous_paused = paused;
    if (paused) {
        const int pill_width = store->unread() > 9999 ? 228 : store->unread() ? 220 : 160;
        lv_obj_set_size(follow_button, pill_width, 52);
        lv_obj_set_pos(follow_button, 10, 10);
        lv_obj_set_width(follow_label, pill_width - 16);
        lv_obj_set_style_radius(follow_button, 26, 0);
        lv_obj_set_style_bg_color(follow_button, color(0x8E60C8), 0);
        lv_obj_set_style_bg_opa(follow_button, LV_OPA_COVER, 0);
    } else {
        lv_obj_set_size(follow_button, 52, 52);
        lv_obj_set_pos(follow_button, 10, 10);
        lv_obj_set_width(follow_label, 40);
        lv_obj_set_style_radius(follow_button, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(follow_button, color(kSurface), 0);
        lv_obj_set_style_bg_opa(follow_button, LV_OPA_30, 0);
    }
    lv_label_set_text(follow_label, caption);
    lv_obj_center(follow_label);
}

bool emote_glyph(const lv_font_t *, lv_font_glyph_dsc_t *out, std::uint32_t letter, std::uint32_t) {
    if (letter < kEmoteMarker || letter >= kEmoteMarker + kAppUiMaxEmotes) return false;
    *out = {};
    const auto index = letter - kEmoteMarker;
    out->adv_w = active_emote_advances && active_emote_advances[index] ?
        active_emote_advances[index] : lv_font_get_line_height(&message_font) + 1;
    out->bpp = 1;
    return true; // Zero ink; the matching bounded image object supplies pixels.
}
const std::uint8_t *emote_bitmap(const lv_font_t *, std::uint32_t) { return nullptr; }

const char *plain_author(const forearm::Message &message) {
    return !message.user_login.view().empty() && !forearm_font_supports_text(message.display_name.c_str()) ?
           message.user_login.c_str() : message.display_name.c_str();
}
int header_icon_size() { return std::clamp<int>(lv_font_get_line_height(ascii_author_font) * 3 / 4, 12, 18); }
void compact_author(const char *full, const lv_font_t *font, int available, char *out, std::size_t bytes) {
    std::snprintf(out, bytes, "%s", full);
    auto length = std::strlen(out);
    if (lv_txt_get_width(out, length, font, 0, LV_TEXT_FLAG_NONE) <= available)
        return;
    length = std::min(length, bytes - 4);
    while (length && (static_cast<unsigned char>(out[length]) & 0xC0) == 0x80)
        --length;
    for (;;) {
        std::memcpy(out + length, "...", 4);
        if (lv_txt_get_width(out, length + 3, font, 0, LV_TEXT_FLAG_NONE) <= available || !length)
            break;
        --length;
        while (length && (static_cast<unsigned char>(out[length]) & 0xC0) == 0x80)
            --length;
    }
}
template <class Stroke> void badge_ink(forearm::BadgeIcon icon, Stroke stroke) {
    using Icon = forearm::BadgeIcon;
    if (icon == Icon::Mod) {
        stroke(4, 12, 12, 3);
        stroke(4, 8, 8, 12);
        stroke(3, 13, 5, 11);
    } else if (icon == Icon::Vip || icon == Icon::Bits) {
        stroke(8, 3, 12, 8);
        stroke(12, 8, 8, 13);
        stroke(8, 13, 3, 8);
        stroke(3, 8, 8, 3);
        if (icon == Icon::Bits)
            stroke(8, 5, 8, 11);
    } else if (icon == Icon::Host) {
        stroke(3, 5, 9, 5);
        stroke(9, 5, 9, 11);
        stroke(9, 11, 3, 11);
        stroke(3, 11, 3, 5);
        stroke(9, 7, 13, 5);
        stroke(13, 5, 13, 11);
        stroke(13, 11, 9, 9);
    } else if (icon == Icon::Prime) {
        stroke(3, 5, 5, 11);
        stroke(5, 11, 11, 11);
        stroke(11, 11, 13, 5);
        stroke(3, 5, 6, 8);
        stroke(6, 8, 8, 4);
        stroke(8, 4, 10, 8);
        stroke(10, 8, 13, 5);
    } else if (icon == Icon::Sub || icon == Icon::Founder) {
        const int points[][2] = {{8, 2},  {10, 6}, {14, 7}, {11, 10}, {12, 14}, {8, 12},
                                 {4, 14}, {5, 10}, {2, 7},  {6, 6},   {8, 2}};
        for (unsigned j = 0; j < 10; ++j)
            stroke(points[j][0], points[j][1], points[j + 1][0], points[j + 1][1]);
        if (icon == Icon::Founder)
            stroke(6, 14, 10, 14);
    } else if (icon == Icon::Turbo) {
        stroke(10, 3, 5, 9);
        stroke(5, 9, 10, 8);
        stroke(10, 8, 6, 13);
    } else if (icon == Icon::Artist) {
        stroke(5, 11, 11, 4);
        stroke(4, 10, 7, 12);
        stroke(3, 13, 5, 12);
    } else if (icon == Icon::More) {
        stroke(4, 8, 12, 8);
        stroke(8, 4, 8, 12);
    } else {
        stroke(8, 3, 11, 6);
        stroke(11, 6, 8, 9);
        stroke(8, 9, 5, 6);
        stroke(5, 6, 8, 3);
        stroke(6, 8, 5, 13);
        stroke(5, 13, 8, 11);
        stroke(8, 11, 11, 13);
        stroke(11, 13, 10, 8);
    }
}
struct BadgeAtlas {
    lv_color_t *pixels = nullptr;
    std::array<lv_img_dsc_t, 11> icons{};
};
std::array<BadgeAtlas, 7> badge_atlases{}; // Edges 12..18; at most 50 KiB PSRAM.
lv_obj_t *badge_canvas = nullptr;
lv_color_t badge_canvas_dummy{};
bool author_style_safe(const Row &row);
void prepare_badge_atlas() {
    const int edge = header_icon_size();
    auto &atlas = badge_atlases[edge - 12];
    if (atlas.pixels || !author_cache_enabled)
        return;
    const unsigned frame_pixels = edge * edge;
    auto *pixels = static_cast<lv_color_t *>(
        heap_caps_malloc(frame_pixels * 11 * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pixels)
        return;
    if (!badge_canvas) {
        badge_canvas = lv_canvas_create(screen);
        if (!badge_canvas) {
            heap_caps_free(pixels);
            return;
        }
        lv_obj_add_flag(badge_canvas, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(badge_canvas, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = color(0xFFFFFF);
    line.width = edge >= 16 ? 2 : 1;
    line.round_start = line.round_end = true;
    for (unsigned i = 0; i < atlas.icons.size(); ++i) {
        auto *buffer = pixels + i * frame_pixels;
        lv_color_fill(buffer, color(kInk), frame_pixels);
        lv_canvas_set_buffer(badge_canvas, buffer, edge, edge, LV_IMG_CF_TRUE_COLOR);
        lv_draw_rect_dsc_t tile;
        lv_draw_rect_dsc_init(&tile);
        tile.bg_color = color(forearm::badge_color(static_cast<forearm::BadgeIcon>(i)));
        tile.radius = 2;
        lv_canvas_draw_rect(badge_canvas, 0, 0, edge, edge, &tile);
        badge_ink(static_cast<forearm::BadgeIcon>(i), [&](int x1, int y1, int x2, int y2) {
            lv_point_t points[] = {{static_cast<lv_coord_t>(x1 * edge / 16), static_cast<lv_coord_t>(y1 * edge / 16)},
                                   {static_cast<lv_coord_t>(x2 * edge / 16), static_cast<lv_coord_t>(y2 * edge / 16)}};
            lv_canvas_draw_line(badge_canvas, points, 2, &line);
        });
        auto &image = atlas.icons[i];
        image.header.cf = LV_IMG_CF_TRUE_COLOR;
        image.header.w = edge;
        image.header.h = edge;
        image.data_size = frame_pixels * sizeof(lv_color_t);
        image.data = reinterpret_cast<const uint8_t *>(buffer);
    }
    lv_canvas_set_buffer(badge_canvas, &badge_canvas_dummy, 1, 1, LV_IMG_CF_TRUE_COLOR);
    atlas.pixels = pixels; // Publish only complete immutable sprites outside DRAW.
}
void badge_draw_event(lv_event_t *event) {
    const auto &row = *static_cast<Row *>(lv_event_get_user_data(event));
    if (!row.badge_icons.count)
        return;
    auto *context = lv_event_get_draw_ctx(event);
    lv_area_t bounds;
    lv_obj_get_coords(row.badges, &bounds);
    const int edge = header_icon_size(), y = bounds.y1 + (lv_area_get_height(&bounds) - edge) / 2;
    const auto &atlas = badge_atlases[edge - 12];
    // Opaque sprites are valid only on the same proven ink background as names.
    const bool cached = author_cache_enabled && atlas.pixels && author_style_safe(row);
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = color(0xFFFFFF);
    line.width = edge >= 16 ? 2 : 1;
    line.round_start = line.round_end = true;
    for (unsigned i = 0; i < row.badge_icons.count; ++i) {
        const auto icon = row.badge_icons.icons[i];
        const int x = bounds.x1 + i * (edge + 3);
        lv_area_t area{static_cast<lv_coord_t>(x), static_cast<lv_coord_t>(y), static_cast<lv_coord_t>(x + edge - 1),
                       static_cast<lv_coord_t>(y + edge - 1)};
        if (cached) {
            lv_draw_img_dsc_t image;
            lv_draw_img_dsc_init(&image);
            lv_draw_img(context, &image, &area, &atlas.icons[static_cast<unsigned>(icon)]);
            continue;
        }
        lv_draw_rect_dsc_t tile;
        lv_draw_rect_dsc_init(&tile);
        tile.bg_color = color(forearm::badge_color(icon));
        tile.radius = 2;
        lv_draw_rect(context, &tile, &area);
        badge_ink(icon, [&](int x1, int y1, int x2, int y2) {
            lv_point_t from{static_cast<lv_coord_t>(x + x1 * edge / 16), static_cast<lv_coord_t>(y + y1 * edge / 16)};
            lv_point_t to{static_cast<lv_coord_t>(x + x2 * edge / 16), static_cast<lv_coord_t>(y + y2 * edge / 16)};
            lv_draw_line(context, &line, &from, &to);
        });
    }
}
const lv_font_t *author_font(const char *name) {
    for (const auto *c = reinterpret_cast<const unsigned char *>(name); *c; ++c)
        if (*c >= 0x80) return &message_font;
    return ascii_author_font;
}

unsigned nearest_scale(unsigned percent) {
    const auto value = std::clamp<unsigned>(percent, kScalePercent.front(), kScalePercent.back());
    unsigned best = 0;
    for (unsigned i = 1; i < kScalePercent.size(); ++i)
        if (std::abs(static_cast<int>(value) - static_cast<int>(kScalePercent[i])) <
            std::abs(static_cast<int>(value) - static_cast<int>(kScalePercent[best]))) best = i;
    return best;
}
int scaled(int value) { return (value * kScalePercent[scale_index] + 50) / 100; }
void configure_scale_fonts() {
    message_font = *forearm_body_font_for_size(kBodySizes[scale_index]);
    if (kScalePercent[scale_index] == 100 && custom_fallback) message_font.fallback = custom_fallback;
    inline_font = message_font;
    inline_font.get_glyph_dsc = emote_glyph;
    inline_font.get_glyph_bitmap = emote_bitmap;
    inline_font.fallback = &message_font;
    constexpr std::array<const lv_font_t *, 9> authors{
        &lv_font_montserrat_16, &lv_font_montserrat_16, &lv_font_montserrat_16,
        &lv_font_montserrat_18, &lv_font_montserrat_20, &lv_font_montserrat_22,
        &lv_font_montserrat_24, &lv_font_montserrat_24, &lv_font_montserrat_24};
    ascii_author_font = authors[scale_index];
    kSide = scaled(12); kAuthorWidth = width - 72 - 2 * kSide;
    row_top = scaled(8); header_gap = 2 * row_top; body_bottom = scaled(12);
    minimum_row_height = scaled(76); line_space = scaled(4);
}

unsigned emote_zoom(unsigned width_px, unsigned height_px) {
    const unsigned target = lv_font_get_line_height(&message_font);
    return std::max<unsigned>(1, std::min(target * 256 / height_px,
                                        target * 4 * 256 / width_px));
}
unsigned emote_zoom(const lv_img_dsc_t *source) { return emote_zoom(source->header.w, source->header.h); }
bool update_emote_metrics(EmoteRow &meta, const Row *leased = nullptr) {
    bool changed = false;
    std::array<unsigned, kAppUiMaxEmotes> widths{}, heights{};
    std::array<bool, kAppUiMaxEmotes> queried{};
    for (unsigned i = 0; i < meta.count; ++i) {
        unsigned advance = lv_font_get_line_height(&message_font) + 1;
        unsigned image_width = 0, image_height = 0;
        auto &span = meta.spans()[i];
        if (leased) {
            if (const auto *source = leased->media ? leased->media->sources[i] : nullptr) {
                image_width = source->header.w; image_height = source->header.h;
            }
        } else {
            const auto key = span.id;
            if (!queried[key]) {
                emote_cache_dimensions(meta.id(i), widths[key], heights[key]);
                queried[key] = true;
            }
            image_width = widths[key]; image_height = heights[key];
        }
        const bool ready = image_width && image_height;
        if (span.ready != ready) layout_dirty = true;
        span.ready = ready;
        if (ready) { span.width = image_width; span.height = image_height; }
        // Keep known intrinsic dimensions across eviction/offscreen release.
        // Otherwise scrolling alone would shrink a wide image's reserved slot.
        image_width = span.width; image_height = span.height;
        if (image_width && image_height) {
            advance = std::max<unsigned>(advance, (image_width * emote_zoom(image_width, image_height) + 255) / 256 + 1);
        }
        changed |= meta.advances()[i] != advance;
        meta.advances()[i] = static_cast<std::uint16_t>(advance);
    }
    return changed;
}

void body_text(const forearm::Message &message, const EmoteRow *emotes, char *out) {
    if (message.deleted) { std::snprintf(out, kBodyBytes, "Message removed"); return; }
    const auto *raw = message.text.c_str();
    const auto length = message.text.view().size();
    std::size_t source = 0, written = 0;
    unsigned occurrence = 0;
    while (source < length && written + 5 < kBodyBytes) {
        if (emotes && occurrence < emotes->count && source == emotes->spans()[occurrence].offset) {
            const auto marker = kEmoteMarker + occurrence;
            out[written++] = static_cast<char>(0xF0 | (marker >> 18));
            out[written++] = static_cast<char>(0x80 | ((marker >> 12) & 63));
            out[written++] = static_cast<char>(0x80 | ((marker >> 6) & 63));
            out[written++] = static_cast<char>(0x80 | (marker & 63));
            source += emotes->spans()[occurrence++].length;
        } else {
            auto next = static_cast<std::uint32_t>(source);
            const auto letter = _lv_txt_encoded_next(raw, &next);
            if (letter >= kEmoteMarker && letter < kEmoteMarker + kAppUiMaxEmotes) out[written++] = '?';
            else { const auto count = next - source; std::memcpy(out + written, raw + source, count); written += count; }
            source = next;
        }
    }
    if (message.text.truncated() && written + 4 < kBodyBytes) { std::memcpy(out + written, "...", 3); written += 3; }
    out[written] = 0;
}

int text_height(const char *text, const lv_font_t *font, int available_width) {
    // We only need height. lv_txt_get_size additionally walks every line again
    // to calculate its width, which is expensive for long fallback-font text.
    const auto length = std::strlen(text);
    std::size_t offset = 0;
    unsigned lines = 0;
    while (offset < length) {
        auto advance = _lv_txt_get_next_line(text + offset, font, 0,
                                             available_width, nullptr, LV_TEXT_FLAG_NONE);
        if (!advance) advance = std::max<unsigned>(1, _lv_txt_encoded_size(text + offset));
        offset += std::min<std::size_t>(advance, length - offset);
        ++lines;
    }
    if (offset && (text[offset - 1] == '\n' || text[offset - 1] == '\r')) ++lines;
    lines = std::max<unsigned>(lines, 1);
    return lines * (lv_font_get_line_height(font) + line_space) - line_space;
}
std::int32_t measure_message(const forearm::Message &message, const EmoteRow *emotes = nullptr,
                             std::uint16_t *author_height = nullptr) {
    ScopedDuration timer{measure_duration};
    InlineMetrics metrics{emotes ? emotes->advances() : nullptr};
    char text[kBodyBytes];
    body_text(message, emotes, text);
    const auto author = lv_font_get_line_height(author_font(plain_author(message)));
    if (author_height) *author_height = static_cast<std::uint16_t>(author);
    return std::max<int>(minimum_row_height, header_gap + author + text_height(text, &inline_font, width - 2 * kSide) + body_bottom);
}

void body_descriptor(const Row &row, lv_draw_label_dsc_t &descriptor) {
    lv_draw_label_dsc_init(&descriptor);
    descriptor.font = &inline_font;
    descriptor.color = color(row.deleted ? kMuted : kText);
    descriptor.line_space = line_space;
    descriptor.bidi_dir = LV_BASE_DIR_AUTO;
}

bool sprite_pinned(std::uint64_t sequence) {
    for (const auto &row : rows)
        if (row.sequence == sequence && row.button &&
            !lv_obj_has_flag(row.button, LV_OBJ_FLAG_HIDDEN)) return true;
    return false;
}

void free_sprite(BodySprite &sprite) {
    if (!sprite.pixels) return;
    // The descriptor is reused by the LRU. Close any LVGL decoder entry before
    // releasing its pixels; display DMA references the composed frame, not this.
    lv_img_cache_invalidate_src(&sprite.image);
    heap_caps_free(sprite.pixels);
    sprite_cache_bytes -= sprite.bytes;
    sprite = {};
}

void clear_sprites() {
    for (auto &sprite : body_sprites) free_sprite(sprite);
    for (auto &row : rows) row.sprite_attempted = false;
}

void invalidate_sprite(std::uint64_t sequence) {
    for (auto &sprite : body_sprites)
        if (sprite.sequence == sequence) free_sprite(sprite);
    for (auto &row : rows)
        if (row.sequence == sequence) row.sprite_attempted = false;
}

BodySprite *find_sprite(const Row &row) {
    for (auto &sprite : body_sprites) {
        if (sprite.pixels && sprite.sequence == row.sequence &&
            sprite.revision == row.revision &&
            sprite.font_generation == font_generation && sprite.deleted == row.deleted &&
            sprite.width == width - 2 * kSide && sprite.height == row.body_height)
            return &sprite;
    }
    return nullptr;
}

bool author_style_safe(const Row &row) {
    ScopedDuration timer{author_style_duration};
    auto *obj = row.author;
    if (!obj || !row.sequence || lv_obj_has_state(row.button, LV_STATE_PRESSED) ||
        lv_label_get_long_mode(obj) != LV_LABEL_LONG_WRAP || lv_label_get_recolor(obj) ||
        lv_obj_get_style_text_opa(obj, LV_PART_MAIN) != LV_OPA_COVER ||
        lv_obj_get_style_text_letter_space(obj, LV_PART_MAIN) ||
        lv_obj_get_style_text_line_space(obj, LV_PART_MAIN) != line_space ||
        lv_obj_get_style_base_dir(obj, LV_PART_MAIN) != LV_BASE_DIR_LTR ||
        lv_obj_get_style_text_decor(obj, LV_PART_MAIN) != LV_TEXT_DECOR_NONE ||
        lv_obj_calculate_style_text_align(obj, LV_PART_MAIN, lv_label_get_text(obj)) != LV_TEXT_ALIGN_LEFT ||
        lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) != LV_OPA_TRANSP ||
        lv_obj_get_style_border_width(obj, LV_PART_MAIN) ||
        lv_obj_get_style_outline_width(obj, LV_PART_MAIN) ||
        lv_obj_get_style_shadow_width(obj, LV_PART_MAIN) ||
        lv_obj_get_style_pad_top(obj, LV_PART_MAIN) || lv_obj_get_style_pad_bottom(obj, LV_PART_MAIN) ||
        lv_obj_get_style_pad_left(obj, LV_PART_MAIN) || lv_obj_get_style_pad_right(obj, LV_PART_MAIN) ||
        lv_obj_get_scroll_x(obj) || lv_obj_get_scroll_y(obj) || lv_draw_mask_get_cnt()) return false;
    const auto *label = reinterpret_cast<const lv_label_t *>(obj);
    if (label->offset.x || label->offset.y || label->expand ||
        lv_label_get_text_selection_start(obj) != LV_DRAW_LABEL_NO_TXT_SEL ||
        lv_label_get_text_selection_end(obj) != LV_DRAW_LABEL_NO_TXT_SEL) return false;
    for (auto *ancestor = obj; ancestor; ancestor = lv_obj_get_parent(ancestor)) {
        if (lv_obj_has_flag(ancestor, LV_OBJ_FLAG_HIDDEN) ||
            _lv_obj_get_layer_type(ancestor) != LV_LAYER_TYPE_NONE ||
            lv_obj_get_style_opa(ancestor, LV_PART_MAIN) != LV_OPA_COVER ||
            lv_obj_get_style_clip_corner(ancestor, LV_PART_MAIN) ||
            lv_obj_get_style_radius(ancestor, LV_PART_MAIN) ||
            lv_obj_get_style_bg_img_src(ancestor, LV_PART_MAIN) ||
            lv_obj_get_style_outline_width(ancestor, LV_PART_MAIN) ||
            lv_obj_get_style_shadow_width(ancestor, LV_PART_MAIN) ||
            lv_obj_get_style_transform_width(ancestor, LV_PART_MAIN) ||
            lv_obj_get_style_transform_height(ancestor, LV_PART_MAIN)) return false;
        const auto border = lv_obj_get_style_border_width(ancestor, LV_PART_MAIN);
        if (border && (ancestor != row.button || border != 1 ||
                       lv_obj_get_style_border_side(ancestor, LV_PART_MAIN) != LV_BORDER_SIDE_BOTTOM)) return false;
        if (lv_obj_get_style_bg_opa(ancestor, LV_PART_MAIN) != LV_OPA_TRANSP &&
            (lv_obj_get_style_bg_opa(ancestor, LV_PART_MAIN) != LV_OPA_COVER ||
             lv_obj_get_style_bg_color_filtered(ancestor, LV_PART_MAIN).full != color(kInk).full ||
             lv_obj_get_style_bg_grad_dir(ancestor, LV_PART_MAIN) != LV_GRAD_DIR_NONE ||
             lv_obj_get_style_bg_img_src(ancestor, LV_PART_MAIN))) return false;
    }
    return true;
}

bool author_image_area(const Row &row, lv_area_t &area, int &gutter) {
    lv_obj_get_coords(row.author, &area);
    gutter = _lv_obj_get_ext_draw_size(row.author);
    if (gutter < 0 || gutter >= row_top || lv_area_get_width(&area) != lv_obj_get_width(row.author) ||
        lv_area_get_height(&area) != row.body_y - header_gap) return false;
    area.x1 -= gutter; area.x2 += gutter;
    area.y1 -= gutter; area.y2 += gutter;
    lv_area_t parent, body;
    lv_obj_get_content_coords(row.button, &parent);
    lv_obj_get_coords(row.body, &body);
    // Native labels permit glyph ink outside their logical box. These gutters
    // match that native extension, but may cover only the row's otherwise blank
    // ink margins: never a sibling body, divider, or another row.
    return _lv_area_is_in(&area, &parent, 0) && area.y2 < body.y1 &&
           area.x2 < width - 72;
}

AuthorSprite *find_author_sprite(const Row &row) {
    const auto *name = lv_label_get_text(row.author);
    const auto *font = lv_obj_get_style_text_font(row.author, LV_PART_MAIN);
    const auto foreground = lv_obj_get_style_text_color_filtered(row.author, LV_PART_MAIN);
    const auto gutter = _lv_obj_get_ext_draw_size(row.author);
    const auto image_width = lv_obj_get_width(row.author) + 2 * gutter;
    for (auto &sprite : author_sprites)
        if (sprite.pixels && sprite.font_generation == font_generation && sprite.font == font &&
            sprite.height == row.body_y - header_gap && sprite.text_color.full == foreground.full &&
            sprite.gutter == gutter && sprite.image.header.w == image_width &&
            !std::strcmp(sprite.name, name)) return &sprite;
    return nullptr;
}

void free_author_sprite(AuthorSprite &sprite) {
    if (!sprite.pixels) return;
    lv_img_cache_invalidate_src(&sprite.image);
    heap_caps_free(sprite.pixels);
    author_cache_bytes -= sprite.bytes;
    sprite = {};
}
void clear_author_sprites() {
    for (auto &sprite : author_sprites) free_author_sprite(sprite);
    for (auto &row : rows) row.author_attempted = false;
}
bool author_sprite_pinned(const AuthorSprite &sprite) {
    for (const auto &row : rows) {
        if (!row.sequence || !row.author || lv_obj_has_flag(row.button, LV_OBJ_FLAG_HIDDEN) ||
            row.top + row_top >= scroll_y + chat_height || row.top + row.body_y - row_top <= scroll_y) continue;
        if (find_author_sprite(row) == &sprite) return true;
    }
    return false;
}
bool evict_author_sprite() {
    AuthorSprite *victim = nullptr;
    for (auto &sprite : author_sprites) {
        if (!sprite.pixels || author_sprite_pinned(sprite)) continue;
        if (!victim || sprite.last_used < victim->last_used) victim = &sprite;
    }
    if (!victim) return false;
    free_author_sprite(*victim);
    ++author_cache_evictions;
    return true;
}

bool opaque_author_area(const Row &row, const lv_area_t &clip, lv_area_t &area) {
    if (!author_cache_enabled || !author_style_safe(row)) return false;
    int gutter;
    if (!author_image_area(row, area, gutter)) return false;
    const auto *sprite = find_author_sprite(row);
    if (!sprite || sprite->image.header.cf != LV_IMG_CF_TRUE_COLOR ||
        sprite->image.data != reinterpret_cast<const std::uint8_t *>(sprite->pixels) ||
        sprite->image.header.w != lv_obj_get_width(row.author) + 2 * gutter ||
        sprite->image.header.h != sprite->height + 2 * gutter ||
        sprite->image.data_size != sprite->bytes ||
        sprite->bytes != (lv_obj_get_width(row.author) + 2 * gutter) * (sprite->height + 2 * gutter) * sizeof(lv_color_t)) return false;
    if (!_lv_area_intersect(&area, &area, &clip)) return false;
    for (auto *obj = row.button; obj; obj = lv_obj_get_parent(obj)) {
        lv_area_t bounds;
        lv_obj_get_coords(obj, &bounds);
        if (!_lv_area_intersect(&area, &area, &bounds)) return false;
    }
    return true;
}

// All cache mutation happens on this UI owner before/after LVGL rendering.
// These checks borrow stable RGB565 storage without allocating, evicting or
// changing objects. Reject any layering/masking/opacity we cannot prove opaque.
bool opaque_body_area(const Row &row, const lv_area_t &clip, lv_area_t &area) {
    ScopedDuration timer{opaque_body_duration};
    if (!row.body_text || !row.sequence || !row.body || !row.button) return false;
    const auto *sprite = find_sprite(row);
    if (!sprite || sprite->image.header.cf != LV_IMG_CF_TRUE_COLOR ||
        sprite->image.header.w != sprite->width || sprite->image.header.h != sprite->height ||
        sprite->image.data != reinterpret_cast<const std::uint8_t *>(sprite->pixels) ||
        sprite->image.data_size != sprite->bytes ||
        sprite->bytes != static_cast<std::size_t>(sprite->width) * sprite->height * sizeof(lv_color_t)) return false;
    lv_obj_get_coords(row.body, &area);
    if (sprite->width != lv_area_get_width(&area) || sprite->height != lv_area_get_height(&area)) return false;
    if (!_lv_area_intersect(&area, &area, &clip)) return false;
    // Intersect every ancestor's actual child clip, conservatively including
    // overflow-visible parents too. Underestimating coverage only fills extra.
    for (auto *obj = row.body; obj; obj = lv_obj_get_parent(obj)) {
        if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) || _lv_obj_get_layer_type(obj) != LV_LAYER_TYPE_NONE ||
            lv_obj_get_style_opa(obj, LV_PART_MAIN) != LV_OPA_COVER ||
            lv_obj_get_style_clip_corner(obj, LV_PART_MAIN) ||
            lv_obj_get_style_radius(obj, LV_PART_MAIN) ||
            lv_obj_get_style_transform_width(obj, LV_PART_MAIN) ||
            lv_obj_get_style_transform_height(obj, LV_PART_MAIN)) return false;
        lv_area_t bounds;
        lv_obj_get_coords(obj, &bounds);
        if (!_lv_area_intersect(&area, &area, &bounds)) return false;
    }
    return true;
}

void backdrop_draw_event(lv_event_t *event) {
    ScopedDuration timer{backdrop_draw_duration};
    if (!backdrop_culling_enabled || lv_event_get_target(event) != screen) return;
    auto *part = static_cast<lv_obj_draw_part_dsc_t *>(lv_event_get_param(event));
    if (!part || part->part != LV_PART_MAIN || part->class_p != &lv_obj_class ||
        part->type != LV_OBJ_DRAW_PART_RECTANGLE || !part->rect_dsc || !part->draw_area) return;
    auto *descriptor = part->rect_dsc;
    // Manipulate only this invocation's background descriptor, not object
    // styles or COVER_CHECK. The ordinary full rectangle is the fallback.
    if (!sprite_cache_enabled || overlay || descriptor->bg_opa != LV_OPA_COVER ||
        descriptor->radius || descriptor->bg_grad.dir != LV_GRAD_DIR_NONE || descriptor->bg_img_src ||
        descriptor->border_width || descriptor->outline_width || descriptor->shadow_width ||
        descriptor->blend_mode != LV_BLEND_MODE_NORMAL || lv_draw_mask_get_cnt()) {
        ++backdrop_fallback_draws;
        return;
    }
    lv_area_t clip;
    if (!_lv_area_intersect(&clip, part->draw_area, part->draw_ctx->clip_area)) return;
    std::array<lv_area_t, 2 * kVisibleRows> covered{};
    std::size_t count = 0;
    for (const auto &row : rows) {
        lv_area_t area;
        if (opaque_body_area(row, clip, area)) covered[count++] = area;
        if (opaque_author_area(row, clip, area)) covered[count++] = area;
    }
    if (!count) { ++backdrop_fallback_draws; return; }
    std::sort(covered.begin(), covered.begin() + count, [](const lv_area_t &a, const lv_area_t &b) {
        return a.y1 < b.y1;
    });
    // Native message bodies are disjoint vertical bands. Unrecognized overlap
    // falls back intact instead of assuming an unsafe coverage union.
    for (std::size_t i = 1; i < count; ++i)
        if (covered[i].y1 <= covered[i - 1].y2) { ++backdrop_fallback_draws; return; }

    auto fill = [&](lv_coord_t x1, lv_coord_t y1, lv_coord_t x2, lv_coord_t y2) {
        if (x1 > x2 || y1 > y2) return;
        const lv_area_t area{x1, y1, x2, y2};
        lv_draw_rect(part->draw_ctx, descriptor, &area);
    };
    lv_coord_t next_y = clip.y1;
    for (std::size_t i = 0; i < count; ++i) {
        const auto &area = covered[i];
        fill(clip.x1, next_y, clip.x2, area.y1 - 1);
        fill(clip.x1, area.y1, area.x1 - 1, area.y2);
        fill(area.x2 + 1, area.y1, clip.x2, area.y2);
        next_y = area.y2 + 1;
        backdrop_pixels_skipped += static_cast<std::uint64_t>(lv_area_get_width(&area)) * lv_area_get_height(&area);
    }
    fill(clip.x1, next_y, clip.x2, clip.y2);
    descriptor->bg_opa = LV_OPA_TRANSP;
    ++backdrop_culled_draws;
}

bool evict_sprite() {
    BodySprite *victim = nullptr;
    for (auto &sprite : body_sprites) {
        if (!sprite.pixels || sprite_pinned(sprite.sequence)) continue;
        if (!victim || sprite.last_used < victim->last_used) victim = &sprite;
    }
    if (!victim) return false;
    free_sprite(*victim);
    ++sprite_cache_evictions;
    return true;
}

void prepare_sprite(Row &row) {
    if (!sprite_cache_enabled || !row.body_text || !row.sequence || row.body_height <= 0) return;
    if (find_sprite(row) || row.sprite_attempted) return;
    row.sprite_attempted = true;
    const int body_width = width - 2 * kSide;
    const auto bytes = static_cast<std::size_t>(body_width) * row.body_height * sizeof(lv_color_t);
    if (body_width <= 0 || row.body_height > 2047 || bytes > kSpriteMaximumEntry) {
        ++sprite_cache_rejected;
        return; // Oversized records retain the existing clipped text renderer.
    }
    while (sprite_cache_bytes + bytes > kSpriteBudget)
        if (!evict_sprite()) { ++sprite_cache_rejected; return; }
    BodySprite *slot = nullptr;
    for (auto &sprite : body_sprites) if (!sprite.pixels) { slot = &sprite; break; }
    if (!slot && evict_sprite())
        for (auto &sprite : body_sprites) if (!sprite.pixels) { slot = &sprite; break; }
    if (!slot) { ++sprite_cache_rejected; return; }
    auto *pixels = static_cast<lv_color_t *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pixels) { ++sprite_cache_rejected; return; }
    if (!sprite_canvas) {
        sprite_canvas = lv_canvas_create(screen);
        if (!sprite_canvas) { heap_caps_free(pixels); ++sprite_cache_rejected; return; }
        lv_obj_add_flag(sprite_canvas, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(sprite_canvas, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }
    const auto started = esp_timer_get_time();
    lv_color_fill(pixels, color(kInk), bytes / sizeof(lv_color_t));
    lv_canvas_set_buffer(sprite_canvas, pixels, body_width, row.body_height, LV_IMG_CF_TRUE_COLOR);
    lv_draw_label_dsc_t descriptor;
    body_descriptor(row, descriptor);
    InlineMetrics metrics{row.media ? row.media->advances.data() : nullptr};
    // Rasterize outside the main DRAW callback. This can cost one cold frame;
    // subsequent frames copy opaque RGB565 instead of mixing each glyph pixel.
    lv_canvas_draw_text(sprite_canvas, 0, 0, body_width, &descriptor, row.body_text);
    lv_canvas_set_buffer(sprite_canvas, &sprite_canvas_dummy, 1, 1, LV_IMG_CF_TRUE_COLOR);
    const auto elapsed = static_cast<std::uint32_t>(esp_timer_get_time() - started);
    sprite_cache_build_total_us += elapsed;
    sprite_cache_build_max_us = std::max(sprite_cache_build_max_us, elapsed);
    ++sprite_cache_builds;
    slot->sequence = row.sequence;
    slot->last_used = ++sprite_clock;
    slot->font_generation = font_generation;
    slot->deleted = row.deleted;
    slot->revision = row.revision;
    slot->width = body_width;
    slot->height = row.body_height;
    slot->bytes = bytes;
    slot->pixels = pixels;
    slot->image.header.always_zero = 0;
    slot->image.header.cf = LV_IMG_CF_TRUE_COLOR;
    slot->image.header.w = body_width;
    slot->image.header.h = row.body_height;
    slot->image.data_size = bytes;
    slot->image.data = reinterpret_cast<const std::uint8_t *>(pixels);
    sprite_cache_bytes += bytes;
}

void prepare_author_sprite(Row &row) {
    if (!author_cache_enabled || !author_style_safe(row)) return;
    lv_area_t area;
    int gutter;
    if (!author_image_area(row, area, gutter)) return;
    if (auto *sprite = find_author_sprite(row)) { sprite->last_used = ++author_cache_clock; return; }
    if (row.author_attempted) return;
    row.author_attempted = true;
    const int author_height = row.body_y - header_gap;
    const int image_width = lv_obj_get_width(row.author) + 2 * gutter;
    const int image_height = author_height + 2 * gutter;
    const auto bytes = static_cast<std::size_t>(image_width) * image_height * sizeof(lv_color_t);
    const auto *name = lv_label_get_text(row.author);
    if (author_height <= 0 || bytes > kAuthorMaximumEntry || std::strlen(name) > 100) {
        ++author_cache_rejected; return;
    }
    while (author_cache_bytes + bytes > kAuthorBudget)
        if (!evict_author_sprite()) { ++author_cache_rejected; return; }
    AuthorSprite *slot = nullptr;
    for (auto &sprite : author_sprites) if (!sprite.pixels) { slot = &sprite; break; }
    if (!slot && evict_author_sprite())
        for (auto &sprite : author_sprites) if (!sprite.pixels) { slot = &sprite; break; }
    if (!slot) { ++author_cache_rejected; return; }
    auto *pixels = static_cast<lv_color_t *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pixels) { ++author_cache_rejected; return; }
    if (!sprite_canvas) {
        sprite_canvas = lv_canvas_create(screen);
        if (!sprite_canvas) { heap_caps_free(pixels); ++author_cache_rejected; return; }
        lv_obj_add_flag(sprite_canvas, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(sprite_canvas, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }
    const auto started = esp_timer_get_time();
    lv_color_fill(pixels, color(kInk), bytes / sizeof(lv_color_t));
    lv_canvas_set_buffer(sprite_canvas, pixels, image_width, image_height, LV_IMG_CF_TRUE_COLOR);
    lv_draw_label_dsc_t descriptor;
    lv_draw_label_dsc_init(&descriptor);
    lv_obj_init_draw_label_dsc(row.author, LV_PART_MAIN, &descriptor);
    lv_bidi_calculate_align(&descriptor.align, &descriptor.bidi_dir, name);
    lv_canvas_draw_text(sprite_canvas, gutter, gutter, lv_obj_get_width(row.author), &descriptor, name);
    lv_canvas_set_buffer(sprite_canvas, &sprite_canvas_dummy, 1, 1, LV_IMG_CF_TRUE_COLOR);
    const auto elapsed = static_cast<std::uint32_t>(esp_timer_get_time() - started);
    author_cache_build_total_us += elapsed;
    author_cache_build_max_us = std::max(author_cache_build_max_us, elapsed);
    ++author_cache_builds;
    std::snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->font = descriptor.font;
    slot->font_generation = font_generation;
    slot->last_used = ++author_cache_clock;
    slot->height = author_height;
    slot->gutter = gutter;
    slot->text_color = descriptor.color;
    slot->pixels = pixels;
    slot->bytes = bytes;
    slot->image.header.always_zero = 0;
    slot->image.header.cf = LV_IMG_CF_TRUE_COLOR;
    slot->image.header.w = image_width;
    slot->image.header.h = image_height;
    slot->image.data_size = bytes;
    slot->image.data = reinterpret_cast<const std::uint8_t *>(pixels);
    author_cache_bytes += bytes;
    row.author_attempted = false;
}

void author_draw_event(lv_event_t *event) {
    ScopedDuration timer{author_draw_duration};
    if (!author_cache_enabled) return;
    auto &row = *static_cast<Row *>(lv_event_get_user_data(event));
    auto *sprite = find_author_sprite(row);
    lv_area_t area;
    int gutter;
    if (!sprite || !author_style_safe(row) || !author_image_area(row, area, gutter)) {
        ++author_cache_misses;
        return; // Continue into LVGL's original label event, completely intact.
    }
    lv_draw_img_dsc_t descriptor;
    lv_draw_img_dsc_init(&descriptor);
    {
        ScopedDuration blit_timer{author_blit_duration};
        lv_draw_img(lv_event_get_draw_ctx(event), &descriptor, &area, &sprite->image);
    }
    ++author_cache_hits;
    lv_event_stop_processing(event);
}

void prepare_visible_sprites() {
    if (overlay) return;
    for (auto &row : rows) {
        if (!row.sequence || lv_obj_has_flag(row.button, LV_OBJ_FLAG_HIDDEN)) continue;
        const auto body_top = row.top + row.body_y;
        if (body_top < scroll_y + chat_height && body_top + row.body_height > scroll_y) prepare_sprite(row);
        if (row.top + row_top < scroll_y + chat_height && row.top + row.body_y - row_top > scroll_y)
            prepare_author_sprite(row);
    }
}

void body_draw_event(lv_event_t *event) {
    auto *row = static_cast<Row *>(lv_event_get_user_data(event));
    if (!row->body_text) return;
    lv_draw_label_dsc_t descriptor;
    body_descriptor(*row, descriptor);
    InlineMetrics metrics{row->media ? row->media->advances.data() : nullptr};
    lv_area_t area;
    lv_obj_get_coords(lv_event_get_target(event), &area);
    const auto started = esp_timer_get_time();
    BodySprite *sprite = sprite_cache_enabled ? find_sprite(*row) : nullptr;
    if (sprite) {
        sprite->last_used = ++sprite_clock;
        ++sprite_cache_hits;
        lv_draw_img_dsc_t image_descriptor;
        lv_draw_img_dsc_init(&image_descriptor);
        lv_draw_img(lv_event_get_draw_ctx(event), &image_descriptor, &area, &sprite->image);
    } else {
        if (sprite_cache_enabled) ++sprite_cache_misses;
        lv_draw_label(lv_event_get_draw_ctx(event), &descriptor, &area,
                      row->body_text, &row->text_hint);
    }
    if (row->media) for (unsigned i = kImageObjects; i < row->media->count; ++i) {
        const auto *frame = row->media->visible[i] ? row->media->frames[i] : nullptr;
        if (!frame) continue;
        lv_draw_img_dsc_t image_descriptor; lv_draw_img_dsc_init(&image_descriptor);
        image_descriptor.zoom = emote_zoom(frame);
        const int image_height = (frame->header.h * image_descriptor.zoom + 255) / 256;
        const auto position = row->media->positions[i];
        lv_area_t image_area;
        image_area.x1 = area.x1 + position.x;
        image_area.y1 = area.y1 + position.y + std::max<int>(0, (lv_font_get_line_height(&inline_font) - image_height) / 2);
        image_area.x2 = image_area.x1 + frame->header.w - 1;
        image_area.y2 = image_area.y1 + frame->header.h - 1;
        lv_draw_img(lv_event_get_draw_ctx(event), &image_descriptor, &image_area, frame);
    }
    const auto elapsed = static_cast<std::uint32_t>(esp_timer_get_time() - started);
    text_draw_total_us += elapsed;
    ++text_draw_calls;
    text_draw_max_us = std::max(text_draw_max_us, elapsed);
}

lv_color_t detached_pixel{};
const lv_img_dsc_t detached_image = [] {
    lv_img_dsc_t image{};
    image.header.cf = LV_IMG_CF_TRUE_COLOR; image.header.w = image.header.h = 1;
    image.data_size = sizeof(detached_pixel);
    image.data = reinterpret_cast<const std::uint8_t *>(&detached_pixel);
    return image;
}();
void release_row_image(Row &row, unsigned index) {
    const auto *previous = row.media ? row.media->sources[index] : nullptr;
    if (index < row.images.size() && row.images[index]) {
        lv_obj_add_flag(row.images[index], LV_OBJ_FLAG_HIDDEN);
        if (lv_img_get_src(row.images[index]) != &detached_image)
            lv_img_set_src(row.images[index], &detached_image);
    }
    if (row.media) { row.media->sources[index] = nullptr; row.media->frames[index] = nullptr; }
    if (previous) emote_cache_release(previous);
}
void release_row_images(Row &row) {
    if (!row.media || !row.media->count) return;
    for (unsigned i = 0; i < row.media->count; ++i) release_row_image(row, i);
    std::fill_n(row.media->visible.begin(), row.media->count, false);
    row.media->count = 0; row.media->font_generation = 0;
}

void inline_positions(const char *text, RowMedia &media, unsigned count) {
    InlineMetrics metrics{media.advances.data()};
    const auto length = std::strlen(text);
    std::size_t line = 0;
    int y = 0;
    const int line_height = lv_font_get_line_height(&inline_font);
    media.positioned.fill(false);
    while (line < length) {
        auto bytes = _lv_txt_get_next_line(text + line, &inline_font, 0,
                                           width - 2 * kSide, nullptr, LV_TEXT_FLAG_NONE);
        if (!bytes) bytes = std::max<unsigned>(1, _lv_txt_encoded_size(text + line));
        const auto end = std::min<std::size_t>(length, line + bytes);
        auto cursor = static_cast<std::uint32_t>(line);
        int x = 0;
        while (cursor < end) {
            const auto letter = _lv_txt_encoded_next(text, &cursor);
            auto peek = cursor;
            const auto next = cursor < end ? _lv_txt_encoded_next(text, &peek) : 0;
            if (letter >= kEmoteMarker && letter < kEmoteMarker + count) {
                const auto index = letter - kEmoteMarker;
                media.positions[index] = {static_cast<lv_coord_t>(x), static_cast<lv_coord_t>(y)};
                media.positioned[index] = true;
            }
            x += lv_font_get_glyph_width(&inline_font, letter, next);
        }
        line = end; y += line_height + line_space;
    }
}
void sync_row_images(Row &row, const Layout &item, const forearm::Message &message, int top) {
    const auto *meta = message.deleted ? nullptr : item.emotes;
    if (!meta) { release_row_images(row); return; }
    if (!row.media) {
        auto *memory = heap_caps_malloc(sizeof(RowMedia), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!memory) return;
        row.media = new (memory) RowMedia();
    }
    auto &media = *row.media;
    const bool rebind = media.sequence != item.sequence || media.revision != item.revision;
    if (rebind || media.font_generation != font_generation) {
        media.advances.fill(0);
        std::copy_n(meta->advances(), meta->count, media.advances.begin());
        char text[kBodyBytes]; body_text(message, meta, text);
        inline_positions(text, media, meta->count);
        media.font_generation = font_generation;
    }
    std::array<bool, kAppUiMaxEmotes> visible{};
    const int body_y = header_gap + item.author_height;
    const int line_height = lv_font_get_line_height(&inline_font);
    for (unsigned i = 0; i < meta->count; ++i)
        visible[i] = media.positioned[i] && top + body_y + media.positions[i].y < scroll_y + chat_height &&
                     top + body_y + media.positions[i].y + line_height > scroll_y;
    for (unsigned i = 0; i < std::max<unsigned>(meta->count, media.count); ++i) {
        const auto *id = i < meta->count && visible[i] ? meta->id(i) : nullptr;
        if (!id) { release_row_image(row, i); continue; }
        if (media.sources[i] && (!rebind || emote_cache_matches(id, media.sources[i]))) continue;
        if (media.sources[i]) release_row_image(row, i);
        if (rebind || !media.visible[i] || media.acquire_generation[i] != media_availability_epoch) {
            media.sources[i] = emote_cache_acquire(id);
            media.acquire_generation[i] = media_availability_epoch;
        }
    }
    media.visible = visible; media.count = meta->count;
    media.sequence = item.sequence; media.revision = item.revision;
}

void render_emotes(Row &row, const Layout *item) {
    const auto *meta = item ? item->emotes : nullptr;
    if (!row.media || !meta) { release_row_images(row); return; }
    auto &media = *row.media;
    for (unsigned i = 0; i < media.count; ++i) {
        const auto *lease = media.visible[i] ? media.sources[i] : nullptr;
        const lv_img_dsc_t *frame = nullptr;
        if (lease) {
            for (unsigned previous = 0; previous < i; ++previous)
                if (media.sources[previous] == lease) { frame = media.frames[previous]; break; }
            if (!frame) frame = emote_cache_frame(lease, static_cast<uint32_t>(now_ms()));
        }
        const bool changed = media.frames[i] != frame;
        media.frames[i] = frame;
        if (i >= row.images.size()) {
            if (changed) lv_obj_invalidate(row.body);
            continue;
        }
        if (!frame) { if (row.images[i]) lv_obj_add_flag(row.images[i], LV_OBJ_FLAG_HIDDEN); continue; }
        if (!row.images[i]) {
            row.images[i] = lv_img_create(row.button);
            lv_obj_clear_flag(row.images[i], LV_OBJ_FLAG_CLICKABLE);
        }
        if (lv_img_get_src(row.images[i]) != frame) lv_img_set_src(row.images[i], frame);
        lv_img_set_pivot(row.images[i], 0, 0);
        const auto zoom = emote_zoom(frame);
        if (lv_img_get_zoom(row.images[i]) != zoom) lv_img_set_zoom(row.images[i], zoom);
        const int image_height = (frame->header.h * zoom + 255) / 256;
        lv_obj_set_pos(row.images[i], kSide + media.positions[i].x,
            row.body_y + media.positions[i].y + std::max<int>(0, (lv_font_get_line_height(&inline_font) - image_height) / 2));
        lv_obj_clear_flag(row.images[i], LV_OBJ_FLAG_HIDDEN);
    }
}

void refresh_visible_emotes() {
    std::int32_t old_top = 0;
    const auto anchor = first_visible(&old_top);
    const auto offset = scroll_y - old_top;
    bool changed = false;
    for (std::size_t i = 0; i < layout_count; ++i) {
        auto &item = layout[i];
        if (!item.emotes) continue;
        // Readiness outside the virtual viewport is settled when that record
        // is bound. Do not perform512×8 cache lookups on every asset completion.
        bool near_view = false;
        for (const auto &row : rows) if (row.sequence == item.sequence) { near_view = true; break; }
        if (!near_view) continue;
        if (!update_emote_metrics(*item.emotes)) continue;
        const auto *message = store->at(i);
        if (!message) continue;
        const auto old_height = item.height;
        item.height = measure_message(*message, item.emotes, &item.author_height);
        total_height += item.height - old_height;
        ++item.revision;
        invalidate_sprite(item.sequence);
        changed = true;
    }
    if (changed) {
        if (store->paused() && layout_count) {
            std::int32_t top = 0;
            for (std::size_t i = 0; i < anchor; ++i) top += layout[i].height;
            scroll_y = top + std::min<std::int32_t>(offset, layout[anchor].height - 1);
        }
        layout_dirty = true;
    }
}

void release_deleted_emotes() {
    std::int32_t anchor_top = 0;
    const auto anchor = first_visible(&anchor_top);
    const auto anchor_offset = scroll_y - anchor_top;
    bool resized = false;
    for (std::size_t i = 0; i < layout_count; ++i) {
        const auto *message = store->at(i);
        if (!message || !message->deleted || layout[i].tombstone) continue;
        auto &item = layout[i];
        item.tombstone = true;
        invalidate_sprite(message->sequence);
        if (item.emotes) {
            for (auto &row : rows) if (row.sequence == message->sequence) release_row_images(row);
            heap_caps_free(item.emotes);
            item.emotes = nullptr;
            --emote_rows;
        }
        const auto old_height = item.height;
        item.height = measure_message(*message, nullptr, &item.author_height);
        total_height += item.height - old_height;
        resized |= item.height != old_height;
        ++item.revision;
    }
    if (resized && store->paused() && layout_count) {
        std::int32_t top = 0;
        for (std::size_t i = 0; i < anchor; ++i) top += layout[i].height;
        scroll_y = top + std::min<std::int32_t>(anchor_offset, layout[anchor].height - 1);
    }
}

std::size_t layout_index(std::uint64_t sequence) {
    std::size_t low = 0, high = layout_count;
    while (low < high) {
        const auto middle = low + (high - low) / 2;
        if (layout[middle].sequence < sequence) low = middle + 1;
        else high = middle;
    }
    return low;
}
void refresh_one_catalog_message() {
    if (!catalog_scan_active || !layout_count || fixture_mode || demo) return;
    std::size_t index = layout_count;
    // A newly available channel catalog should fix what is being read first.
    for (const auto &row : rows) {
        if (!row.sequence || row.top >= scroll_y + chat_height || row.top + row.height <= scroll_y) continue;
        const auto candidate = layout_index(row.sequence);
        if (candidate < layout_count && layout[candidate].catalog_generation != last_catalog_generation) {
            index = candidate; break;
        }
    }
    if (index == layout_count) {
        index = layout_index(catalog_scan_sequence);
        while (index < layout_count && layout[index].catalog_generation == last_catalog_generation) ++index;
        if (index == layout_count) { catalog_scan_active = false; return; }
        catalog_scan_sequence = layout[index].sequence + 1;
    }
    auto &item = layout[index];
    item.catalog_generation = last_catalog_generation;
    // Never reinterpret text the reader has already seen. Known image slots
    // still acquire/animate when ready; new/unseen rows can use late catalogs.
    if (item.presented) return;
    const auto *message = store->at(index);
    if (!message || message->deleted) return;
    struct CatalogScratch {
        std::array<forearm::MediaOccurrence, kAppUiMaxEmotes> occurrences{};
        std::array<AppUiEmote, kAppUiMaxEmotes> input{};
    };
    static CatalogScratch *scratch = nullptr;
    if (!scratch) {
        auto *memory = heap_caps_malloc(sizeof(CatalogScratch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!memory) return;
        scratch = new (memory) CatalogScratch();
    }
    auto &occurrences = scratch->occurrences;
    unsigned count = 0;
    // Only native Twitch occurrences survive a new catalog interpretation.
    // Their exact transport spans retain priority over third-party aliases.
    if (item.emotes) for (unsigned i = 0; i < item.emotes->count; ++i) {
        const auto *id = item.emotes->id(i);
        if (!std::strncmp(id, "7tv:", 4) || !std::strncmp(id, "emoji:", 6)) continue;
        const auto length = item.emotes->spans()[i].length, offset = item.emotes->spans()[i].offset;
        if (length > 64) return; // Keep unusual diagnostic/native metadata intact.
        auto &value = occurrences[count++]; value = {};
        std::strcpy(value.id, id);
        std::memcpy(value.text, message->text.c_str() + offset, length);
        value.byte_offset = offset; value.byte_length = length; value.position_valid = true;
    }
    count = std::min<unsigned>(occurrences.size(), emote_cache_collect(
        message->channel_id.c_str(), message->text.c_str(), occurrences.data(), count, occurrences.size()));
    bool same = count == (item.emotes ? item.emotes->count : 0);
    for (unsigned i = 0; same && i < count; ++i)
        same = item.emotes->spans()[i].offset == occurrences[i].byte_offset &&
               item.emotes->spans()[i].length == occurrences[i].byte_length && !std::strcmp(item.emotes->id(i), occurrences[i].id);
    if (same) return;
    auto &input = scratch->input;
    for (unsigned i = 0; i < count; ++i)
        input[i] = {occurrences[i].id, occurrences[i].text, occurrences[i].byte_offset,
                    occurrences[i].byte_length, occurrences[i].position_valid};
    app_ui_set_message_emotes(message->channel_id.c_str(), message->message_id.c_str(), input.data(), count);
}
struct MediaDemand {
    char id[129]{};
    std::uint32_t hash = 0;
    std::uint64_t requested_at = 0, seen_at = 0;
};
void request_visible_media(bool immediate = false) {
    const auto now = now_ms();
    if (!immediate && now < next_media_request_ms) return;
    next_media_request_ms = now + 1000;
    if (!emote_cache_init()) return;
    constexpr unsigned capacity = 128, per_turn = 8;
    static MediaDemand *demand = nullptr;
    if (!demand) {
        auto *memory = heap_caps_malloc(sizeof(MediaDemand) * capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!memory) return;
        demand = static_cast<MediaDemand *>(memory);
        for (unsigned i = 0; i < capacity; ++i) new (demand + i) MediaDemand();
    }
    unsigned requested = 0;
    for (const auto &row : rows) {
        if (!row.media || !row.sequence) continue;
        const auto index = layout_index(row.sequence);
        if (index >= layout_count || layout[index].sequence != row.sequence || !layout[index].emotes) continue;
        const auto &meta = *layout[index].emotes;
        std::array<bool, kAppUiMaxEmotes> seen{};
        for (unsigned i = 0; i < meta.count; ++i) {
            if (!row.media->visible[i] || seen[meta.spans()[i].id]) continue;
            seen[meta.spans()[i].id] = true;
            const auto *id = meta.id(i);
            std::uint32_t hash = 2166136261u;
            for (const auto *letter = id; *letter; ++letter) hash = (hash ^ static_cast<unsigned char>(*letter)) * 16777619u;
            MediaDemand *entry = nullptr, *oldest = demand;
            for (unsigned j = 0; j < capacity; ++j) {
                if (demand[j].hash == hash && !std::strcmp(demand[j].id, id)) { entry = demand + j; break; }
                if (!demand[j].hash || demand[j].seen_at < oldest->seen_at) oldest = demand + j;
            }
            if (!entry) { entry = oldest; *entry = {}; entry->hash = hash; std::strcpy(entry->id, id); }
            entry->seen_at = now;
            if (entry->requested_at && now - entry->requested_at < 1000) continue;
            if (requested == per_turn) { next_media_request_ms = now + 20; continue; }
            emote_cache_request(id); entry->requested_at = now ? now : 1; ++requested;
        }
    }
}

void render_rows() {
    if (!store || !content) return;
    ScopedDuration timer{render_duration};
    if (empty_hint) {
        if (layout_count) lv_obj_add_flag(empty_hint, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(empty_hint, LV_OBJ_FLAG_HIDDEN);
    }
    std::int32_t anchor_top = 0;
    const auto anchor = first_visible(&anchor_top);
    const auto anchor_offset = scroll_y - anchor_top;
    std::array<std::size_t, kVisibleRows> wanted{};
    std::array<std::int32_t, kVisibleRows> positions{};
    std::array<Row *, kVisibleRows> assigned{};
    std::array<bool, kVisibleRows> used{};
    std::size_t wanted_count = 0;
    media_replan_pending = false;
    // Bind leases before constructing zero-ink markers. If a worker eviction
    // wins the dimensions/acquire race, restore literal text and settle the new
    // heights before any DRAW. Once acquired, these visible assets cannot move.
    for (unsigned pass = 0; pass < kVisibleRows; ++pass) {
        std::int32_t top = 0;
        std::size_t first = first_visible(&top);
        if (first > 0) { --first; top -= layout[first].height; }
        wanted_count = 0; assigned.fill(nullptr); used.fill(false);
        for (std::size_t i = first; i < layout_count && wanted_count < rows.size(); ++i) {
            if (top > scroll_y + chat_height + 96) break;
            wanted[wanted_count] = i; positions[wanted_count++] = top;
            top += layout[i].height;
        }
        for (std::size_t i = 0; i < wanted_count; ++i)
            for (std::size_t j = 0; j < rows.size(); ++j)
                if (!used[j] && rows[j].sequence == layout[wanted[i]].sequence) {
                    assigned[i] = &rows[j]; used[j] = true; break;
                }
        for (std::size_t i = 0; i < wanted_count; ++i) {
            if (assigned[i]) continue;
            for (std::size_t j = 0; j < rows.size(); ++j)
                if (!used[j]) { assigned[i] = &rows[j]; used[j] = true; break; }
        }
        for (std::size_t i = 0; i < rows.size(); ++i)
            if (!used[i]) release_row_images(rows[i]);
        bool changed = false;
        for (std::size_t i = 0; i < wanted_count; ++i) {
            auto &row = *assigned[i]; auto &item = layout[wanted[i]];
            const auto *message = store->at(wanted[i]);
            if (!message) continue;
            if (row.sequence != message->sequence) {
                row.sequence = message->sequence; row.font_generation = 0;
            }
            sync_row_images(row, item, *message, positions[i]);
            if (item.emotes && !message->deleted && update_emote_metrics(*item.emotes, &row)) {
                const auto old_height = item.height;
                item.height = measure_message(*message, item.emotes, &item.author_height);
                total_height += item.height - old_height;
                ++item.revision; invalidate_sprite(item.sequence); changed = true;
            }
        }
        if (!changed) break;
        if (store->paused() && layout_count) {
            std::int32_t next_top = 0;
            for (std::size_t i = 0; i < anchor; ++i) next_top += layout[i].height;
            scroll_y = next_top + std::min<std::int32_t>(anchor_offset, layout[anchor].height - 1);
        } else scroll_y = max_scroll();
        layout_dirty = true;
        if (pass + 1 == kVisibleRows) media_replan_pending = true;
    }
    // The last bounded pass can also have changed heights; refresh coordinates
    // from the settled records even when a further visibility pass is pending.
    std::int32_t settled_top = 0;
    std::size_t settled_index = 0;
    for (std::size_t i = 0; i < wanted_count; ++i) {
        while (settled_index < wanted[i]) settled_top += layout[settled_index++].height;
        positions[i] = settled_top;
    }
    const auto content_height = std::max<int>(chat_height, total_height);
    if (lv_obj_get_height(content) != content_height) lv_obj_set_height(content, content_height);
    for (std::size_t i = 0; i < wanted_count; ++i) {
        auto &row = *assigned[i];
        const auto &item = layout[wanted[i]];
        const auto *message = store->at(wanted[i]);
        if (!message) continue;
        if (positions[i] < scroll_y + chat_height && positions[i] + item.height > scroll_y)
            layout[wanted[i]].presented = true;
        if (lv_obj_has_flag(row.button, LV_OBJ_FLAG_HIDDEN))
            lv_obj_clear_flag(row.button, LV_OBJ_FLAG_HIDDEN);
        if (row.top != positions[i]) {
            lv_obj_set_pos(row.button, 0, positions[i]); row.top = positions[i];
        }
        if (row.height != item.height) {
            lv_obj_set_height(row.button, item.height); row.height = item.height;
            row.sprite_attempted = false;
            row.author_attempted = false;
        }
        const auto body_y = header_gap + item.author_height;
        if (row.body_y != body_y) {
            lv_obj_set_y(row.body, body_y); row.body_y = body_y;
            row.sprite_attempted = false;
        }
        lv_obj_set_height(row.author, item.author_height);
        const auto body_height = std::max<int>(lv_font_get_line_height(&inline_font), item.height - body_y - body_bottom);
        if (row.body_height != body_height) {
            lv_obj_set_height(row.body, body_height); row.body_height = body_height;
            row.sprite_attempted = false;
        }
        if (row.sequence != message->sequence || row.deleted != message->deleted ||
            row.font_generation != font_generation || row.revision != item.revision) {
            row.sequence = message->sequence;
            row.sprite_attempted = false;
            row.font_generation = font_generation;
            row.revision = item.revision;
            row.author_attempted = false;
            const auto* full_name = plain_author(*message);
            const auto* font = author_font(full_name);
            row.badge_icons = forearm::header_badges(item.badges);
            if(row.badge_icons.count)prepare_badge_atlas();
            const int badge_width = row.badge_icons.count * (header_icon_size() + 3);
            lv_obj_set_pos(row.badges, kSide, row_top);
            lv_obj_set_size(row.badges, std::max(1, badge_width), item.author_height);
            lv_obj_invalidate(row.badges);
            lv_obj_set_x(row.author, kSide + badge_width);
            lv_obj_set_width(row.author, kAuthorWidth - badge_width);
            lv_obj_set_style_text_font(row.author, font, 0);
            lv_obj_set_style_text_color(row.author, color(item.name_color ? item.name_color : forearm::username_color({}, full_name)), 0);
            char name[104];
            compact_author(full_name, font, kAuthorWidth - badge_width, name, sizeof(name));
            lv_label_set_text(row.author, name);

            if (row.body_text) {
                body_text(*message, item.emotes, row.body_text);
            }
            row.text_hint.line_start = -1;
            lv_obj_invalidate(row.body);
            label_updates += 2;
            row.deleted = message->deleted;
        }
        render_emotes(row, message->deleted ? nullptr : &item);
    }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (used[i]) continue;
        rows[i].sequence = 0;
        if (!lv_obj_has_flag(rows[i].button, LV_OBJ_FLAG_HIDDEN))
            lv_obj_add_flag(rows[i].button, LV_OBJ_FLAG_HIDDEN);
        render_emotes(rows[i], nullptr);
    }
    request_visible_media(true);
}

void close_overlay() {
    if (overlay) { lv_obj_del(overlay); overlay = nullptr; }
    login_visible = false;
    selection_visible = false;
    account_visible = false;
    size_slider = size_caption = size_preview_author = size_preview_body = size_preview = nullptr;
    settings_account = settings_network = settings_detail = settings_connect = settings_credits = settings_startup = nullptr;
    scale_contact = false;
    close_requested = false;
    connect_requested = false;
    upgrade_requested = false;
    moderation_navigation = ModerationNavigation::None;
    moderation_view = ModerationView::None;
    confirmation_button = nullptr;
    modal_pressed_button = nullptr;
    ++modal_generation;
}
void close_event(lv_event_t *event) {
    // Never delete a button's ancestor from inside that button's own event.
    // Consume this one request; close safely on the next UI-owner iteration.
    close_requested = true;
    lv_obj_add_state(lv_event_get_target(event), LV_STATE_DISABLED);
}

lv_obj_t *new_overlay() {
    close_overlay();
    overlay = plain(screen, 0, 0, width, height, kInk);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_move_foreground(overlay);
    modal_ready_tick = lv_tick_get() + 450;
    return overlay;
}

void consume_contact() {
    lv_indev_reset(nullptr, nullptr);
    for (auto *indev = lv_indev_get_next(nullptr); indev; indev = lv_indev_get_next(indev))
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) lv_indev_wait_release(indev);
    pressed_sequence = 0;
    gesture_cancelled = true;
    modal_pressed_button = nullptr;
}
bool pointer_contact_active() {
    for (auto *input = lv_indev_get_next(nullptr); input; input = lv_indev_get_next(input))
        if (lv_indev_get_type(input) == LV_INDEV_TYPE_POINTER && input->proc.state == LV_INDEV_STATE_PR) return true;
    return false;
}

bool read_only() { return read_only_profile || moderation_caps.read_only; }

void invalidate_profile_actions() {
    ++profile_generation;
    if (!profile_generation) ++profile_generation;
    ++modal_generation;
    modal_pressed_button = nullptr;
    moderation_navigation = ModerationNavigation::None;
    if (upgrade_requested) connect_requested = false;
    upgrade_requested = false;
    if (confirmation_button) lv_obj_add_state(confirmation_button, LV_STATE_DISABLED);
    moderation_refresh = true;
    account_refresh = true;
}

void reset_chat_history() {
    if (!store) return;
    consume_contact();
    close_overlay();
    clear_sprites();
    clear_author_sprites();
    store->~Store();
    new (store) Store();
    for (std::size_t i = 0; i < layout_count; ++i) {
        if (layout[i].emotes) heap_caps_free(layout[i].emotes);
        layout[i].emotes = nullptr;
        if (layout[i].moderation) heap_caps_free(layout[i].moderation);
        layout[i].moderation = nullptr;
    }
    emote_rows = 0;
    layout_count = 0;
    total_height = 0;
    scroll_y = 0;
    history_expired = false;
    for (auto &row : rows) { release_row_images(row); row.sequence = 0; }
    catalog_scan_active = false;
    layout_dirty = true;
    follow_dirty = true;
}

bool selected_deleted() { return store && store->selected() && store->selected()->deleted; }

const char *moderation_block_reason_for(const forearm::ModerationRequest &target,
                                      bool metadata_verified, forearm::ModerationAction action,
                                      bool message_deleted, std::uint32_t target_profile) {
    if (read_only()) return "Read-only profile. Moderation is disabled.";
    if (!authenticated) return "Connect Twitch to moderate.";
    if (target_profile != profile_generation) return "Account or channel changed. Select again.";
    if (moderation_pending) return "Another action is waiting for Twitch.";
    if (demo) return "Demo messages cannot be moderated.";
    if (!moderation_callback) return "Moderation is not connected.";
    if (!moderation_caps.authenticated) return "Connect Twitch to moderate.";
    if (!moderation_caps.online) return "Offline. Actions are never queued.";
    if (!moderation_caps.role_verified) return moderation_caps.reason[0] ? moderation_caps.reason : "Channel moderator role is not verified.";
    if (!metadata_verified) return "Message identity is not verified.";
    if (target.session_generation != moderation_caps.generation ||
        std::strcmp(target.channel_id, moderation_caps.broadcaster_id))
        return "Account or channel changed. Select again.";
    if (std::strcmp(target.channel_id, target.source_channel_id) ||
        std::strcmp(target.message_id, target.source_message_id))
        return "Shared-chat messages are read only.";
    if (target.protected_target ||
        !std::strcmp(target.user_id, moderation_caps.broadcaster_id) ||
        !std::strcmp(target.user_id, moderation_caps.moderator_id))
        return "This account is protected from moderation.";
    if (action == forearm::ModerationAction::DeleteMessage && message_deleted) return "This message was already removed.";
    if (action == forearm::ModerationAction::DeleteMessage ? !moderation_caps.can_delete : !moderation_caps.can_ban)
        return moderation_caps.reason[0] ? moderation_caps.reason : "Reconnect Twitch for moderation permission.";
    auto candidate = target;
    candidate.action = action;
    candidate.confirmed = true;
    candidate.request_id = 1;
    candidate.message_deleted = action == forearm::ModerationAction::DeleteMessage && message_deleted;
    candidate.timeout_seconds = action == forearm::ModerationAction::Timeout ?
                                (target.timeout_seconds ? target.timeout_seconds : 60) : 0;
    const auto denial = forearm::moderation_validate(candidate, moderation_caps, now_ms());
    if (denial != forearm::ModerationDenial::None) return forearm::moderation_denial_text(denial);
    return nullptr;
}

const char *moderation_block_reason(forearm::ModerationAction action) {
    return moderation_block_reason_for(moderation_target, selected_metadata_verified, action,
                                       selected_deleted(), target_profile_generation);
}

bool acknowledged_user_restriction() {
    return !moderation_pending && pending_moderation.request_id &&
           moderation_result.request_id == pending_moderation.request_id &&
           moderation_result.session_generation == pending_moderation.session_generation &&
           moderation_result.action == pending_moderation.action &&
           moderation_result.state == forearm::ModerationState::Succeeded &&
           (pending_moderation.action == forearm::ModerationAction::Ban ||
            pending_moderation.action == forearm::ModerationAction::Timeout);
}

void moderation_button_event(lv_event_t *event) {
    auto *target = lv_event_get_target(event);
    const auto code = lv_event_get_code(event);
    auto *indev = lv_indev_get_act();
    if (code == LV_EVENT_PRESSED) {
        modal_pressed_button = nullptr;
        if (static_cast<std::int32_t>(lv_tick_get() - modal_ready_tick) < 0 ||
            lv_obj_has_state(target, LV_STATE_DISABLED)) return;
        modal_pressed_button = target;
        modal_pressed_generation = modal_generation;
        modal_pressed_tick = lv_tick_get();
        modal_dragged = false;
        if (indev) lv_indev_get_point(indev, &modal_pressed_point);
    } else if (code == LV_EVENT_PRESSING && indev && modal_pressed_button == target) {
        lv_point_t point{};
        lv_indev_get_point(indev, &point);
        if (std::abs(point.x - modal_pressed_point.x) > 10 || std::abs(point.y - modal_pressed_point.y) > 10)
            modal_dragged = true;
    } else if (code == LV_EVENT_PRESS_LOST) {
        modal_pressed_button = nullptr;
    } else if (code == LV_EVENT_SHORT_CLICKED && modal_pressed_button == target &&
               modal_pressed_generation == modal_generation && !modal_dragged &&
               lv_tick_elaps(modal_pressed_tick) < 650 && moderation_navigation == ModerationNavigation::None &&
               !lv_obj_has_state(target, LV_STATE_DISABLED)) {
        moderation_navigation = static_cast<ModerationNavigation>(reinterpret_cast<std::uintptr_t>(lv_event_get_user_data(event)));
        modal_pressed_button = nullptr;
        lv_obj_add_state(target, LV_STATE_DISABLED);
    }
}

lv_obj_t *moderation_button(lv_obj_t *panel, const char *caption, int x, int y, int w,
                            ModerationNavigation navigation, bool enabled = true) {
    auto *obj = button(panel, caption, x, y, w, 56, nullptr);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_add_event_cb(obj, moderation_button_event, LV_EVENT_ALL,
                        reinterpret_cast<void *>(static_cast<std::uintptr_t>(navigation)));
    if (!enabled) lv_obj_add_state(obj, LV_STATE_DISABLED);
    return obj;
}

void selection_heading(lv_obj_t *panel, const char *title, const char *author_name = selected_author,
                       const char *channel_name = selected_channel) {
    label(panel, title, 14, 14, width - 28, &lv_font_montserrat_20, kViolet);
    auto *author = label(panel, author_name, 14, 45, width - 28, &message_font, kText);
    lv_label_set_long_mode(author, LV_LABEL_LONG_SCROLL_CIRCULAR);
    const int author_height = std::max<int>(32, lv_font_get_line_height(&message_font));
    lv_obj_set_height(author, author_height);
    const int channel_y = std::max(83, 45 + author_height + 6);
    auto *name = label(panel, channel_name, 14, channel_y, width - 28, &lv_font_montserrat_20, kMuted);
    lv_label_set_long_mode(name, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_height(name, 28);
}

void show_selection_contents() {
    const auto *selected = store ? store->selected() : nullptr;
    if (!selected) return;
    auto *panel = new_overlay();
    selection_visible = true;
    moderation_view = ModerationView::Selection;
    selection_heading(panel, "SELECTED MESSAGE");
    auto *excerpt = label(panel, selected->deleted ? "Message removed" : selected->text.c_str(), 14, 120, width - 28, &message_font, kText);
    lv_label_set_long_mode(excerpt, LV_LABEL_LONG_DOT);
    lv_obj_set_height(excerpt, 98);
    const auto *del_reason = moderation_block_reason(forearm::ModerationAction::DeleteMessage);
    const auto *ban_reason = moderation_block_reason(forearm::ModerationAction::Ban);
    const auto *reason = ban_reason ? ban_reason : del_reason;
    auto *note = label(panel, reason ? reason : "Choose an action, then confirm.", 14, 226, width - 28, &lv_font_montserrat_20, reason ? kAmber : kMuted);
    lv_label_set_long_mode(note, LV_LABEL_LONG_DOT);
    lv_obj_set_height(note, 48);
    moderation_button(panel, "Delete", 14, 282, (width - 38) / 2, ModerationNavigation::Delete, !del_reason);
    moderation_button(panel, "Timeout", 24 + (width - 38) / 2, 282, (width - 38) / 2, ModerationNavigation::Timeout, !ban_reason);
    moderation_button(panel, "Ban", 14, 346, width - 28, ModerationNavigation::Ban, !ban_reason);
    button(panel, LV_SYMBOL_LEFT "  Back to chat", 14, height - 70, width - 28, 56, close_event);
    update_status();
}

void show_selection(std::uint64_t sequence) {
    // Removed text stays scrubbed, but the immutable retained author/source
    // identity remains useful for Ban/Timeout. Delete alone stays disabled.
    if (!store || !store->select(sequence, true)) return;
    synchronize_anchor();
    const auto *selected = store->selected();
    moderation_target = {};
    target_profile_generation = profile_generation;
    moderation_target.session_generation = moderation_caps.generation;
    std::snprintf(moderation_target.channel_id, sizeof(moderation_target.channel_id), "%s", selected->channel_id.c_str());
    std::snprintf(moderation_target.message_id, sizeof(moderation_target.message_id), "%s", selected->message_id.c_str());
    std::snprintf(moderation_target.user_id, sizeof(moderation_target.user_id), "%s", selected->user_id.c_str());
    moderation_target.received_at_ms = selected->received_at_ms;
    std::snprintf(selected_author, sizeof(selected_author), "%s", plain_author(*selected));
    if (*channel) std::snprintf(selected_channel, sizeof(selected_channel), "%s", channel);
    else std::snprintf(selected_channel, sizeof(selected_channel), "Channel %s", selected->channel_id.c_str());
    for (std::size_t i = 0; i < layout_count; ++i) if (layout[i].sequence == sequence && *layout[i].badges) {
        const auto used = std::strlen(selected_channel);
        std::snprintf(selected_channel + used, sizeof(selected_channel) - used, "  %s", layout[i].badges);
        break;
    }
    selected_metadata_verified = false;
    for (std::size_t i = 0; i < kHistory; ++i) {
        const auto &item = layout[i];
        if (item.sequence != sequence || !item.moderation) continue;
        selected_metadata_verified = true;
        std::memcpy(moderation_target.source_channel_id, item.moderation->source_channel_id, sizeof(moderation_target.source_channel_id));
        std::memcpy(moderation_target.source_message_id, item.moderation->source_message_id, sizeof(moderation_target.source_message_id));
        moderation_target.protected_target = item.moderation->protected_target;
        break;
    }
    show_selection_contents();
}

void show_timeout_choices() {
    auto *panel = new_overlay();
    selection_visible = true;
    moderation_view = ModerationView::Timeout;
    selection_heading(panel, "TIMEOUT DURATION");
    label(panel, "How long should this user\nbe unable to chat?", 14, 130, width - 28, &message_font, kText);
    const auto *reason = moderation_block_reason(forearm::ModerationAction::Timeout);
    if (reason) label(panel, reason, 14, 212, width - 28, &lv_font_montserrat_20, kAmber);
    const int gap = 8, w = (width - 28 - 2 * gap) / 3;
    moderation_button(panel, "30 sec", 14, 282, w, ModerationNavigation::Seconds30, !reason);
    moderation_button(panel, "60 sec", 14 + w + gap, 282, w, ModerationNavigation::Seconds60, !reason);
    moderation_button(panel, "10 min", 14 + 2 * (w + gap), 282, w, ModerationNavigation::Seconds600, !reason);
    moderation_button(panel, LV_SYMBOL_LEFT "  Back", 14, height - 70, width - 28, ModerationNavigation::Selection);
}

const char *action_caption(forearm::ModerationAction action) {
    if (action == forearm::ModerationAction::DeleteMessage) return "Delete message";
    if (action == forearm::ModerationAction::Timeout) return "Timeout user";
    if (action == forearm::ModerationAction::Ban) return "Ban user";
    if (action == forearm::ModerationAction::Unban) return "Restore chat access";
    return "Unknown action";
}

void show_moderation_confirmation() {
    auto *panel = new_overlay();
    selection_visible = true;
    moderation_view = ModerationView::Confirm;
    selection_heading(panel, "CONFIRM ACTION");
    char effect[128];
    if (moderation_target.action == forearm::ModerationAction::DeleteMessage)
        std::snprintf(effect, sizeof(effect), "Remove this exact message from chat.");
    else if (moderation_target.action == forearm::ModerationAction::Timeout)
        std::snprintf(effect, sizeof(effect), "Prevent this user chatting\nfor %lu seconds.", static_cast<unsigned long>(moderation_target.timeout_seconds));
    else if (moderation_target.action == forearm::ModerationAction::Unban)
        std::snprintf(effect, sizeof(effect), "Remove this user's active\nban or timeout.");
    else std::snprintf(effect, sizeof(effect), "Ban this user from this\nchannel indefinitely.");
    label(panel, effect, 14, 130, width - 28, &message_font, kText);
    confirmation_button = moderation_button(panel, action_caption(moderation_target.action), 14, 220, width - 28, ModerationNavigation::Submit, false);
    const auto *reason = moderation_block_reason(moderation_target.action);
    char target_detail[192];
    std::snprintf(target_detail, sizeof(target_detail), "User ID %s\nApplies when Twitch accepts.", moderation_target.user_id);
    const auto *selected = store ? store->selected() : nullptr;
    const bool message_preview = !reason && moderation_target.action == forearm::ModerationAction::DeleteMessage && selected;
    const char *detail = reason ? reason : message_preview ? selected->text.c_str() : target_detail;
    const auto *detail_font = message_preview ? forearm_body_font_for_size(20) : &lv_font_montserrat_20;
    auto *note = label(panel, detail, 14, 296, width - 28, detail_font, reason ? kAmber : kMuted);
    lv_label_set_long_mode(note, LV_LABEL_LONG_DOT);
    lv_obj_set_height(note, 76);
    label(panel, "No automatic retry.", 14, 382, width - 28, &lv_font_montserrat_16, kMuted);
    moderation_button(panel, "Cancel", 14, height - 70, width - 28,
                      moderation_target.action == forearm::ModerationAction::Unban ?
                      ModerationNavigation::Result : ModerationNavigation::Selection);
}

void show_pending_moderation() {
    auto *panel = new_overlay();
    moderation_view = ModerationView::Pending;
    selection_heading(panel, "WAITING FOR TWITCH", pending_author, pending_channel);
    label(panel, action_caption(pending_moderation.action), 14, 140, width - 28, &message_font, kText);
    label(panel, "Request sent.\nWaiting for acknowledgement.\n\nOther actions stay locked\nuntil the result arrives.", 14, 194, width - 28, &lv_font_montserrat_20, kMuted);
    button(panel, "Back to chat", 14, height - 70, width - 28, 56, close_event);
}

void show_moderation_result() {
    auto *panel = new_overlay();
    moderation_view = ModerationView::Result;
    const auto state = moderation_result.state;
    const char *title = state == forearm::ModerationState::Succeeded ? "TWITCH CONFIRMED" :
                        state == forearm::ModerationState::OutcomeUnknown ? "OUTCOME UNKNOWN" :
                        state == forearm::ModerationState::RateLimited ? "RATE LIMITED" :
                        state == forearm::ModerationState::Denied ? "NOT ALLOWED" : "ACTION NOT COMPLETED";
    selection_heading(panel, title, pending_author, pending_channel);
    label(panel, action_caption(pending_moderation.action), 14, 132, width - 28, &message_font, kText);
    auto *detail = label(panel, moderation_result.detail, 14, 185, width - 28, &message_font,
                         state == forearm::ModerationState::Succeeded ? kText : kAmber);
    lv_label_set_long_mode(detail, LV_LABEL_LONG_DOT);
    lv_obj_set_height(detail, 112);
    const bool undo = acknowledged_user_restriction();
    const auto *undo_reason = undo ? moderation_block_reason_for(
        pending_moderation, pending_metadata_verified, forearm::ModerationAction::Unban,
        false, pending_profile_generation) : nullptr;
    const char *note = undo_reason ? undo_reason : state == forearm::ModerationState::OutcomeUnknown ? "Check Twitch before trying again. This app will not retry." :
                       state == forearm::ModerationState::Succeeded ? "Acknowledged by Twitch." : "Nothing will retry automatically.";
    auto *note_label = label(panel, note, 14, undo ? 302 : 318, width - 28, &lv_font_montserrat_20, undo_reason ? kAmber : kMuted);
    if (undo) {
        lv_label_set_long_mode(note_label, LV_LABEL_LONG_DOT);
        lv_obj_set_height(note_label, 40);
        moderation_button(panel, pending_moderation.action == forearm::ModerationAction::Timeout ?
                          "Undo timeout" : "Unban user", 14, 346, width - 28,
                          ModerationNavigation::Undo, !undo_reason);
    }
    button(panel, "Back to chat", 14, height - 70, width - 28, 56, close_event);
}

void process_moderation_navigation() {
    const auto navigation = moderation_navigation;
    moderation_navigation = ModerationNavigation::None;
    consume_contact();
    if (navigation == ModerationNavigation::Result) { show_moderation_result(); return; }
    if (navigation == ModerationNavigation::Undo) {
        if (!acknowledged_user_restriction()) return;
        if (moderation_block_reason_for(pending_moderation, pending_metadata_verified,
                                        forearm::ModerationAction::Unban, false, pending_profile_generation)) {
            show_moderation_result();
            return;
        }
        // Use only the acknowledged immutable request. The original chat line
        // may have been evicted/cleared, and another viewer may now be selected.
        moderation_target = pending_moderation;
        target_profile_generation = pending_profile_generation;
        moderation_target.action = forearm::ModerationAction::Unban;
        moderation_target.timeout_seconds = 0;
        moderation_target.request_id = 0;
        moderation_target.confirmed = false;
        moderation_target.message_deleted = false;
        selected_metadata_verified = pending_metadata_verified;
        std::snprintf(selected_author, sizeof(selected_author), "%s", pending_author);
        std::snprintf(selected_channel, sizeof(selected_channel), "%s", pending_channel);
        show_moderation_confirmation();
        return;
    }
    if (navigation == ModerationNavigation::Selection) { show_selection_contents(); return; }
    if (navigation == ModerationNavigation::Timeout) { show_timeout_choices(); return; }
    if (navigation == ModerationNavigation::Submit) {
        const auto *reason = moderation_block_reason(moderation_target.action);
        if (reason) { moderation_refresh = true; return; }
        if (!next_moderation_request) { app_ui_set_status("Restart before sending more actions."); return; }
        moderation_target.request_id = next_moderation_request++;
        moderation_target.confirmed = true;
        moderation_target.message_deleted = moderation_target.action == forearm::ModerationAction::DeleteMessage && selected_deleted();
        pending_moderation = moderation_target;
        pending_profile_generation = target_profile_generation;
        pending_metadata_verified = selected_metadata_verified;
        std::snprintf(pending_author, sizeof(pending_author), "%s", selected_author);
        std::snprintf(pending_channel, sizeof(pending_channel), "%s", selected_channel);
        moderation_pending = true;
        moderation_result = {};
        moderation_result.request_id = pending_moderation.request_id;
        moderation_result.session_generation = pending_moderation.session_generation;
        moderation_result.action = pending_moderation.action;
        moderation_result.state = forearm::ModerationState::Pending;
        ++moderation_submitted;
        show_pending_moderation();
        if (!moderation_callback(pending_moderation) && moderation_pending) {
            forearm::ModerationResult result{};
            result.request_id = pending_moderation.request_id;
            result.session_generation = pending_moderation.session_generation;
            result.action = pending_moderation.action;
            result.state = forearm::ModerationState::Denied;
            std::snprintf(result.detail, sizeof(result.detail), "Request was not queued. No action was sent.");
            app_ui_moderation_result(result);
        }
        return;
    }
    moderation_target.confirmed = false;
    moderation_target.timeout_seconds = 0;
    if (navigation == ModerationNavigation::Delete) moderation_target.action = forearm::ModerationAction::DeleteMessage;
    else if (navigation == ModerationNavigation::Ban) moderation_target.action = forearm::ModerationAction::Ban;
    else if (navigation == ModerationNavigation::Seconds30 || navigation == ModerationNavigation::Seconds60 ||
             navigation == ModerationNavigation::Seconds600) {
        moderation_target.action = forearm::ModerationAction::Timeout;
        moderation_target.timeout_seconds = navigation == ModerationNavigation::Seconds30 ? 30 :
                                            navigation == ModerationNavigation::Seconds60 ? 60 : 600;
    } else return;
    show_moderation_confirmation();
}

void row_event(lv_event_t *event) {
    auto *row = static_cast<Row *>(lv_event_get_user_data(event));
    const auto code = lv_event_get_code(event);
    auto *indev = lv_indev_get_act();
    if (code == LV_EVENT_PRESSED) {
        app_ui_pause();
        pressed_sequence = row->sequence;
        pressed_tick = lv_tick_get();
        gesture_cancelled = false;
        if (indev) lv_indev_get_point(indev, &pressed_point);
    } else if (code == LV_EVENT_PRESSING && indev) {
        lv_point_t point{};
        lv_indev_get_point(indev, &point);
        if (std::abs(point.x - pressed_point.x) > 12 || std::abs(point.y - pressed_point.y) > 12) {
            gesture_cancelled = true;
            // A drag is no longer a candidate tap. Keep LVGL's input capture,
            // but stop repainting an opaque pressed background under the body.
            lv_obj_clear_state(row->button, LV_STATE_PRESSED);
        }
    } else if (code == LV_EVENT_SHORT_CLICKED) {
        if (!gesture_cancelled && row->sequence == pressed_sequence &&
            lv_tick_elaps(pressed_tick) < 650 && !lv_obj_is_scrolling(chat)) {
            ++taps;
            show_selection(pressed_sequence);
        }
    }
}

void scroll_event(lv_event_t *event) {
    if (update_guard || !store) return;
    const auto code = lv_event_get_code(event);
    const auto *indev = lv_indev_get_act();
    // LVGL also emits SCROLL_BEGIN for layout correction and for our explicit
    // scroll_to_y. Only an actual input device dragging this list may pause it.
    const bool user_scroll = indev && lv_indev_get_scroll_obj(indev) == chat;
    if (code == LV_EVENT_SCROLL_BEGIN && user_scroll) {
        gesture_cancelled = true;
        for (auto &row : rows)
            if (lv_obj_has_state(row.button, LV_STATE_PRESSED))
                lv_obj_clear_state(row.button, LV_STATE_PRESSED);
        app_ui_pause();
        ++scrolls;
    }
    if (code == LV_EVENT_SCROLL || code == LV_EVENT_SCROLL_END) {
        if (!store->paused()) {
            // Keep FOLLOW sticky if LVGL readjusts content after a layout pass.
            // A fresh row touch/real drag is the only route back to PAUSED.
            if (!user_scroll) follow_dirty = true;
            return;
        }
        scroll_y = std::clamp<std::int32_t>(lv_obj_get_scroll_y(chat), 0, max_scroll());
        synchronize_anchor();
        render_rows();
    }
}

void follow_event(lv_event_t *) {
    if (!store) return;
    if (store->paused()) app_ui_go_live(); else app_ui_pause();
}

void connect_event(lv_event_t *event) {
    connect_requested = true;
    close_requested = true;
    lv_obj_add_state(lv_event_get_target(event), LV_STATE_DISABLED);
}

void upgrade_event(lv_event_t *event) {
    if (read_only()) return;
    connect_event(event);
    upgrade_requested = true;
}

void refresh_size_preview() {
    if (!size_slider || !size_preview) return;
    char caption[48];
    std::snprintf(caption, sizeof(caption), "Text size  %u%%", kScalePercent[scale_index]);
    lv_label_set_text(size_caption, caption);
    lv_obj_set_style_text_font(size_caption, ascii_author_font, 0);
    lv_slider_set_value(size_slider, scale_index, LV_ANIM_OFF);
    lv_obj_set_style_text_font(size_preview_author, ascii_author_font, 0);
    lv_obj_set_style_text_font(size_preview_body, &message_font, 0);
    lv_obj_set_style_text_line_space(size_preview_body, line_space, 0);
    lv_obj_refresh_style(size_preview_body, LV_PART_MAIN, LV_STYLE_TEXT_FONT);
    const int author_height = lv_font_get_line_height(ascii_author_font);
    lv_obj_set_y(size_preview_body, 20 + author_height);
    const int preview_height = 32 + author_height + text_height(lv_label_get_text(size_preview_body), &message_font, width - 52);
    lv_obj_set_height(size_preview, preview_height);
    const int next_y = 218 + preview_height + 18;
    lv_obj_set_y(settings_network, next_y);
    lv_obj_set_y(settings_detail, next_y + 66);
    lv_obj_set_y(settings_connect, next_y + 138);
    lv_obj_set_style_text_font(settings_network, ascii_author_font, 0);
    lv_obj_set_style_text_font(settings_account, ascii_author_font, 0);
    lv_obj_set_style_text_font(settings_detail, ascii_author_font, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(settings_connect, 0), ascii_author_font, 0);
    lv_obj_set_y(settings_credits, next_y + 212);
    lv_obj_set_style_text_font(settings_credits, &message_font, 0);
    lv_obj_set_style_text_line_space(settings_credits, line_space, 0);
    lv_obj_refresh_style(settings_credits, LV_PART_MAIN, LV_STYLE_TEXT_FONT);
    lv_obj_set_y(settings_startup, next_y + 232 + text_height(lv_label_get_text(settings_credits), &message_font, width - 28));
    lv_obj_set_style_text_font(lv_obj_get_child(settings_startup, 0), ascii_author_font, 0);
}

void startup_preview_event(lv_event_t *event) {
    if (!startup_preview_callback) return;
    startup_preview_requested = true;
    lv_obj_add_state(lv_event_get_target(event), LV_STATE_DISABLED);
}

void size_slider_event(lv_event_t *event) {
    const auto code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) scale_contact = true;
    else if (code == LV_EVENT_VALUE_CHANGED && scale_contact) {
        const auto value = std::clamp<int>(lv_slider_get_value(lv_event_get_target(event)), 0, kScalePercent.size() - 1);
        requested_scale = kScalePercent[value];
        scale_update_requested = true;
    } else if ((code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) && scale_contact) {
        scale_contact = false;
        scale_commit_requested = true;
    }
}

void account_event(lv_event_t *) {
    auto *panel = new_overlay();
    account_visible = true;
    label(panel, "FOREARM CHAT", 14, 14, width - 28, &lv_font_montserrat_20, kViolet);
    auto *details = plain(panel, 0, 48, width, height - 128, kInk);
    lv_obj_set_style_bg_opa(details, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(details, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(details, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_set_scroll_dir(details, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(details, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_width(details, 3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(details, color(kMuted), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(details, LV_OPA_70, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(details, 2, LV_PART_SCROLLBAR);
    auto *channel_name = label(details, *channel ? channel : "Not configured", 14, 0, width - 28, &lv_font_montserrat_28, kText);
    lv_label_set_long_mode(channel_name, LV_LABEL_LONG_DOT); lv_obj_set_height(channel_name, 36);
    settings_account = label(details, authenticated ? account_name : "Not connected to Twitch", 14, 44,
                          width - 28, ascii_author_font, kText);
    lv_label_set_long_mode(settings_account, LV_LABEL_LONG_DOT); lv_obj_set_height(settings_account, 28);
    label(details, read_only() ? "READ ONLY" : demo ? "Demo chat" : store && store->paused() ? "Twitch chat / paused" : "Twitch chat / live",
          14, 82, width - 28, &lv_font_montserrat_16, read_only() ? kAmber : kViolet);
    size_caption = label(details, "", 14, 118, width - 28, &lv_font_montserrat_20, kText);
    size_slider = lv_slider_create(details);
    lv_obj_remove_style_all(size_slider);
    lv_obj_set_pos(size_slider, 32, 172); lv_obj_set_size(size_slider, width - 64, 8);
    lv_obj_set_ext_click_area(size_slider, 18); // 44px minimum touch height.
    lv_slider_set_range(size_slider, 0, kScalePercent.size() - 1);
    lv_obj_set_style_bg_color(size_slider, color(0x30283B), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(size_slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(size_slider, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(size_slider, color(0x9B71F5), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(size_slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(size_slider, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(size_slider, color(kText), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(size_slider, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(size_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(size_slider, 10, LV_PART_KNOB);
    lv_obj_add_event_cb(size_slider, size_slider_event,
                        static_cast<lv_event_code_t>(LV_EVENT_ALL | LV_EVENT_PREPROCESS), nullptr);
    label(details, "Compact", 14, 190, 96, &lv_font_montserrat_16, kMuted);
    auto *normal = label(details, "Default", 112, 190, 96, &lv_font_montserrat_16, kMuted);
    lv_obj_set_style_text_align(normal, LV_TEXT_ALIGN_CENTER, 0);
    auto *large = label(details, "Large", width - 110, 190, 96, &lv_font_montserrat_16, kMuted);
    lv_obj_set_style_text_align(large, LV_TEXT_ALIGN_RIGHT, 0);
    size_preview = plain(details, 14, 218, width - 28, 120, kSurface);
    lv_obj_set_style_radius(size_preview, 12, 0);
    size_preview_author = label(size_preview, "chat preview", 12, 10, width - 52, ascii_author_font, kViolet);
    size_preview_body = label(size_preview, "A little chat,\na little closer.", 12, 44, width - 52, &message_font, kText);
    lv_label_set_long_mode(size_preview_body, LV_LABEL_LONG_WRAP);
    settings_network = label(details, network_status, 14, 360, width - 28, &lv_font_montserrat_20, kMuted);
    lv_label_set_long_mode(settings_network, LV_LABEL_LONG_DOT); lv_obj_set_height(settings_network, 60);
    settings_detail = label(details, read_only() ? "Chat viewing only.\nModeration stays disabled." : history_expired ? "Older history expired." : transient_status[0] ? transient_status :
                         authenticated ? "Standalone over Wi-Fi." : "Authorize on your phone.",
                         14, 426, width - 28, &lv_font_montserrat_20, history_expired ? kAmber : kMuted);
    lv_label_set_long_mode(settings_detail, LV_LABEL_LONG_DOT); lv_obj_set_height(settings_detail, 64);
    const bool upgrade = !read_only() && authenticated && (!moderation_caps.can_delete || !moderation_caps.can_ban);
    settings_connect = button(details, upgrade ? "Enable moderation" : authenticated ? "Reconnect Twitch" : "Connect Twitch", 14, 498, width - 28, 56,
                             upgrade ? upgrade_event : connect_event, 0x76509E);
    settings_credits = label(details, "Emoji artwork: Twemoji\nCC BY 4.0 • see project notices", 14, 572, width - 28, &message_font, kMuted);
    lv_label_set_long_mode(settings_credits, LV_LABEL_LONG_WRAP);
    settings_startup = button(details, "Preview startup", 14, 664, width - 28, 56, startup_preview_event);
    if (!startup_preview_callback) lv_obj_add_state(settings_startup, LV_STATE_DISABLED);
    refresh_size_preview();
    button(panel, LV_SYMBOL_LEFT "  Back", 14, height - 70, width - 28, 56, close_event);
}

void settings_event(lv_event_t *event) {
    const auto code = lv_event_get_code(event);
    auto *indev = lv_indev_get_act();
    if (code == LV_EVENT_PRESSED) {
        settings_contact = indev != nullptr;
        settings_dragged = false;
        settings_pressed_tick = lv_tick_get();
        if (indev) lv_indev_get_point(indev, &settings_pressed_point);
        lv_obj_set_style_bg_color(settings_visual, color(0x49315E), 0);
    } else if (code == LV_EVENT_PRESSING && indev) {
        lv_point_t point{};
        lv_indev_get_point(indev, &point);
        if (std::abs(point.x - settings_pressed_point.x) > 12 ||
            std::abs(point.y - settings_pressed_point.y) > 12) settings_dragged = true;
    } else if (code == LV_EVENT_PRESS_LOST || code == LV_EVENT_LONG_PRESSED) {
        settings_contact = false;
        settings_dragged = true;
        lv_obj_set_style_bg_color(settings_visual, color(kSurface), 0);
    } else if (code == LV_EVENT_RELEASED) {
        lv_obj_set_style_bg_color(settings_visual, color(kSurface), 0);
    } else if (code == LV_EVENT_SHORT_CLICKED) {
        if (settings_contact && !settings_dragged && lv_tick_elaps(settings_pressed_tick) < 650)
            settings_requested = true;
        settings_contact = false;
    }
}
} // namespace

void app_ui_init() {
    configure_scale_fonts();
    void *memory = heap_caps_malloc(sizeof(Store), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!memory) {
        ESP_LOGE(kTag, "Unable to allocate bounded chat history in PSRAM");
        return;
    }
    auto *layout_memory = static_cast<Layout *>(heap_caps_malloc(
        sizeof(Layout) * kHistory, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!layout_memory) {
        heap_caps_free(memory);
        ESP_LOGE(kTag, "Unable to allocate bounded chat layout in PSRAM");
        return;
    }
    for (std::size_t i = 0; i < kHistory; ++i) new (layout_memory + i) Layout();
    layout = layout_memory;
    store = new (memory) Store();
    width = lv_disp_get_hor_res(nullptr);
    height = lv_disp_get_ver_res(nullptr);
    chat_height = height;
    screen = lv_scr_act();
    lv_obj_remove_style_all(screen);
    lv_obj_set_style_bg_color(screen, color(kInk), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(screen, backdrop_draw_event, LV_EVENT_DRAW_PART_BEGIN, nullptr);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    chat = plain(screen, 0, 0, width, chat_height, kInk);
    lv_obj_set_style_bg_opa(chat, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(chat, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(chat, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_set_scroll_dir(chat, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(chat, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_width(chat, 3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(chat, color(kViolet), LV_PART_SCROLLBAR);
    lv_obj_add_event_cb(chat, scroll_event, LV_EVENT_ALL, nullptr);
    content = plain(chat, 0, 0, width, chat_height, kInk);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    empty_hint = label(content, "Your chat will appear here.", 22, 110, width - 44,
                       &message_font, kMuted);
    lv_obj_set_style_text_align(empty_hint, LV_TEXT_ALIGN_CENTER, 0);
    for (auto &row : rows) {
        row.button = plain(content, 0, 0, width, 76, kInk);
        lv_obj_set_style_bg_opa(row.button, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(row.button, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(row.button, color(0x1D1629), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(row.button, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row.button, color(0x211C2A), 0);
        lv_obj_set_style_border_width(row.button, 1, 0);
        lv_obj_set_style_border_side(row.button, LV_BORDER_SIDE_BOTTOM, 0);
        row.author = label(row.button, "", kSide, row_top, kAuthorWidth, &message_font, kViolet);
        lv_obj_add_event_cb(row.author, author_draw_event,
                            static_cast<lv_event_code_t>(LV_EVENT_DRAW_MAIN | LV_EVENT_PREPROCESS), &row);
        lv_label_set_long_mode(row.author, LV_LABEL_LONG_WRAP);
        lv_label_set_recolor(row.author, false);
        lv_obj_set_height(row.author, 27);
        row.body_text = static_cast<char *>(heap_caps_calloc(kBodyBytes, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!row.body_text) ESP_LOGE(kTag, "Visible text buffer allocation failed");
        row.body = plain(row.button, kSide, 43, width - 2 * kSide, 30, kInk);
        lv_obj_set_style_bg_opa(row.body, LV_OPA_TRANSP, 0);
        lv_obj_clear_flag(row.body, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row.body, body_draw_event, LV_EVENT_DRAW_MAIN, &row);
        row.badges = plain(row.button, kSide, row_top, 1, 27, kInk);
        lv_obj_set_style_bg_opa(row.badges, LV_OPA_TRANSP, 0);
        lv_obj_clear_flag(row.badges, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(row.badges, badge_draw_event, LV_EVENT_DRAW_MAIN, &row);
        lv_obj_add_event_cb(row.button, row_event, LV_EVENT_ALL, &row);
        lv_obj_add_flag(row.button, LV_OBJ_FLAG_HIDDEN);
    }
    // The 52px circle keeps its visual position. A transparent 72px corner
    // target above chat owns the full contact, including the screen edges.
    settings_hit = lv_btn_create(screen);
    lv_obj_remove_style_all(settings_hit);
    lv_obj_set_pos(settings_hit, width - 72, 0);
    lv_obj_set_size(settings_hit, 72, 72);
    lv_obj_set_style_bg_opa(settings_hit, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(settings_hit, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_ON_FOCUS |
                                  LV_OBJ_FLAG_SCROLL_CHAIN | LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_add_flag(settings_hit, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    settings_visual = plain(settings_hit, 10, 10, 52, 52, kSurface);
    lv_obj_set_style_radius(settings_visual, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(settings_visual, LV_OPA_80, 0);
    lv_obj_clear_flag(settings_visual, LV_OBJ_FLAG_CLICKABLE);
    auto *settings_caption = label(settings_visual, LV_SYMBOL_SETTINGS, 0, 0, 40, &lv_font_montserrat_20, kText);
    lv_obj_clear_flag(settings_caption, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_text_align(settings_caption, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(settings_caption);
    lv_obj_add_event_cb(settings_hit, settings_event, LV_EVENT_ALL, nullptr);
    follow_button = button(screen, LV_SYMBOL_PAUSE, 10, 10, 52, 52, follow_event, kSurface);
    follow_label = lv_obj_get_child(follow_button, 0);
    fixture_badge = label(screen, "SYNTHETIC FIXTURE", 12, height - 28, 190, &lv_font_montserrat_16, kAmber);
    lv_obj_set_style_bg_color(fixture_badge, color(kSurface), 0);
    lv_obj_set_style_bg_opa(fixture_badge, LV_OPA_COVER, 0);
    lv_obj_add_flag(fixture_badge, LV_OBJ_FLAG_HIDDEN);
    app_ui_tick();
    update_status();
    ESP_LOGI(kTag, "Native UI ready: %dx%d; history=%u; pool=%u; PSRAM bytes=%u",
             width, height, static_cast<unsigned>(kHistory),
             static_cast<unsigned>(kVisibleRows), static_cast<unsigned>(sizeof(Store)));
}

void app_ui_tick() {
    if (!store) return;
    ScopedDuration timer{tick_duration};
    if (settings_requested) {
        settings_requested = false;
        consume_contact();
        account_event(nullptr);
    }
    if (scale_update_requested) {
        scale_update_requested = false;
        app_ui_set_ui_scale(requested_scale);
    }
    if (scale_commit_requested) {
        scale_commit_requested = false;
        if (scale_change_handler) scale_change_handler(kScalePercent[scale_index]);
    }
    if (startup_preview_requested) {
        startup_preview_requested = false;
        consume_contact(); close_overlay(); store->clearSelection();
        layout_dirty = follow_dirty = true;
        lv_obj_invalidate(screen);
        if (startup_preview_callback) startup_preview_callback();
    }
    if (close_requested) {
        const bool start_login = connect_requested;
        const bool upgrade_login = upgrade_requested;
        close_requested = false;
        connect_requested = false;
        lv_indev_reset(nullptr, nullptr);
        for (auto *indev = lv_indev_get_next(nullptr); indev; indev = lv_indev_get_next(indev))
            if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) lv_indev_wait_release(indev);
        pressed_sequence = 0;
        gesture_cancelled = true;
        close_overlay();
        store->clearSelection();
        // Back restores the same reading position and never enters FOLLOW.
        layout_dirty = true;
        follow_dirty = true;
        lv_obj_invalidate(chat);
        lv_obj_invalidate(screen);
        if (start_login) {
            if (upgrade_login && read_only()) {
                app_ui_set_status("Read-only profile. Moderation stays disabled.");
            } else if (upgrade_login && moderation_login_callback) {
                app_ui_set_status("Starting moderation authorization");
                moderation_login_callback();
            } else if (login_callback) {
                app_ui_set_status("Starting Twitch login");
                login_callback();
            } else app_ui_show_setup("Connect Twitch", "Configure Wi-Fi and a public Twitch Client ID over USB first.");
        }
    }
    if (account_refresh && !scale_contact && !pointer_contact_active()) {
        account_refresh = false;
        if (account_visible) {
            consume_contact();
            account_event(nullptr);
        }
    }
    if (moderation_result_ready) {
        moderation_result_ready = false;
        consume_contact();
        show_moderation_result();
    }
    if (moderation_navigation != ModerationNavigation::None) process_moderation_navigation();
    if (moderation_refresh) {
        moderation_refresh = false;
        const auto view = moderation_view;
        if (view == ModerationView::Selection || view == ModerationView::Timeout ||
            view == ModerationView::Confirm || view == ModerationView::Result) {
            consume_contact();
            if (view == ModerationView::Selection) show_selection_contents();
            else if (view == ModerationView::Timeout) show_timeout_choices();
            else if (view == ModerationView::Result) show_moderation_result();
            else show_moderation_confirmation();
        }
    }
    if (moderation_view == ModerationView::Confirm && confirmation_button &&
        static_cast<std::int32_t>(lv_tick_get() - modal_ready_tick) >= 0 &&
        !moderation_block_reason(moderation_target.action))
        lv_obj_clear_state(confirmation_button, LV_STATE_DISABLED);
    if (demo && !fixture_mode && now_ms() >= next_demo_ms) {
        next_demo_ms = now_ms() + 2800;
        app_ui_demo_burst(1);
    }
    const auto cache = emote_cache_stats();
    if (cache.generation != last_media_generation || cache.ready != last_ready_emotes) {
        ++media_availability_epoch;
        last_media_generation = cache.generation;
        last_ready_emotes = cache.ready;
        // Compact only verified occurrences once when their assets arrive.
        // Preserve the paused message anchor while recalculating row heights.
        refresh_visible_emotes();
    }
    if (cache.catalog_generation != last_catalog_generation) {
        last_catalog_generation = cache.catalog_generation;
        catalog_scan_active = true; catalog_scan_sequence = 0;
    }
    // At most one bounded message enrichment per UI tick, never all512 records.
    refresh_one_catalog_message();
    if (!layout_dirty && !follow_dirty) {
        // Animate immutable leased frames without rebuilding any text/layout.
        static uint64_t animation_tick = 0;
        if (now_ms() >= animation_tick) {
            animation_tick = now_ms() + 50;
            for (auto &row : rows) {
                if (!row.media) continue;
                for (unsigned i = 0; i < row.media->count; ++i) {
                    const auto *lease = row.media->visible[i] ? row.media->sources[i] : nullptr;
                    if (!lease) continue;
                    const lv_img_dsc_t *frame = nullptr;
                    for (unsigned j = 0; j < i; ++j)
                        if (row.media->sources[j] == lease) { frame = row.media->frames[j]; break; }
                    if (!frame) frame = emote_cache_frame(lease, static_cast<uint32_t>(now_ms()));
                    if (row.media->frames[i] == frame) continue;
                    row.media->frames[i] = frame;
                    if (i < row.images.size() && row.images[i]) {
                        lv_img_set_src(row.images[i], frame); lv_img_set_pivot(row.images[i], 0, 0);
                    } else lv_obj_invalidate(row.body);
                }
            }
        }
        request_visible_media();
        return;
    }
    const auto layout_start = esp_timer_get_time();
    update_guard = true;
    lv_obj_set_height(content, std::max<int>(chat_height, total_height));
    if (!store->paused()) scroll_y = max_scroll();
    scroll_y = std::clamp<std::int32_t>(scroll_y, 0, max_scroll());
    lv_obj_update_layout(chat);
    lv_obj_scroll_to_y(chat, scroll_y, LV_ANIM_OFF);
    const auto first_layout_us = esp_timer_get_time() - layout_start;
    render_rows();
    const auto second_layout_start = esp_timer_get_time();
    // Virtual-row placement marks layout dirty. Settle that layout while the
    // programmatic guard remains held, then commit the requested position.
    lv_obj_update_layout(chat);
    lv_obj_scroll_to_y(chat, scroll_y, LV_ANIM_OFF);
    // Width/font changes above must be settled before capturing canvas strides.
    prepare_visible_sprites();
    record(layout_duration, static_cast<std::uint32_t>(first_layout_us + esp_timer_get_time() - second_layout_start));
    update_guard = false;
    synchronize_anchor();
    layout_dirty = media_replan_pending;
    follow_dirty = false;
    update_status();
}

bool app_ui_append(const char *channel_id, const char *message_id,
                   const char *user_id, const char *display_name,
                   const char *text, std::uint64_t received_at_ms, const char *user_login) {
    if (!store || !channel_id || !message_id || !user_id || !display_name || !text) return false;
    const auto result = store->append({channel_id, message_id, user_id, display_name, text, received_at_ms,
                                      user_login ? user_login : ""});
    if (result == forearm::InsertResult::duplicate) return false;
    if (result != forearm::InsertResult::inserted) { ++rejected; return false; }
    ++appended;
    if (layout_count == kHistory) {
        const auto removed = layout[0];
        total_height -= removed.height;
        if (store->paused()) {
            if (store->anchorSequence() == removed.sequence) history_expired = true;
            scroll_y = std::max<std::int32_t>(0, scroll_y - removed.height);
        }
        if (removed.emotes) { heap_caps_free(removed.emotes); --emote_rows; }
        if (removed.moderation) heap_caps_free(removed.moderation);
        invalidate_sprite(removed.sequence);
        std::memmove(layout, layout + 1, (kHistory - 1) * sizeof(Layout));
        --layout_count;
    }
    const auto *message = store->at(store->size() - 1);
    auto &item = layout[layout_count++];
    item = {};
    item.sequence = message->sequence;
    item.height = measure_message(*message, nullptr, &item.author_height);
    total_height += layout[layout_count - 1].height;
    // Transport events can have been collected before a catalog was published,
    // then arrive after its history scan finishes. Revisit this new real row
    // under the observed catalog without waiting for another catalog refresh.
    if (!demo && !fixture_mode && last_catalog_generation) {
        if (!catalog_scan_active) catalog_scan_sequence = item.sequence;
        catalog_scan_active = true;
    }
    layout_dirty = true;
    return true;
}

bool app_ui_append_emotes(const char *channel_id, const char *message_id,
                         const char *user_id, const char *display_name,
                         const char *text, const AppUiEmote *emotes,
                         unsigned emote_count, std::uint64_t received_at_ms, const char *user_login) {
    if (!app_ui_append(channel_id, message_id, user_id, display_name, text, received_at_ms, user_login)) return false;
    app_ui_set_message_emotes(channel_id, message_id, emotes, emote_count);
    return true;
}

void app_ui_set_message_emotes(const char *channel_id, const char *message_id,
                              const AppUiEmote *emotes, unsigned emote_count) {
    if (!store || !channel_id || !message_id || (!emotes && emote_count)) return;
    for (std::size_t i = 0; i < layout_count; ++i) {
        const auto *message = store->at(i);
        if (message->channel_id.view() != channel_id || message->message_id.view() != message_id || message->deleted) continue;
        if (!emote_count && !layout[i].emotes) return;
        std::array<unsigned, kAppUiMaxEmotes> accepted{};
        std::array<const char *, kAppUiMaxEmotes> ids{};
        unsigned count = 0, id_count = 0;
        const auto *raw = message->text.c_str();
        const auto raw_length = message->text.view().size();
        for (unsigned j = 0; j < std::min<unsigned>(emote_count, kAppUiMaxEmotes); ++j) {
            const auto &candidate = emotes[j];
            if (!candidate.id || !candidate.text || !candidate.position_valid || !candidate.byte_length) continue;
            const auto length = strnlen(candidate.id, 129);
            if (!length || length > 128) continue;
            const auto offset = candidate.byte_offset, bytes = candidate.byte_length;
            const auto end = static_cast<std::size_t>(offset) + bytes;
            if (end > raw_length || strnlen(candidate.text, 2049) != bytes ||
                std::memcmp(raw + offset, candidate.text, bytes) ||
                (offset && (static_cast<unsigned char>(raw[offset]) & 0xC0) == 0x80) ||
                (end < raw_length && (static_cast<unsigned char>(raw[end]) & 0xC0) == 0x80)) continue;
            bool overlap = false;
            for (unsigned k = 0; k < count; ++k) {
                const auto &prior = emotes[accepted[k]];
                overlap |= offset < prior.byte_offset + prior.byte_length && prior.byte_offset < end;
            }
            if (!overlap) accepted[count++] = j;
        }
        if (emote_count && !count) return;
        std::sort(accepted.begin(), accepted.begin() + count,
            [&](unsigned a, unsigned b) { return emotes[a].byte_offset < emotes[b].byte_offset; });
        for (unsigned j = 0; j < count; ++j) {
            const auto *id = emotes[accepted[j]].id;
            unsigned key = 0;
            while (key < id_count && std::strcmp(ids[key], id)) ++key;
            if (key == id_count) ids[id_count++] = id;
        }
        EmoteRow *meta = nullptr;
        if (count) {
            const auto bytes = sizeof(EmoteRow) + count * (sizeof(std::uint16_t) + sizeof(EmoteSpan)) + id_count * 129;
            auto *memory = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!memory) return;
            std::memset(memory, 0, bytes);
            meta = new (memory) EmoteRow(); meta->count = count; meta->id_count = id_count;
            for (unsigned j = 0; j < count; ++j) {
                new (meta->advances() + j) std::uint16_t(0);
                new (meta->spans() + j) EmoteSpan();
            }
            auto *keys = reinterpret_cast<char *>(meta->spans() + count);
            for (unsigned key = 0; key < id_count; ++key) std::strcpy(keys + key * 129, ids[key]);
            for (unsigned j = 0; j < count; ++j) {
                const auto &input = emotes[accepted[j]]; auto &span = meta->spans()[j];
                span.offset = input.byte_offset; span.length = input.byte_length;
                while (std::strcmp(ids[span.id], input.id)) ++span.id;
            }
            update_emote_metrics(*meta);
        }
        std::int32_t old_top = 0;
        const auto old_first = first_visible(&old_top);
        const auto old_offset = scroll_y - old_top;
        if (layout[i].emotes) { heap_caps_free(layout[i].emotes); if (!meta) --emote_rows; }
        else if (meta) ++emote_rows;
        layout[i].emotes = meta;
        const auto old_height = layout[i].height;
        layout[i].height = measure_message(*message, meta, &layout[i].author_height);
        const auto delta = layout[i].height - old_height; total_height += delta;
        if (store->paused()) {
            if (i < old_first) scroll_y += delta;
            else if (i == old_first) scroll_y = old_top + std::min<std::int32_t>(old_offset, layout[i].height - 1);
        }
        ++layout[i].revision; invalidate_sprite(layout[i].sequence); layout_dirty = true;
        return;
    }
}

void app_ui_delete_message(const char *channel_id, const char *message_id) {
    if (!store || !channel_id || !message_id) return;
    store->eraseMessage(channel_id, message_id);
    release_deleted_emotes();
    layout_dirty = true;
    if (selection_visible && selected_deleted()) moderation_refresh = true;
}
void app_ui_clear_user(const char *channel_id, const char *user_id) {
    if (!store || !channel_id || !user_id) return;
    store->clearUser(channel_id, user_id);
    release_deleted_emotes();
    layout_dirty = true;
    if (selection_visible && selected_deleted()) moderation_refresh = true;
}
void app_ui_clear_channel(const char *channel_id) {
    if (!store || !channel_id) return;
    store->clearChannel(channel_id);
    release_deleted_emotes();
    layout_dirty = true;
    if (selection_visible && selected_deleted()) moderation_refresh = true;
}

void app_ui_set_status(const char *status) {
    std::snprintf(transient_status, sizeof(transient_status), "%s", status ? status : "");
    update_status();
}
void app_ui_set_network(const char *status) {
    const auto *next = status ? status : "Offline";
    if (!std::strcmp(network_status, next)) return;
    std::snprintf(network_status, sizeof(network_status), "%s", next);
    transient_status[0] = 0;
    account_refresh = true;
    update_status();
}
void app_ui_set_channel(const char *name) {
    const auto *bare = name ? (name[0] == '#' ? name + 1 : name) : "";
    char next_channel[sizeof(channel)]{};
    const auto length = strnlen(bare, 26);
    if (length > 25) return; // Never present a truncated profile identity.
    for (std::size_t i = 0; i < length; ++i)
        if (!((bare[i] >= 'a' && bare[i] <= 'z') || (bare[i] >= 'A' && bare[i] <= 'Z') ||
              (bare[i] >= '0' && bare[i] <= '9') || bare[i] == '_')) return;
    if (length) std::snprintf(next_channel, sizeof(next_channel), "#%s", bare);
    for (auto &c : next_channel) {
        if (!c) break;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    if (!std::strcmp(channel, next_channel)) return;
    const bool reopen_settings = account_visible;
    std::memcpy(channel, next_channel, sizeof(channel));
    invalidate_profile_actions();
    // A new room cannot inherit another room's scrollback or selected target.
    // Same-room reconnects return above and preserve the reading position.
    reset_chat_history();
    if (reopen_settings) settings_requested = true;
}
void app_ui_set_profile(const char *name, bool viewing_only) {
    app_ui_set_read_only(viewing_only);
    app_ui_set_channel(name);
}
const char *app_ui_channel() { return channel; }
void app_ui_set_session(bool connected, const char *login) {
    char next_name[sizeof(account_name)]{};
    std::snprintf(next_name, sizeof(next_name), "%s", connected ? login && *login ? login : "Connected" : "Not connected");
    if (authenticated == connected && !std::strcmp(account_name, next_name)) return;
    const bool changed_account = authenticated != connected || (connected && std::strcmp(account_name, next_name));
    authenticated = connected;
    std::memcpy(account_name, next_name, sizeof(account_name));
    if (changed_account) invalidate_profile_actions();
    account_refresh = true;
}
void app_ui_set_read_only(bool enabled) {
    if (read_only_profile == enabled) return;
    read_only_profile = enabled;
    invalidate_profile_actions();
}
void app_ui_set_demo(bool enabled) {
    if (demo == enabled) return;
    demo = enabled;
    if (enabled) next_demo_ms = now_ms() + 2800;
    if (!enabled && store) {
        // Synthetic rows cannot be mistaken for messages from the real channel.
        reset_chat_history();
    }
    update_status();
}
void app_ui_set_authenticated(const char *name, const char *selected_channel) {
    app_ui_set_session(true, name);
    app_ui_set_demo(false);
    app_ui_set_channel(selected_channel ? selected_channel : name);
    app_ui_hide_login();
    app_ui_set_network("Connecting chat");
}

void app_ui_set_fixture_mode(bool enabled) {
    if (fixture_mode == enabled) return;
    // Force a transition through real mode, whose existing teardown frees all
    // message/emote/identity allocations and clears every selection snapshot.
    if (enabled) app_ui_set_demo(true);
    app_ui_set_demo(false);
    fixture_mode = enabled;
    if (enabled) {
        app_ui_set_demo(true);
        app_ui_set_status("Synthetic fixture / moderation disabled");
    }
    if (fixture_badge) {
        if (enabled) lv_obj_clear_flag(fixture_badge, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(fixture_badge, LV_OBJ_FLAG_HIDDEN);
    }
    layout_dirty = true;
}

void app_ui_set_login(const char *verification_url, const char *user_code) {
    if (!screen || !verification_url || !user_code) return;
    auto *panel = new_overlay();
    login_visible = true;
    label(panel, "Connect Twitch", 14, 13, width - 28, &lv_font_montserrat_28, kText);
    label(panel, "Authorize on your phone", 14, 54, width - 28, &lv_font_montserrat_20, kMuted);
#if LV_USE_QRCODE
    auto *qr = lv_qrcode_create(panel, 160, lv_color_black(), lv_color_white());
    lv_obj_set_pos(qr, (width - 160) / 2, 92);
    if (lv_qrcode_update(qr, verification_url, std::strlen(verification_url)) != LV_RES_OK)
        lv_obj_add_flag(qr, LV_OBJ_FLAG_HIDDEN);
#endif
    auto *code = label(panel, user_code, 14, 270, width - 28, &lv_font_montserrat_28, kViolet);
    lv_obj_set_style_text_align(code, LV_TEXT_ALIGN_CENTER, 0);
    auto *url = label(panel, verification_url, 14, 314, width - 28, &lv_font_montserrat_20, kText);
    lv_label_set_long_mode(url, LV_LABEL_LONG_DOT);
    lv_obj_set_height(url, 72);
    button(panel, "Back to chat", 14, height - 70, width - 28, 56, close_event);
}
void app_ui_hide_login() { if (login_visible) close_overlay(); }
void app_ui_show_setup(const char *title, const char *instructions) {
    if (!screen) return;
    auto *panel = new_overlay();
    auto *heading = label(panel, title ? title : "Setup", 14, 18, width - 28, &lv_font_montserrat_28, kText);
    lv_label_set_long_mode(heading, LV_LABEL_LONG_DOT);
    lv_obj_set_height(heading, 80);
    auto *body = label(panel, instructions ? instructions : "", 14, 110, width - 28, &lv_font_montserrat_24, kText);
    lv_label_set_long_mode(body, LV_LABEL_LONG_DOT);
    lv_obj_set_height(body, height - 210);
    button(panel, LV_SYMBOL_LEFT "  Back to chat", 14, height - 70, width - 28, 56, close_event);
}

void app_ui_pause() {
    if (!store) return;
    store->pause();
    synchronize_anchor();
    update_status();
}
void app_ui_go_live() {
    if (!store) return;
    close_overlay();
    // Stop a preceding fling and consume the old contact so its delayed events
    // cannot immediately pause FOLLOW or select the row under the smaller pill.
    lv_anim_del(chat, nullptr);
    lv_indev_reset(nullptr, nullptr);
    for (auto *indev = lv_indev_get_next(nullptr); indev; indev = lv_indev_get_next(indev))
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) lv_indev_wait_release(indev);
    pressed_sequence = 0;
    gesture_cancelled = true;
    store->jumpLive();
    history_expired = false;
    transient_status[0] = 0;
    follow_dirty = true;
    update_status();
    // Returning live is immediate even when chat is completely idle.
    app_ui_tick();
}
void app_ui_scroll(std::int32_t delta_pixels) {
    if (!store) return;
    app_ui_pause();
    scroll_y = std::clamp<std::int32_t>(scroll_y + delta_pixels, 0, max_scroll());
    follow_dirty = true;
    ++scrolls;
    app_ui_tick();
}
void app_ui_demo_burst(unsigned count) {
    if (!store || !demo) return;
    static constexpr const char *names[] = {"mosslight", "pixelparty", "river_mod", "juniper", "orbit_fox", "sageandsea", "bytegarden", "cozy_static"};
    static constexpr const char *messages[] = {
        "The view from here is unreal.",
        "Tiny screen. Big adventure!",
        "Welcome in! Keep it kind, everyone.",
        "Can we take the long way back?",
        "Chat on your wrist is such a good idea.",
        "That golden light!",
        "Hello from the other side of the world.",
        "Enjoy the moment. We're right here."
    };
    count = std::min<unsigned>(count, 2000);
    for (unsigned i = 0; i < count; ++i) {
        char id[64], user[32];
        const auto serial = demo_serial++;
        const auto sample = static_cast<unsigned>(serial % 8);
        std::snprintf(id, sizeof(id), "demo-%llu", static_cast<unsigned long long>(serial));
        std::snprintf(user, sizeof(user), "viewer-%u", sample);
        app_ui_append("demo", id, user, names[sample], messages[sample], now_ms());
    }
}
AppUiStats app_ui_stats() {
    AppUiStats result{};
    result.ui_scale_percent = app_ui_ui_scale();
    if (!store) return result;
    result.paused = store->paused();
    result.demo = demo;
    result.fixture_mode = fixture_mode;
    result.authenticated = authenticated;
    result.read_only = read_only();
    result.login_visible = login_visible;
    result.selection_visible = selection_visible;
    result.unread = store->unread();
    result.retained = static_cast<std::uint32_t>(store->size());
    result.anchor_sequence = store->anchorSequence();
    std::int32_t top = 0;
    if (layout_count) first_visible(&top);
    result.anchor_offset = top - scroll_y;
    result.scroll_y = scroll_y;
    result.history_height = total_height;
    result.selected_sequence = store->selected() ? store->selected()->sequence : 0;
    result.appended = appended;
    result.rejected = rejected;
    result.taps = taps;
    result.scrolls = scrolls;
    result.emote_rows = emote_rows;
    result.tick_last_us = tick_duration.last;
    result.tick_max_us = tick_duration.maximum;
    result.layout_last_us = layout_duration.last;
    result.layout_max_us = layout_duration.maximum;
    result.render_last_us = render_duration.last;
    result.render_max_us = render_duration.maximum;
    result.measure_last_us = measure_duration.last;
    result.measure_max_us = measure_duration.maximum;
    result.label_updates = label_updates;
    result.text_draw_total_us = text_draw_total_us;
    result.text_draw_calls = text_draw_calls;
    result.text_draw_max_us = text_draw_max_us;
    result.sprite_cache_enabled = sprite_cache_enabled;
    result.backdrop_culling_enabled = backdrop_culling_enabled;
    result.backdrop_pixels_skipped = backdrop_pixels_skipped;
    result.backdrop_culled_draws = backdrop_culled_draws;
    result.backdrop_fallback_draws = backdrop_fallback_draws;
    result.sprite_cache_bytes = sprite_cache_bytes;
    result.sprite_cache_hits = sprite_cache_hits;
    result.sprite_cache_misses = sprite_cache_misses;
    result.sprite_cache_builds = sprite_cache_builds;
    result.sprite_cache_evictions = sprite_cache_evictions;
    result.sprite_cache_rejected = sprite_cache_rejected;
    result.sprite_cache_build_total_us = sprite_cache_build_total_us;
    result.sprite_cache_build_max_us = sprite_cache_build_max_us;
    result.author_cache_enabled = author_cache_enabled;
    result.author_cache_bytes = author_cache_bytes;
    result.author_cache_hits = author_cache_hits;
    result.author_cache_misses = author_cache_misses;
    result.author_cache_builds = author_cache_builds;
    result.author_cache_evictions = author_cache_evictions;
    result.author_cache_rejected = author_cache_rejected;
    result.author_cache_build_total_us = author_cache_build_total_us;
    result.author_cache_build_max_us = author_cache_build_max_us;
    result.backdrop_draw_total_us = backdrop_draw_duration.total;
    result.backdrop_draw_calls = backdrop_draw_duration.calls;
    result.backdrop_draw_max_us = backdrop_draw_duration.maximum;
    result.author_draw_total_us = author_draw_duration.total;
    result.author_draw_calls = author_draw_duration.calls;
    result.author_draw_max_us = author_draw_duration.maximum;
    result.author_style_total_us = author_style_duration.total;
    result.author_style_calls = author_style_duration.calls;
    result.author_style_max_us = author_style_duration.maximum;
    result.opaque_body_total_us = opaque_body_duration.total;
    result.opaque_body_calls = opaque_body_duration.calls;
    result.opaque_body_max_us = opaque_body_duration.maximum;
    result.author_blit_total_us = author_blit_duration.total;
    result.moderation_pending = moderation_pending;
    result.moderation_confirmation_visible = moderation_view == ModerationView::Confirm;
    result.moderation_request_id = pending_moderation.request_id;
    result.moderation_submitted = moderation_submitted;
    result.moderation_state = moderation_result.state;
    for (const auto &row : rows) {
        if (!row.sequence || lv_obj_has_flag(row.button, LV_OBJ_FLAG_HIDDEN)) continue;
        if (row.media) for (unsigned i = 0; i < row.media->count; ++i)
            if (row.media->visible[i] && row.media->frames[i]) ++result.visible_emote_images;
    }
    return result;
}
void app_ui_set_login_callback(void (*callback)()) { login_callback = callback; }

void app_ui_set_message_moderation_metadata(const char *channel_id, const char *message_id,
                                          const char *source_channel_id, const char *source_message_id,
                                          bool protected_target) {
    if (!store || !channel_id || !message_id) return;
    for (std::size_t i = 0; i < layout_count; ++i) {
        const auto *message = store->at(i);
        if (message->channel_id.view() != channel_id || message->message_id.view() != message_id) continue;
        if (layout[i].moderation) { heap_caps_free(layout[i].moderation); layout[i].moderation = nullptr; }
        forearm::FixedText<33> source_channel;
        forearm::FixedText<65> source_message;
        if (!source_channel_id || !source_message_id ||
            !source_channel.assignId(source_channel_id) || !source_message.assignId(source_message_id)) return;
        auto *meta = static_cast<ModerationMetadata *>(heap_caps_calloc(1, sizeof(ModerationMetadata), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!meta) return; // Missing metadata disables actions, never guesses.
        std::memcpy(meta->source_channel_id, source_channel.c_str(), source_channel.view().size() + 1);
        std::memcpy(meta->source_message_id, source_message.c_str(), source_message.view().size() + 1);
        meta->protected_target = protected_target;
        layout[i].moderation = meta;
        return;
    }
}

void app_ui_set_moderation_capabilities(const forearm::ModerationCapabilities &caps) {
    const bool profile_changed = moderation_caps.read_only != caps.read_only;
    const bool changed = moderation_caps.authenticated != caps.authenticated || moderation_caps.online != caps.online ||
        moderation_caps.role_verified != caps.role_verified || moderation_caps.can_delete != caps.can_delete ||
        moderation_caps.can_ban != caps.can_ban || profile_changed || moderation_caps.generation != caps.generation ||
        std::strcmp(moderation_caps.broadcaster_id, caps.broadcaster_id) ||
        std::strcmp(moderation_caps.moderator_id, caps.moderator_id) || std::strcmp(moderation_caps.reason, caps.reason);
    moderation_caps = caps;
    if (profile_changed) invalidate_profile_actions();
    if (changed) { moderation_refresh = true; account_refresh = true; }
}

void app_ui_set_moderation_callback(bool (*callback)(const forearm::ModerationRequest &)) {
    moderation_callback = callback;
    moderation_refresh = true;
}
void app_ui_set_moderation_login_callback(void (*callback)()) { moderation_login_callback = callback; }

void app_ui_moderation_result(const forearm::ModerationResult &result) {
    if (!moderation_pending || !pending_moderation.request_id || result.request_id != pending_moderation.request_id ||
        result.session_generation != pending_moderation.session_generation ||
        result.action != pending_moderation.action || result.state == forearm::ModerationState::Pending) return;
    moderation_result = result;
    moderation_pending = false;
    moderation_result_ready = true;
    if (result.state == forearm::ModerationState::Succeeded && result.action == forearm::ModerationAction::DeleteMessage && store) {
        store->eraseMessage(pending_moderation.channel_id, pending_moderation.message_id);
        release_deleted_emotes();
        layout_dirty = true;
    }
}

namespace {
void reflow_typography() {
    std::int32_t old_top = 0;
    const auto old_first = layout_count ? first_visible(&old_top) : 0;
    const auto old_offset = scroll_y - old_top;
    clear_sprites(); clear_author_sprites(); ++font_generation;
    if (!store) return;
    if (selection_visible) { consume_contact(); close_overlay(); }
    store->clearSelection();
    moderation_navigation = ModerationNavigation::None;
    moderation_target = {};
    selected_metadata_verified = false;
    ++modal_generation;
    total_height = 0;
    std::int32_t new_top = 0;
    for (std::size_t i = 0; i < layout_count; ++i) {
        if (i == old_first) new_top = total_height;
        if (layout[i].emotes) update_emote_metrics(*layout[i].emotes);
        if (const auto *message = store->find(layout[i].sequence))
            layout[i].height = measure_message(*message, layout[i].emotes, &layout[i].author_height);
        total_height += layout[i].height;
    }
    if (store->paused() && layout_count)
        scroll_y = new_top + std::min<std::int32_t>(old_offset, layout[old_first].height - 1);
    for (auto &row : rows) {
        row.font_generation = 0;
        lv_obj_set_pos(row.author, kSide, row_top); lv_obj_set_width(row.author, kAuthorWidth);
        lv_obj_set_style_text_line_space(row.author, line_space, 0);
        lv_obj_refresh_style(row.author, LV_PART_MAIN, LV_STYLE_TEXT_FONT);
        lv_obj_set_x(row.body, kSide); lv_obj_set_width(row.body, width - 2 * kSide);
    }
    lv_obj_set_style_text_font(follow_label, ascii_author_font, 0);
    lv_obj_set_style_text_font(empty_hint, &message_font, 0);
    lv_obj_set_style_text_line_space(empty_hint, line_space, 0);
    lv_obj_refresh_style(empty_hint, LV_PART_MAIN, LV_STYLE_TEXT_FONT);
    if (account_visible) refresh_size_preview();
    layout_dirty = follow_dirty = true;
    lv_obj_invalidate(screen);
}
} // namespace

void app_ui_set_font_fallback(const _lv_font_t *fallback) {
    custom_fallback = fallback;
    configure_scale_fonts();
    reflow_typography();
}
void app_ui_set_ui_scale(unsigned percent) {
    const auto next = nearest_scale(percent);
    if (next == scale_index) return;
    scale_index = next;
    configure_scale_fonts();
    reflow_typography();
}
unsigned app_ui_ui_scale() { return kScalePercent[scale_index]; }
void app_ui_set_scale_change_handler(void (*handler)(unsigned)) { scale_change_handler = handler; }
void app_ui_set_startup_preview_callback(void (*callback)()) {
    startup_preview_callback = callback;
    if (account_visible) account_refresh = true;
}

void app_ui_reset_perf() {
    tick_duration = {};
    layout_duration = {};
    render_duration = {};
    measure_duration = {};
    backdrop_draw_duration = {};
    author_draw_duration = {};
    author_style_duration = {};
    opaque_body_duration = {};
    author_blit_duration = {};
    label_updates = 0;
    text_draw_total_us = 0;
    text_draw_calls = 0;
    text_draw_max_us = 0;
    sprite_cache_hits = 0;
    sprite_cache_misses = 0;
    sprite_cache_builds = 0;
    sprite_cache_evictions = 0;
    sprite_cache_rejected = 0;
    sprite_cache_build_total_us = 0;
    sprite_cache_build_max_us = 0;
    author_cache_hits = author_cache_misses = author_cache_builds = 0;
    author_cache_evictions = author_cache_rejected = 0;
    author_cache_build_total_us = author_cache_build_max_us = 0;
    backdrop_pixels_skipped = 0;
    backdrop_culled_draws = 0;
    backdrop_fallback_draws = 0;
}

void app_ui_set_sprite_cache(bool enabled) {
    if (sprite_cache_enabled == enabled) return;
    sprite_cache_enabled = enabled;
    clear_sprites();
    for (auto &row : rows) if (row.body) lv_obj_invalidate(row.body);
    layout_dirty = true;
}
void app_ui_set_author_cache(bool enabled) {
    if (author_cache_enabled == enabled) return;
    author_cache_enabled = enabled;
    clear_author_sprites();
    for (auto &row : rows) if (row.author) lv_obj_invalidate(row.author);
    layout_dirty = true;
}

void app_ui_set_backdrop_culling(bool enabled) {
    if (backdrop_culling_enabled == enabled) return;
    backdrop_culling_enabled = enabled;
    if (screen) lv_obj_invalidate(screen);
}

void app_ui_set_message_badges(const char* channel_id, const char* message_id, const char* badges, const char* name_color) {
    if (!store || !channel_id || !message_id || !badges) return;
    for (std::size_t i = 0; i < layout_count; ++i) {
        const auto* message = store->at(i);
        if (message->channel_id.view() != channel_id || message->message_id.view() != message_id || message->deleted) continue;
        const auto foreground = forearm::username_color(name_color ? name_color : "", plain_author(*message));
        if (!std::strcmp(layout[i].badges, badges) && layout[i].name_color == foreground) return;
        layout[i].name_color = foreground;
        std::int32_t old_top = 0;
        const auto old_first = first_visible(&old_top);
        const auto old_offset = scroll_y - old_top;
        std::snprintf(layout[i].badges, sizeof(layout[i].badges), "%s", badges);
        const auto old_height = layout[i].height;
        layout[i].height = measure_message(*message, layout[i].emotes, &layout[i].author_height);
        const auto delta = layout[i].height - old_height;
        total_height += delta;
        if (store->paused()) {
            if (i < old_first) scroll_y += delta;
            else if (i == old_first) scroll_y = old_top + std::min<std::int32_t>(old_offset, layout[i].height - 1);
        }
        ++layout[i].revision;
        invalidate_sprite(layout[i].sequence);
        layout_dirty = true;
        return;
    }
}
