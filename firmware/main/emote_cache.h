#pragma once

#include <cstdint>
#include <cstddef>
#include "lvgl.h"
#include "forearm/media.h"

struct EmoteCacheStats {
    bool worker_running = false;
    std::uint32_t requested = 0;
    std::uint32_t ready = 0;
    std::uint32_t failed = 0;
    std::uint32_t rejected = 0;
    std::uint32_t downloads = 0;
    std::uint32_t transport_connections = 0, transport_reuses = 0, transport_closes = 0;
    std::uint32_t last_open_ms = 0, max_open_ms = 0;
    std::uint32_t last_download_ms = 0, max_download_ms = 0;
    bool transport_retained = false;
    std::uint32_t bytes = 0;
    std::uint32_t decoded_bytes = 0;
    std::uint32_t decoded_budget_bytes = 1024 * 1024;
    std::uint32_t generation = 0, evicted = 0, pinned = 0, lease_errors = 0;
    std::uint32_t catalog_generation = 0, catalog_retained = 0;
    std::uint32_t worker_stack_free = 0;
    std::uint32_t animated_ready = 0, animation_frames = 0;
    std::uint32_t catalog_entries = 0, catalog_global_entries = 0, catalog_channel_entries = 0;
    std::uint32_t catalog_fetches = 0, catalog_failures = 0, catalog_truncated = 0;
    std::uint32_t catalog_retry_delay_ms = 0, catalog_consecutive_failures = 0;
    std::uint32_t last_catalog_ms = 0, max_catalog_ms = 0;
    std::uint32_t last_catalog_wire_bytes = 0, last_catalog_json_bytes = 0, catalog_gzip_successes = 0;
    bool catalog_active = false;
    bool catalog_ready = false, catalog_channel_matched = false;
};

// Sixty-four LRU entries sharing a 1MiB pixel cap. Requests/metrics are
// thread-safe. Image leases and release are exclusively on the LVGL UI owner.
bool emote_cache_init();
bool emote_cache_request(const char* id);
bool emote_cache_dimensions(const char* id, unsigned& width, unsigned& height);
// The caller must detach every LVGL image using this descriptor BEFORE release.
// Last release invalidates LVGL's decoder cache before allowing worker eviction.
// No raw descriptor is valid without a lease. Display DMA reads composed panel
// framebuffers and does not borrow these asset pixels.
const lv_img_dsc_t* emote_cache_acquire(const char* id);
bool emote_cache_matches(const char* id, const lv_img_dsc_t* leased);
void emote_cache_release(const lv_img_dsc_t* image);
EmoteCacheStats emote_cache_stats();
// Called after resolving the selected Twitch broadcaster ID. Fetches public
// global/channel 7TV catalogs in the asset worker without any Twitch credential.
void emote_cache_set_channel(const char* twitch_channel_id);
// Nonblocking bounded enrichment for live events and explicitly synthetic USB
// fixtures. Existing native Twitch spans win. No HTTP or long catalog lock.
// Empty channel uses the global catalog and emoji only.
unsigned emote_cache_collect(const char* channel_id, const char* text,
                            forearm::MediaOccurrence* occurrences, unsigned count,
                            unsigned capacity = forearm::kMaxMediaOccurrences);
// Explicit diagnostics: enqueue a copied PNG fixture through the same bounded
// background decoder. Does not download, replace a ready asset, or imply a
// successful CDN request. The caller may release its bytes after this returns.
bool emote_cache_seed_png(const char* id, const std::uint8_t* png, std::size_t bytes);

// UI-owner only; returned immutable frame is covered by the original lease.
const lv_img_dsc_t* emote_cache_frame(const lv_img_dsc_t* lease, std::uint32_t clock_ms);
