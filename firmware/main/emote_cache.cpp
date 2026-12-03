#include "emote_cache.h"
#include "catalog_gzip.h"
#include "emote_transport_policy.h"
#include "twitch_client.h"
#include "forearm/seventv_catalog.h"
#include "forearm/catalog_store.h"
#include "forearm/media_enrich.h"
#include "forearm/media_cache_policy.h"
#include "forearm/gif_frames.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

// LVGL bundles this C decoder. With LV_MEM_CUSTOM=1 its allocator wrappers use
// thread-safe libc malloc/free, not LVGL's UI-owned TLSF arena. No UI objects or
// image-decoder registration functions are touched from the asset worker.
#define LODEPNG_NO_COMPILE_CPP
extern "C" {
#include "src/extra/libs/png/lodepng.h"
}

static_assert(LV_MEM_CUSTOM == 1, "Background PNG decoding needs thread-safe custom allocation");
static_assert(LV_COLOR_DEPTH == 16, "Emote cache stores RGB565 plus alpha");

namespace {
constexpr unsigned kEntries = 64;
constexpr std::size_t kSourceLimit = 131072;
constexpr unsigned kDimensionLimit = 128;
// The room catalog can exceed 500 KiB. Allow time for both TLS setup and its
// bounded body transfer, including when the Wi-Fi receive window is small.
constexpr std::int64_t kCatalogTransferBudgetMs = 25000;
constexpr std::size_t kIdentityCatalogLimit = 4 * 1024 * 1024;
constexpr std::uint32_t kPixelBudget = 1024 * 1024;
static_assert(kPixelBudget == EmoteCacheStats{}.decoded_budget_bytes, "Report the actual decoded-pixel cap");
using State = forearm::MediaCacheState;
struct Animation {
    lv_img_dsc_t frames[32]{};
    uint32_t ends[32]{};
    unsigned count = 0;
    uint32_t duration = 0;
};
struct Entry {
    Animation* animation = nullptr;
    char id[forearm::kMediaIdBytes]{};
    lv_img_dsc_t descriptor{};
    forearm::MediaCacheSlot slot{};
    unsigned char* seeded_png = nullptr;
    std::size_t seeded_bytes = 0;
};
Entry* entries = nullptr;
std::atomic<bool> initialized{false}, initializing{false};
QueueHandle_t requests = nullptr;
StaticQueue_t request_control;
std::uint8_t request_storage[kEntries];
portMUX_TYPE cache_mux = portMUX_INITIALIZER_UNLOCKED;
EmoteCacheStats statistics{};
std::uint64_t use_stamp = 0;
forearm::EmoteTransportPolicy transport_policy;
unsigned provider(const char* id) { return !std::strncmp(id, "7tv:", 4) ? 1 : !std::strncmp(id, "emoji:", 6) ? 2 : 0; }
constexpr unsigned kCatalogEntries = 512;
struct Catalog {
    forearm::CatalogEmote items[kCatalogEntries]{};
    unsigned count = 0, skipped = 0;
    char channel[33]{};
    bool global_ready = false, channel_ready = false, channel_set = false;
    bool global_fetched = false, channel_fetched = false;
};
Catalog* catalogs[2]{};
unsigned catalog_readers[2]{};
int active_catalog = -1, building_catalog = -1;
char desired_channel[33]{};
unsigned catalog_generation = 0, building_generation = 0, catalog_phase = 0;
std::int64_t catalog_due_ms = 0, catalog_retry_after_ms = 0;
forearm::EmoteCatalogRetry catalog_retry;

std::int64_t now_ms() { return esp_timer_get_time() / 1000; }
bool valid_id(const char* id) {
    char url[256];
    return id && std::strlen(id) < forearm::kMediaIdBytes && forearm::media_url(id, url, sizeof(url));
}
enum class ContentEncoding { Unspecified, Identity, Gzip, Unsupported };
struct Download {
    unsigned char* bytes = nullptr;
    std::size_t length = 0;
    bool okay = false;
    bool deferred = false;
    unsigned retry_after_seconds = 0;
    ContentEncoding encoding = ContentEncoding::Unspecified;
};
esp_err_t header_event(esp_http_client_event_t* event) {
    if (event->event_id != HTTP_EVENT_ON_HEADER || !event->header_key || !event->header_value) return ESP_OK;
    auto* response = static_cast<Download*>(event->user_data);
    if (!strcasecmp(event->header_key, "Retry-After")) {
        response->retry_after_seconds = std::clamp(std::atoi(event->header_value), 1, 600);
    } else if (!strcasecmp(event->header_key, "Content-Encoding")) {
        if (response->encoding != ContentEncoding::Unspecified) response->encoding = ContentEncoding::Unsupported;
        else if (!strcasecmp(event->header_value, "gzip")) response->encoding = ContentEncoding::Gzip;
        else if (!strcasecmp(event->header_value, "identity")) response->encoding = ContentEncoding::Identity;
        else response->encoding = ContentEncoding::Unsupported;
    }
    return ESP_OK;
}

// Only the asset worker touches this client. Catalog HTTP first closes it, so
// no second asset/catalog TLS connection or client buffer is retained.
struct AssetTransport {
    esp_http_client_handle_t client = nullptr;
    Download* response = nullptr;
    bool server_close = false;
    bool connected = false;
} asset_transport;

esp_err_t asset_event(esp_http_client_event_t* event) {
    if (event->event_id == HTTP_EVENT_ON_CONNECTED) {
        asset_transport.connected = true;
        portENTER_CRITICAL(&cache_mux); ++statistics.transport_connections; portEXIT_CRITICAL(&cache_mux);
    } else if (event->event_id == HTTP_EVENT_DISCONNECTED || event->event_id == HTTP_EVENT_ERROR) {
        asset_transport.connected = false;
    } else if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key &&
               !strcasecmp(event->header_key, "Connection") && event->header_value &&
               forearm::emote_connection_close(event->header_value)) {
        asset_transport.server_close = true;
    }
    if (asset_transport.response) {
        auto forwarded = *event;
        forwarded.user_data = asset_transport.response;
        return header_event(&forwarded);
    }
    return ESP_OK;
}
void close_asset_transport() {
    if (asset_transport.client) {
        esp_http_client_close(asset_transport.client);
        esp_http_client_cleanup(asset_transport.client);
        asset_transport.client = nullptr;
        portENTER_CRITICAL(&cache_mux); ++statistics.transport_closes; portEXIT_CRITICAL(&cache_mux);
    }
    asset_transport.response = nullptr;
    asset_transport.connected = false;
    transport_policy.closed();
    portENTER_CRITICAL(&cache_mux); statistics.transport_retained = false; portEXIT_CRITICAL(&cache_mux);
}
bool network_ready(const TwitchStatus& network) {
    return network.wifi_connected && network.time_synchronized && !network.login_pending && !twitch_network_busy();
}
Download download(const char* id, bool animate = true) {
    Download result;
    const auto started = now_ms();
    const auto deadline = started + 12000;
    // Only an ASCII identifier is interpolated; origin/path/format/theme/size
    // are fixed. No credentials, arbitrary URLs or redirects are allowed.
    char url[256];
    if (!forearm::media_url(id, url, sizeof(url), animate)) return result;
    const auto origin = provider(id);
    // A stale keep-alive may fail before any HTTP response. One fresh GET is
    // safe in that case, within the same total deadline; partial bodies and
    // HTTP errors never receive an immediate retry.
    for (unsigned attempt = 0; attempt < 2 && now_ms() < deadline; ++attempt) {
        while (attempt && now_ms() < deadline && network_ready(twitch_status()) &&
               !transport_policy.eligible(origin, now_ms(), true))
            vTaskDelay(pdMS_TO_TICKS(forearm::EmoteTransportPolicy::kPollMs));
        const bool ready = network_ready(twitch_status());
        if (!ready || now_ms() >= deadline) {
            result.deferred = !ready && attempt == 0;
            close_asset_transport();
            break;
        }
        const bool reused = asset_transport.client && transport_policy.can_reuse(origin, now_ms(), ready);
        if (!reused) close_asset_transport();
        if (!asset_transport.client) {
            esp_http_client_config_t config{};
            config.url = url;
            config.timeout_ms = 6000;
            config.crt_bundle_attach = esp_crt_bundle_attach;
            config.disable_auto_redirect = true;
            config.buffer_size = 1024;
            config.buffer_size_tx = 512;
            config.event_handler = asset_event;
            config.user_agent = "ForearmChat/0.6";
            asset_transport.client = esp_http_client_init(&config);
            if (!asset_transport.client) break;
        } else if (esp_http_client_set_url(asset_transport.client, url) != ESP_OK) {
            close_asset_transport(); break;
        }
        auto client = asset_transport.client;
        asset_transport.response = &result;
        asset_transport.server_close = false;
        transport_policy.started(now_ms());
        esp_http_client_set_timeout_ms(client, std::clamp<std::int64_t>(deadline - now_ms(), 1, 6000));
        const auto opening = now_ms();
        const bool opened = esp_http_client_open(client, 0) == ESP_OK;
        const auto open_ms = static_cast<std::uint32_t>(now_ms() - opening);
        portENTER_CRITICAL(&cache_mux);
        statistics.last_open_ms = open_ms;
        statistics.max_open_ms = std::max(statistics.max_open_ms, open_ms);
        if (reused && opened) ++statistics.transport_reuses;
        portEXIT_CRITICAL(&cache_mux);
        int status = -1;
        if (opened) {
            esp_http_client_set_timeout_ms(client, std::clamp<std::int64_t>(deadline - now_ms(), 1, 6000));
            const auto content_length = esp_http_client_fetch_headers(client);
            status = esp_http_client_get_status_code(client);
            portENTER_CRITICAL(&cache_mux); ++statistics.downloads; portEXIT_CRITICAL(&cache_mux);
            if (status == 429) result.retry_after_seconds = std::max(result.retry_after_seconds, 60u);
            if (status == 200 && content_length >= -1 && content_length <= static_cast<std::int64_t>(kSourceLimit)) {
                result.bytes = static_cast<unsigned char*>(heap_caps_malloc(kSourceLimit, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (result.bytes) {
                    bool complete = false;
                    while (result.length < kSourceLimit && now_ms() < deadline) {
                        esp_http_client_set_timeout_ms(client, std::clamp<std::int64_t>(deadline - now_ms(), 1, 6000));
                        const auto got = esp_http_client_read(client,
                            reinterpret_cast<char*>(result.bytes + result.length),
                            std::min<std::size_t>(1024, kSourceLimit - result.length));
                        if (got < 0) break;
                        if (got > 0) result.length += got;
                        if (esp_http_client_is_complete_data_received(client)) { complete = true; break; }
                        if (!got) break;
                        // EventSub/auth have higher priority on this core.
                        vTaskDelay(pdMS_TO_TICKS(1));
                    }
                    result.okay = complete && result.length >= 33 && now_ms() <= deadline;
                }
            }
        }
        asset_transport.response = nullptr; // No callback can retain this stack object.
        const bool reusable = result.okay && !result.retry_after_seconds &&
            !asset_transport.server_close && asset_transport.connected;
        transport_policy.completed(origin, now_ms(), reusable);
        if (!reusable) close_asset_transport();
        else { portENTER_CRITICAL(&cache_mux); statistics.transport_retained = true; portEXIT_CRITICAL(&cache_mux); }
        if (result.okay || !reused || status > 0 || result.length || result.retry_after_seconds) break;
    }
    portENTER_CRITICAL(&cache_mux);
    statistics.last_download_ms = static_cast<std::uint32_t>(now_ms() - started);
    statistics.max_download_ms = std::max(statistics.max_download_ms, statistics.last_download_ms);
    portEXIT_CRITICAL(&cache_mux);
    return result;
}

// Caller owns cache_mux. Ready entries with zero leases have already had their
// LVGL decoder retired by the UI owner. Never free heap memory inside the lock.
struct RetiredMemory {
    const std::uint8_t* pixels = nullptr;
    unsigned char* seed = nullptr;
};
void free_retired(RetiredMemory memory) {
    heap_caps_free(const_cast<std::uint8_t*>(memory.pixels));
    heap_caps_free(memory.seed);
}
RetiredMemory retire_locked(Entry& entry) {
    const RetiredMemory memory{entry.descriptor.data, entry.seeded_png};
    if (entry.slot.state == State::Ready) {
        statistics.decoded_bytes -= entry.descriptor.data_size;
        --statistics.ready; ++statistics.evicted; ++statistics.generation;
    }
    entry.animation = nullptr;
    entry.descriptor = {};
    entry.seeded_png = nullptr;
    entry.seeded_bytes = 0;
    entry.slot = {};
    entry.id[0] = 0;
    return memory;
}
bool reserve_pixels(std::uint32_t bytes) {
    for (;;) {
        portENTER_CRITICAL(&cache_mux);
        const bool fits = statistics.decoded_bytes + bytes <= kPixelBudget;
        const auto victim = fits ? -1 : forearm::media_cache_victim(kEntries,
            [](unsigned i) -> const forearm::MediaCacheSlot& { return entries[i].slot; }, true);
        const auto retired = victim >= 0 ? retire_locked(entries[victim]) : RetiredMemory{};
        portEXIT_CRITICAL(&cache_mux);
        free_retired(retired);
        if (fits) return true;
        if (victim < 0) return false; // All remaining assets are leased.
    }
}
bool decode_png(Entry& entry, const Download& source) {
    constexpr unsigned char signature[] = {137,80,78,71,13,10,26,10};
    if (!source.okay || source.length > 32768 || source.length < 33 || std::memcmp(source.bytes, signature, sizeof(signature))) return false;
    LodePNGState state;
    lodepng_state_init(&state);
    state.info_raw.colortype = LCT_RGBA;
    state.info_raw.bitdepth = 8;
    state.decoder.zlibsettings.max_output_size = kDimensionLimit * kDimensionLimit * 8 + 2048;
#ifdef LODEPNG_COMPILE_ANCILLARY_CHUNKS
    state.decoder.read_text_chunks = 0;
    state.decoder.remember_unknown_chunks = 0;
    state.decoder.max_text_size = 4096;
    state.decoder.max_icc_size = 4096;
#endif
    unsigned width = 0, height = 0;
    unsigned char* rgba = nullptr;
    auto error = lodepng_inspect(&width, &height, &state, source.bytes, source.length);
    if (!error && width && height && width <= kDimensionLimit && height <= kDimensionLimit) {
        error = lodepng_decode(&rgba, &width, &height, &state, source.bytes, source.length);
    } else error = 1;
    lodepng_state_cleanup(&state);
    if (error || !rgba || !width || !height || width > kDimensionLimit || height > kDimensionLimit) {
        lv_mem_free(rgba);
        return false;
    }
    unsigned output_width = 0, output_height = 0;
    forearm::media_dimensions(width, height, output_width, output_height);
    const std::uint32_t bytes = output_width * output_height * 3;
    const bool fits = reserve_pixels(bytes);
    auto* output = fits ? static_cast<std::uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    if (!output) { lv_mem_free(rgba); return false; }
    for (unsigned y = 0; y < output_height; ++y) for (unsigned x = 0; x < output_width; ++x) {
        const auto i = y * output_width + x;
        const auto source_x = std::min(width - 1, (x * width + output_width / 2) / output_width);
        const auto source_y = std::min(height - 1, (y * height + output_height / 2) / output_height);
        const auto* pixel = rgba + (source_y * width + source_x) * 4;
        std::uint16_t rgb = (static_cast<std::uint16_t>(pixel[0] >> 3) << 11) |
                            (static_cast<std::uint16_t>(pixel[1] >> 2) << 5) |
                            static_cast<std::uint16_t>(pixel[2] >> 3);
#if LV_COLOR_16_SWAP
        rgb = (rgb >> 8) | (rgb << 8);
#endif
        output[i * 3] = rgb & 255;
        output[i * 3 + 1] = rgb >> 8;
        output[i * 3 + 2] = pixel[3];
    }
    lv_mem_free(rgba);
    entry.descriptor.header.always_zero = 0;
    entry.descriptor.header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
    entry.descriptor.header.w = output_width;
    entry.descriptor.header.h = output_height;
    entry.descriptor.data_size = bytes;
    entry.descriptor.data = output;
    portENTER_CRITICAL(&cache_mux);
    ++statistics.ready; ++statistics.generation;
    statistics.bytes += source.length; statistics.decoded_bytes += bytes;
    entry.slot.used = ++use_stamp;
    entry.slot.state = State::Ready;
    portEXIT_CRITICAL(&cache_mux);
    return true;
}

bool decode_animation(Entry &entry, const Download &source) {
    auto *workspace = static_cast<forearm::GifWorkspace *>(
        heap_caps_malloc(sizeof(forearm::GifWorkspace), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!workspace)
        return false;
    new (workspace) forearm::GifWorkspace();
    // Validate the entire bounded stream before allocating published frame pixels.
    unsigned frames = 0, width = 0, height = 0;
    uint32_t duration = 0;
    bool valid = forearm::gif_frames(source.bytes, source.length, *workspace,
                                     [&](const uint8_t *, unsigned w, unsigned h, unsigned delay, unsigned) {
                                         width = w;
                                         height = h;
                                         ++frames;
                                         duration += delay;
                                         vTaskDelay(1);
                                         return duration <= 30000;
                                     });
    if (!valid || !frames) {
        heap_caps_free(workspace);
        return false;
    }
    // Group source frames uniformly, retaining each group's complete time span.
    const unsigned stored = std::min(frames, 32u);
    unsigned ow = 0, oh = 0;
    if (!forearm::animation_dimensions(width, height, stored, ow, oh)) {
        heap_caps_free(workspace);
        return false;
    }
    const unsigned stride = ow * oh * 3, bytes = stride * stored;
    auto *pixels = reserve_pixels(bytes)
                       ? static_cast<uint8_t *>(heap_caps_malloc(((bytes + 7u) & ~7u) + sizeof(Animation),
                                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT))
                       : nullptr;
    auto *anim = pixels ? reinterpret_cast<Animation *>(pixels + ((bytes + 7u) & ~7u)) : nullptr;
    if (!pixels || !anim) {
        heap_caps_free(pixels);
        heap_caps_free(workspace);
        return false;
    }
    new (anim) Animation();
    unsigned previous = 32;
    uint32_t clock = 0;
    valid = forearm::gif_frames(source.bytes, source.length, *workspace,
                                [&](const uint8_t *rgba, unsigned w, unsigned h, unsigned delay, unsigned index) {
                                    unsigned slot = index * stored / frames;
                                    if (slot != previous) {
                                        auto *output = pixels + slot * stride;
                                        for (unsigned y = 0; y < oh; ++y)
                                            for (unsigned x = 0; x < ow; ++x) {
                                                const auto *p = rgba + ((y * h / oh) * w + x * w / ow) * 4;
                                                uint16_t c = ((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3);
#if LV_COLOR_16_SWAP
                                                c = (c >> 8) | (c << 8);
#endif
                                                unsigned at = (y * ow + x) * 3;
                                                output[at] = c & 255;
                                                output[at + 1] = c >> 8;
                                                output[at + 2] = p[3];
                                            }
                                        auto &d = anim->frames[slot];
                                        d.header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
                                        d.header.w = ow;
                                        d.header.h = oh;
                                        d.data_size = stride;
                                        d.data = output;
                                        previous = slot;
                                    }
                                    clock += delay;
                                    anim->ends[slot] = clock;
                                    vTaskDelay(1);
                                    return true;
                                });
    heap_caps_free(workspace);
    if (!valid) {
        heap_caps_free(pixels);
        return false;
    }
    anim->count = stored;
    anim->duration = duration;
    entry.animation = anim;
    entry.descriptor = anim->frames[0];
    entry.descriptor.data_size = bytes;
    portENTER_CRITICAL(&cache_mux);
    ++statistics.ready;
    ++statistics.generation;
    statistics.bytes += source.length;
    statistics.decoded_bytes += bytes;
    entry.slot.used = ++use_stamp;
    entry.slot.state = State::Ready;
    portEXIT_CRITICAL(&cache_mux);
    return true;
}
bool decode(Entry &entry, const Download &source) {
    if (source.okay && source.length >= 6 && !std::memcmp(source.bytes, "GIF", 3))
        return decode_animation(entry, source);
    return decode_png(entry, source);
}

void add_catalog_emote(void* context, const forearm::CatalogEmote& emote) {
    auto& catalog = *static_cast<Catalog*>(context);
    if (!forearm::catalog_add(catalog.items, catalog.count, kCatalogEntries, emote)) ++catalog.skipped;
}

bool parse_compressed_catalog(const unsigned char* compressed, std::size_t bytes,
                              forearm::SevenTvCatalogReader& parser, std::uint32_t& expanded_bytes) {
    forearm::CatalogGzipEnvelope envelope{};
    if (!forearm::parse_catalog_gzip(compressed, bytes, envelope) || !envelope.decoded_size) return false;
    LodePNGDecompressSettings settings = lodepng_default_decompress_settings;
    settings.max_output_size = envelope.decoded_size;
    unsigned char* decoded = nullptr;
    std::size_t size = 0;
    const auto error = lodepng_inflate(&decoded, &size, envelope.deflate, envelope.deflate_size, &settings);
    expanded_bytes = size;
    const bool okay = !error && decoded && size == envelope.decoded_size &&
                      forearm::verify_catalog_gzip(envelope, decoded, size, lodepng_crc32(decoded, size)) &&
                      parser.feed(reinterpret_cast<const char*>(decoded), size);
    lv_mem_free(decoded);
    return okay;
}

bool fetch_catalog(Catalog& catalog, bool global, bool* has_channel_set = nullptr) {
    close_asset_transport();
    // If a provider's compressed representation exceeds the decode allocation
    // bounds, its later attempts can still use the streaming identity path.
    static bool global_identity = false, room_identity = false;
    static char identity_room[sizeof(catalog.channel)]{};
    if (!global && std::strcmp(identity_room, catalog.channel)) {
        std::strcpy(identity_room, catalog.channel);
        room_identity = false;
    }
    bool& prefer_identity = global ? global_identity : room_identity;
    const auto started = now_ms();
    const auto deadline = started + kCatalogTransferBudgetMs;
    struct Activity {
        std::int64_t started;
        std::uint32_t received = 0, expanded = 0;
        bool gzip = false, okay = false;
        explicit Activity(std::int64_t now) : started(now) {
            portENTER_CRITICAL(&cache_mux); statistics.catalog_active = true; portEXIT_CRITICAL(&cache_mux);
        }
        ~Activity() {
            const auto elapsed = static_cast<std::uint32_t>(now_ms() - started);
            portENTER_CRITICAL(&cache_mux);
            statistics.catalog_active = false;
            statistics.last_catalog_ms = elapsed;
            statistics.max_catalog_ms = std::max(statistics.max_catalog_ms, elapsed);
            statistics.last_catalog_wire_bytes = received;
            statistics.last_catalog_json_bytes = expanded;
            if (gzip && okay) ++statistics.catalog_gzip_successes;
            portEXIT_CRITICAL(&cache_mux);
        }
    } activity(started);
    if (has_channel_set) *has_channel_set = false;
    char url[128];
    if (global) std::strcpy(url, "https://7tv.io/v3/emote-sets/global");
    else std::snprintf(url, sizeof(url), "https://7tv.io/v3/users/twitch/%s", catalog.channel);
    Download headers;
    esp_http_client_config_t config{};
    config.url = url; config.timeout_ms = 4000; config.crt_bundle_attach = esp_crt_bundle_attach;
    config.disable_auto_redirect = true; config.buffer_size = 1024; config.buffer_size_tx = 512;
    config.event_handler = header_event; config.user_data = &headers; config.user_agent = "ForearmChat/0.6";
    auto client = esp_http_client_init(&config);
    if (!client) return false;
    esp_http_client_set_header(client, "Accept-Encoding", prefer_identity ? "identity" : "gzip");
    bool okay = false;
    portENTER_CRITICAL(&cache_mux); ++statistics.catalog_fetches; portEXIT_CRITICAL(&cache_mux);
    if (esp_http_client_open(client, 0) == ESP_OK && now_ms() < deadline) {
        esp_http_client_set_timeout_ms(client, std::clamp<std::int64_t>(deadline - now_ms(), 1, 4000));
        const auto content_length = esp_http_client_fetch_headers(client);
        const auto status = esp_http_client_get_status_code(client);
        const bool gzip = headers.encoding == ContentEncoding::Gzip;
        const auto wire_limit = gzip ? forearm::kCatalogGzipMaxCompressed : kIdentityCatalogLimit;
        activity.gzip = gzip;
        if (!global && status == 404 && now_ms() < deadline) okay = true; // No 7TV account: globals still work.
        if (status == 200 && (headers.encoding == ContentEncoding::Unsupported ||
                              content_length > static_cast<std::int64_t>(wire_limit)))
            prefer_identity = true;
        if (status == 200 && headers.encoding != ContentEncoding::Unsupported && content_length >= -1 &&
            content_length <= static_cast<std::int64_t>(wire_limit) && now_ms() < deadline) {
            forearm::SevenTvCatalogReader parser(add_catalog_emote, &catalog, global);
            const auto capacity = content_length > 0 ? static_cast<std::size_t>(content_length) : wire_limit;
            auto* compressed = gzip ? static_cast<unsigned char*>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
            char chunk[1024];
            bool complete = false, valid = !gzip || compressed;
            if (!valid) prefer_identity = true;
            while (valid && now_ms() < deadline) {
                esp_http_client_set_timeout_ms(client, std::clamp<std::int64_t>(deadline - now_ms(), 1, 4000));
                const auto got = esp_http_client_read(client, chunk, sizeof(chunk));
                if (got < 0) break;
                if (got > 0) {
                    const auto offset = activity.received;
                    activity.received += got;
                    if (gzip) {
                        valid = activity.received <= capacity;
                        if (valid) std::memcpy(compressed + offset, chunk, got);
                        else prefer_identity = true;
                    } else {
                        activity.expanded = activity.received;
                        valid = parser.feed(chunk, got);
                    }
                }
                if (esp_http_client_is_complete_data_received(client)) { complete = true; break; }
                if (!got) break;
                vTaskDelay(pdMS_TO_TICKS(1));
            }
            if (gzip && complete && valid) {
                valid = parse_compressed_catalog(compressed, activity.received, parser, activity.expanded);
                if (!valid) prefer_identity = true;
            }
            heap_caps_free(compressed);
            okay = complete && valid && now_ms() <= deadline && parser.finish();
            if (okay && has_channel_set) *has_channel_set = parser.has_channel_set();
        }
        if (status == 429 || headers.retry_after_seconds)
            catalog_retry_after_ms = now_ms() + std::max(headers.retry_after_seconds, 60u) * 1000LL;
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    activity.okay = okay;
    if (!okay) { portENTER_CRITICAL(&cache_mux); ++statistics.catalog_failures; portEXIT_CRITICAL(&cache_mux); }
    return okay;
}

// Caller holds cache_mux. Keep the old catalog authoritative on failure and
// back off the whole transaction; a valid empty channel set counts as success.
void schedule_catalog_refresh(bool complete) {
    const auto delay = catalog_retry.complete(complete);
    catalog_due_ms = now_ms() + delay;
    statistics.catalog_consecutive_failures = catalog_retry.failures();
    statistics.catalog_retry_delay_ms = static_cast<std::uint32_t>(delay);
}

void catalog_step(const TwitchStatus& network) {
    // The validated room is enough for public catalog fetches. Requiring an
    // active chat socket would defeat initial catalog prewarming in Twitch.
    if (!network.wifi_connected || !network.time_synchronized || !network.authenticated ||
        !*network.broadcaster_id || network.login_pending || twitch_network_busy() || now_ms() < catalog_retry_after_ms) return;
    unsigned generation = 0; char channel[33];
    portENTER_CRITICAL(&cache_mux);
    generation = catalog_generation; std::strcpy(channel, desired_channel);
    if (building_catalog >= 0 && generation != building_generation) { building_catalog = -1; catalog_phase = 0; catalog_due_ms = 0; }
    if (building_catalog < 0 && now_ms() >= catalog_due_ms) {
        const int slot = active_catalog == 0 ? 1 : 0;
        if (!catalog_readers[slot]) { building_catalog = slot; building_generation = generation; catalog_phase = 1; }
    }
    const auto slot = building_catalog; const auto phase = catalog_phase;
    const auto previous_slot = active_catalog;
    portEXIT_CRITICAL(&cache_mux);
    if (slot < 0) return;
    auto& catalog = *catalogs[slot];
    // Only this worker publishes catalog buffers. The other, active buffer is
    // immutable throughout both HTTP phases, including while UI readers pin it.
    const auto* previous = previous_slot >= 0 ? catalogs[previous_slot] : nullptr;
    if (phase == 1) {
        catalog.count = catalog.skipped = 0; std::strcpy(catalog.channel, channel);
        catalog.global_fetched = catalog.global_ready = fetch_catalog(catalog, true);
        if (!catalog.global_ready) {
            catalog.count = 0; // Never publish a partial/malformed document.
            // Globals are safe across room changes; channel aliases are not.
            if (previous && forearm::catalog_retain_provider(catalog.global_fetched, previous->global_ready, true)) {
                catalog.global_ready = forearm::catalog_append_provider(catalog.items, catalog.count,
                    kCatalogEntries, previous->items, previous->count, true);
            }
        }
        catalog.channel_ready = catalog.channel_set = false;
        catalog.channel_fetched = false;
        catalog_phase = 2;
        return; // Assets get a turn before the second bounded HTTP request.
    }
    const auto before_channel = catalog.count;
    if (*catalog.channel) catalog.channel_fetched = catalog.channel_ready = fetch_catalog(catalog, false, &catalog.channel_set);
    else catalog.channel_fetched = catalog.channel_ready = true;
    if (!catalog.channel_ready) {
        // Channel aliases append after immutable globals. Roll back only that
        // response on malformed JSON/transport failure; globals stay usable.
        catalog.count = before_channel; catalog.channel_set = false;
    }
    bool retain_previous = false;
    bool retained_channel = false;
    if (previous && forearm::catalog_retain_provider(catalog.channel_fetched,
            previous->channel_ready, !std::strcmp(previous->channel, catalog.channel))) {
        if (forearm::catalog_append_provider(catalog.items, catalog.count,
                kCatalogEntries, previous->items, previous->count, false)) {
            catalog.channel_ready = true; catalog.channel_set = previous->channel_set;
            retained_channel = true;
        } else retain_previous = true;
    }
    if (retain_previous) {
        // If a larger refreshed global set would displace validated channel
        // aliases, keep the complete previous snapshot and retry the transaction.
        portENTER_CRITICAL(&cache_mux);
        ++statistics.catalog_retained;
        if (generation == catalog_generation) {
            statistics.catalog_ready = previous->global_ready || previous->channel_ready;
            statistics.catalog_channel_matched = previous->channel_ready && previous->channel_set && *previous->channel;
            schedule_catalog_refresh(false);
        } else catalog_due_ms = 0;
        building_catalog = -1; catalog_phase = 0;
        portEXIT_CRITICAL(&cache_mux);
        return;
    }
    std::sort(catalog.items, catalog.items + catalog.count,
        [](const forearm::CatalogEmote& a, const forearm::CatalogEmote& b) { return std::strcmp(a.name, b.name) < 0; });
    unsigned global_count = 0;
    for (unsigned i = 0; i < catalog.count; ++i) if (catalog.items[i].global) ++global_count;
    portENTER_CRITICAL(&cache_mux);
    if (generation == catalog_generation) {
        active_catalog = slot;
        ++statistics.catalog_generation;
        if ((!catalog.global_fetched && catalog.global_ready) || retained_channel) ++statistics.catalog_retained;
        statistics.catalog_entries = catalog.count; statistics.catalog_global_entries = global_count;
        statistics.catalog_channel_entries = catalog.count - global_count;
        statistics.catalog_ready = catalog.global_ready || catalog.channel_ready;
        statistics.catalog_channel_matched = catalog.channel_ready && catalog.channel_set && *catalog.channel;
        statistics.catalog_truncated += catalog.skipped;
        schedule_catalog_refresh(catalog.global_fetched && catalog.channel_fetched);
    } else catalog_due_ms = 0;
    building_catalog = -1; catalog_phase = 0;
    portEXIT_CRITICAL(&cache_mux);
}

// One bounded pass rotates blocked entries without sleeping behind each one.
// A diagnostic seed or another provider can therefore bypass a rate-limited
// item. UI arrivals cannot extend this pass indefinitely.
bool take_request(std::uint8_t& slot, bool ready) {
    if (xQueueReceive(requests, &slot, pdMS_TO_TICKS(forearm::EmoteTransportPolicy::kPollMs)) != pdTRUE) return false;
    const auto count = std::min<unsigned>(kEntries, uxQueueMessagesWaiting(requests) + 1);
    for (unsigned checked = 0; checked < count; ++checked) {
        if (slot < kEntries) {
            portENTER_CRITICAL(&cache_mux);
            const auto& entry = entries[slot];
            const bool waiting = entry.slot.state == State::Waiting;
            const bool eligible = waiting && transport_policy.eligible(provider(entry.id), now_ms(), ready,
                entry.seeded_png != nullptr);
            portEXIT_CRITICAL(&cache_mux);
            if (eligible) return true;
            if (waiting && xQueueSend(requests, &slot, 0) != pdTRUE) {
                portENTER_CRITICAL(&cache_mux);
                entries[slot].slot.state = State::Failed;
                entries[slot].slot.retry_at_ms = now_ms() + 1000;
                ++statistics.rejected;
                portEXIT_CRITICAL(&cache_mux);
            }
        }
        if (checked + 1 == count || xQueueReceive(requests, &slot, 0) != pdTRUE) break;
    }
    vTaskDelay(pdMS_TO_TICKS(forearm::EmoteTransportPolicy::kPollMs));
    return false;
}

void worker(void*) {
    portENTER_CRITICAL(&cache_mux); statistics.worker_running = true; portEXIT_CRITICAL(&cache_mux);
    std::int64_t next_catalog_turn_ms = 0;
    for (;;) {
        const auto stack_free = uxTaskGetStackHighWaterMark(nullptr);
        portENTER_CRITICAL(&cache_mux); statistics.worker_stack_free = stack_free; portEXIT_CRITICAL(&cache_mux);
        const auto network = twitch_status();
        const bool ready = network_ready(network);
        if (transport_policy.must_close(now_ms(), ready)) close_asset_transport();
        // A busy asset queue must not starve the first catalog or its refresh.
        // One bounded HTTP phase per turn leaves asset work between phases.
        if (transport_policy.catalog_turn_due(now_ms(), next_catalog_turn_ms, uxQueueMessagesWaiting(requests) != 0)) {
            catalog_step(network);
            next_catalog_turn_ms = now_ms() + 2000;
        }
        std::uint8_t slot = 0;
        if (!take_request(slot, network_ready(twitch_status()))) {
            // Retry recent demand even if chat is quiet. UI keeps viewport
            // demand alive; old offscreen messages cannot monopolize retries.
            int retry = -1;
            const auto now = now_ms();
            portENTER_CRITICAL(&cache_mux);
            for (unsigned i = 0; i < kEntries; ++i) {
                if (!forearm::media_cache_retry_due(entries[i].slot, now)) continue;
                entries[i].slot.state = State::Waiting; retry = i; break;
            }
            portEXIT_CRITICAL(&cache_mux);
            if (retry >= 0) {
                const auto item = static_cast<std::uint8_t>(retry);
                if (xQueueSend(requests, &item, 0) != pdTRUE) {
                    portENTER_CRITICAL(&cache_mux);
                    entries[retry].slot.state = State::Failed;
                    entries[retry].slot.retry_at_ms = now + 1000;
                    ++statistics.rejected;
                    portEXIT_CRITICAL(&cache_mux);
                }
            }
            continue;
        }
        auto& entry = entries[slot];
        portENTER_CRITICAL(&cache_mux);
        const bool waiting = entry.slot.state == State::Waiting;
        portEXIT_CRITICAL(&cache_mux);
        if (!waiting) continue;
        Download source;
        char asset_id[forearm::kMediaIdBytes];
        portENTER_CRITICAL(&cache_mux);
        entry.slot.state = State::Downloading;
        std::memcpy(asset_id, entry.id, sizeof(asset_id));
        source.bytes = entry.seeded_png; source.length = entry.seeded_bytes;
        entry.seeded_png = nullptr; entry.seeded_bytes = 0;
        portEXIT_CRITICAL(&cache_mux);
        const bool has_seed = source.bytes != nullptr;
        if (has_seed) source.okay = true;
        else source = download(asset_id);
        // Twitch may start work between dequeue and the HTTP start. Requeue
        // without charging a failure or the asset's long retry backoff.
        if (source.deferred) {
            portENTER_CRITICAL(&cache_mux);
            entry.slot.state = State::Waiting;
            portEXIT_CRITICAL(&cache_mux);
            if (xQueueSend(requests, &slot, 0) != pdTRUE) {
                portENTER_CRITICAL(&cache_mux);
                entry.slot.state = State::Failed;
                entry.slot.retry_at_ms = now_ms() + forearm::EmoteTransportPolicy::kPollMs;
                ++statistics.rejected;
                portEXIT_CRITICAL(&cache_mux);
            }
            continue;
        }
        portENTER_CRITICAL(&cache_mux);
        if (entry.slot.attempts < 3) ++entry.slot.attempts;
        portEXIT_CRITICAL(&cache_mux);
        bool okay = decode(entry, source);
        heap_caps_free(source.bytes);
        if (!okay && !has_seed) close_asset_transport();
        const auto origin = provider(asset_id);
        const bool supports_poster = origin == 0 || (origin == 1 && std::strstr(asset_id, ":a"));
        if (!okay && !has_seed && supports_poster && !source.retry_after_seconds) {
            // A failed animation gets one static fallback. Poll priority while
            // waiting for the same start-spacing rule used by queued assets.
            while (network_ready(twitch_status()) &&
                   !transport_policy.eligible(origin, now_ms(), true))
                vTaskDelay(pdMS_TO_TICKS(forearm::EmoteTransportPolicy::kPollMs));
            if (network_ready(twitch_status())) {
                auto poster = download(asset_id, false);
                okay = decode_png(entry, poster);
                source.retry_after_seconds = poster.retry_after_seconds;
                heap_caps_free(poster.bytes);
                if (!okay) close_asset_transport();
            }
        }
        if (!okay) {
            portENTER_CRITICAL(&cache_mux);
            entry.slot.retry_at_ms = now_ms() + forearm::media_cache_retry_delay(entry.slot.attempts);
            entry.slot.state = State::Failed;
            ++statistics.failed;
            portEXIT_CRITICAL(&cache_mux);
        }
        if (source.retry_after_seconds) transport_policy.rate_limited(origin, now_ms(), source.retry_after_seconds);
        // Seeds spend no network pacing budget. Real requests were paced at
        // their start, so decode time and TLS setup do not add a second delay.
    }
}
} // namespace

bool emote_cache_init() {
    if (initialized.load(std::memory_order_acquire)) return true;
    if (initializing.exchange(true)) return false;
    entries = static_cast<Entry*>(heap_caps_malloc(sizeof(Entry) * kEntries, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    for (unsigned i = 0; entries && i < kEntries; ++i) new (entries + i) Entry();
    for (auto& catalog : catalogs) {
        auto* memory = heap_caps_malloc(sizeof(Catalog), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        catalog = memory ? new (memory) Catalog() : nullptr;
    }
    requests = xQueueCreateStatic(kEntries, sizeof(std::uint8_t), request_storage, &request_control);
    if (entries && catalogs[0] && catalogs[1] && requests && xTaskCreatePinnedToCore(worker, "emote-cache", 12288, nullptr, 2, nullptr, 0) == pdPASS) {
        initialized.store(true, std::memory_order_release); initializing.store(false); return true;
    }
    if (requests) vQueueDelete(requests);
    requests = nullptr; heap_caps_free(entries); entries = nullptr;
    heap_caps_free(catalogs[0]); heap_caps_free(catalogs[1]); catalogs[0] = catalogs[1] = nullptr;
    initializing.store(false);
    return false;
}
bool emote_cache_request(const char* id) {
    if (!initialized.load(std::memory_order_acquire) || !valid_id(id)) {
        portENTER_CRITICAL(&cache_mux); ++statistics.rejected; portEXIT_CRITICAL(&cache_mux);
        return false;
    }
    const auto now = now_ms();
    int chosen = -1;
    bool matched = false, already = false;
    RetiredMemory retired;
    portENTER_CRITICAL(&cache_mux);
    for (unsigned i = 0; i < kEntries; ++i) {
        auto& entry = entries[i];
        if (entry.slot.state == State::Empty || std::strcmp(entry.id, id)) continue;
        matched = true;
        entry.slot.wanted_until_ms = now + 60000;
        entry.slot.used = ++use_stamp;
        already = entry.slot.state != State::Failed;
        if (forearm::media_cache_retry_due(entry.slot, now)) chosen = i;
        break;
    }
    if (!matched) chosen = forearm::media_cache_victim(kEntries,
        [](unsigned i) -> const forearm::MediaCacheSlot& { return entries[i].slot; });
    if (!already && chosen >= 0) {
        auto& entry = entries[chosen];
        if (!matched) {
            retired = retire_locked(entry);
            std::memcpy(entry.id, id, std::strlen(id) + 1);
            entry.slot.used = ++use_stamp;
            entry.slot.wanted_until_ms = now + 60000;
            ++statistics.requested;
        }
        entry.slot.state = State::Waiting;
    }
    if (!already && chosen < 0 && !matched) ++statistics.rejected;
    portEXIT_CRITICAL(&cache_mux);
    free_retired(retired);
    if (already) return true;
    if (chosen < 0) return false;
    const auto slot = static_cast<std::uint8_t>(chosen);
    if (xQueueSend(requests, &slot, 0) == pdTRUE) return true;
    portENTER_CRITICAL(&cache_mux);
    entries[chosen].slot.state = State::Failed;
    entries[chosen].slot.retry_at_ms = now + 1000;
    ++statistics.rejected;
    portEXIT_CRITICAL(&cache_mux);
    return false;
}
bool emote_cache_dimensions(const char* id, unsigned& width, unsigned& height) {
    width = height = 0;
    if (!initialized.load(std::memory_order_acquire) || !valid_id(id)) return false;
    bool found = false;
    portENTER_CRITICAL(&cache_mux);
    for (unsigned i = 0; i < kEntries; ++i) {
        const auto& entry = entries[i];
        if (entry.slot.state != State::Ready || std::strcmp(entry.id, id)) continue;
        width = entry.descriptor.header.w; height = entry.descriptor.header.h;
        found = true; break;
    }
    portEXIT_CRITICAL(&cache_mux);
    return found;
}
const lv_img_dsc_t* emote_cache_acquire(const char* id) {
    if (!initialized.load(std::memory_order_acquire) || !valid_id(id)) return nullptr;
    const lv_img_dsc_t* image = nullptr;
    portENTER_CRITICAL(&cache_mux);
    for (unsigned i = 0; i < kEntries; ++i) {
        auto& entry = entries[i];
        if (entry.slot.state != State::Ready || std::strcmp(entry.id, id)) continue;
        if (forearm::media_cache_pin(entry.slot, ++use_stamp)) {
            image = &entry.descriptor; ++statistics.pinned;
        }
        break;
    }
    portEXIT_CRITICAL(&cache_mux);
    return image;
}
bool emote_cache_matches(const char* id, const lv_img_dsc_t* leased) {
    if (!initialized.load(std::memory_order_acquire) || !id || !leased) return false;
    bool matches = false;
    portENTER_CRITICAL(&cache_mux);
    for (unsigned i = 0; i < kEntries; ++i) {
        const auto& entry = entries[i];
        if (&entry.descriptor == leased) {
            matches = entry.slot.state == State::Ready && entry.slot.pins && !std::strcmp(entry.id, id);
            break;
        }
    }
    portEXIT_CRITICAL(&cache_mux);
    return matches;
}
void emote_cache_release(const lv_img_dsc_t* image) {
    if (!image || !initialized.load(std::memory_order_acquire)) return;
    int chosen = -1;
    bool last = false;
    portENTER_CRITICAL(&cache_mux);
    for (unsigned i = 0; i < kEntries; ++i) {
        if (&entries[i].descriptor != image) continue;
        if (entries[i].slot.state == State::Ready && entries[i].slot.pins) {
            chosen = i; last = entries[i].slot.pins == 1;
        }
        break;
    }
    if (chosen < 0) ++statistics.lease_errors;
    portEXIT_CRITICAL(&cache_mux);
    if (chosen < 0) return;
    // Still pinned while LVGL closes its decoder. UI owner is the sole lease
    // mutator; the worker cannot recycle this descriptor during invalidation.
    if (last) {
        lv_img_cache_invalidate_src(image);
        if (const auto* animation = entries[chosen].animation)
            for (unsigned f = 0; f < animation->count; ++f)
                lv_img_cache_invalidate_src(&animation->frames[f]);
    }
    portENTER_CRITICAL(&cache_mux);
    if (forearm::media_cache_unpin(entries[chosen].slot)) --statistics.pinned;
    else ++statistics.lease_errors;
    portEXIT_CRITICAL(&cache_mux);
}
EmoteCacheStats emote_cache_stats() {
    portENTER_CRITICAL(&cache_mux);
    auto snapshot = statistics;
    for (unsigned i = 0; entries && i < kEntries; ++i) {
        if (entries[i].slot.state == State::Ready && entries[i].animation) {
            ++snapshot.animated_ready;
            snapshot.animation_frames += entries[i].animation->count;
        }
    }
    portEXIT_CRITICAL(&cache_mux);
    return snapshot;
}
void emote_cache_set_channel(const char* channel) {
    const auto value = std::string_view(channel ? channel : "");
    if (value.size() > 32) return;
    for (const auto c : value) if (c < '0' || c > '9') return;
    portENTER_CRITICAL(&cache_mux);
    if (value != desired_channel) {
        std::memcpy(desired_channel, value.data(), value.size()); desired_channel[value.size()] = 0;
        ++catalog_generation; catalog_due_ms = 0;
        catalog_retry.reset();
        statistics.catalog_consecutive_failures = 0; statistics.catalog_retry_delay_ms = 0;
        ++statistics.catalog_generation;
        statistics.catalog_channel_matched = false;
    }
    portEXIT_CRITICAL(&cache_mux);
    emote_cache_init();
}
unsigned emote_cache_collect(const char* channel, const char* text,
                            forearm::MediaOccurrence* output, unsigned count, unsigned capacity) {
    capacity = std::min(capacity, forearm::kMaxMediaOccurrences);
    count = std::min(count, capacity);
    if (!text || !output || count >= capacity) return count;
    const std::string_view message(text);
    if (message.size() > 2048) return count;
    int slot = -1;
    portENTER_CRITICAL(&cache_mux);
    if (initialized.load(std::memory_order_acquire) && active_catalog >= 0) {
        slot = active_catalog; ++catalog_readers[slot];
    }
    portEXIT_CRITICAL(&cache_mux);
    const Catalog* catalog = slot >= 0 ? catalogs[slot] : nullptr;
    const bool channel_matches = catalog && channel && *channel && !std::strcmp(channel, catalog->channel);
    auto lookup = [catalog, channel_matches](std::string_view name) -> const char* {
        if (!catalog) return nullptr;
        const auto* found = forearm::catalog_find(catalog->items, catalog->count, name, channel_matches && catalog->channel_set);
        return found ? found->id : nullptr;
    };
    count = forearm::collect_media(message, output, count, capacity, lookup);
    if (slot >= 0) { portENTER_CRITICAL(&cache_mux); --catalog_readers[slot]; portEXIT_CRITICAL(&cache_mux); }
    return count;
}
bool emote_cache_seed_png(const char* id, const std::uint8_t* png, std::size_t bytes) {
    if (!initialized.load(std::memory_order_acquire) || !valid_id(id) || !png || bytes < 33 || bytes > kSourceLimit) return false;
    auto* copy = static_cast<unsigned char*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!copy) return false;
    std::memcpy(copy, png, bytes);
    int matching = -1;
    bool enqueue = false;
    RetiredMemory retired;
    portENTER_CRITICAL(&cache_mux);
    for (unsigned i = 0; i < kEntries; ++i) {
        const auto state = entries[i].slot.state;
        if (state != State::Empty && !std::strcmp(entries[i].id, id)) { matching = i; break; }
    }
    const int chosen = matching >= 0 ? matching : forearm::media_cache_victim(kEntries,
        [](unsigned i) -> const forearm::MediaCacheSlot& { return entries[i].slot; });
    if (chosen >= 0) {
        auto& entry = entries[chosen];
        if (matching < 0) retired = retire_locked(entry);
        const auto state = entry.slot.state;
        if (state != State::Ready && state != State::Downloading && !entry.seeded_png) {
            if (state == State::Empty) {
                std::memcpy(entry.id, id, std::strlen(id) + 1); ++statistics.requested;
            }
            entry.seeded_png = copy; entry.seeded_bytes = bytes;
            enqueue = state != State::Waiting;
            entry.slot.state = State::Waiting;
            entry.slot.used = ++use_stamp;
            entry.slot.wanted_until_ms = now_ms() + 60000;
            copy = nullptr;
        }
    }
    portEXIT_CRITICAL(&cache_mux);
    free_retired(retired);
    if (copy) { heap_caps_free(copy); return false; }
    if (!enqueue) return true;
    const auto slot = static_cast<std::uint8_t>(chosen);
    if (xQueueSend(requests, &slot, 0) == pdTRUE) return true;
    portENTER_CRITICAL(&cache_mux);
    auto* unused = entries[chosen].seeded_png;
    entries[chosen].seeded_png = nullptr; entries[chosen].seeded_bytes = 0;
    entries[chosen].slot.state = State::Failed;
    entries[chosen].slot.retry_at_ms = now_ms() + 1000;
    ++statistics.rejected;
    portEXIT_CRITICAL(&cache_mux);
    heap_caps_free(unused);
    return false;
}

const lv_img_dsc_t *emote_cache_frame(const lv_img_dsc_t *lease, uint32_t clock_ms) {
    if (!lease || !initialized.load(std::memory_order_acquire))
        return lease;
    for (unsigned i = 0; i < kEntries; ++i)
        if (&entries[i].descriptor == lease) {
            const auto *a = entries[i].animation;
            if (!a || !a->duration)
                return lease;
            const auto time = clock_ms % a->duration;
            for (unsigned f = 0; f < a->count; ++f)
                if (time < a->ends[f])
                    return &a->frames[f];
            return &a->frames[0];
        }
    return lease;
}
