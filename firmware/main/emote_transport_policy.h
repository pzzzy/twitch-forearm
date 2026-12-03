#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

// Worker-owned policy, kept independent of ESP-IDF so clock/network/response
// transitions can be exercised without a device or real CDN requests.
namespace forearm {
// A failed provider refresh must not repeatedly refetch both catalogs every
// minute during a long stream. Successful complete transactions reset this.
inline std::int64_t emote_catalog_retry_ms(unsigned failures) {
    constexpr std::int64_t delays[] = {60000, 120000, 240000, 480000, 900000};
    return delays[std::min<unsigned>(failures ? failures - 1 : 0, 4)];
}
class EmoteCatalogRetry {
public:
    std::int64_t complete(bool success) {
        if (success) reset();
        else if (failures_ < 5) ++failures_;
        return success ? 900000 : emote_catalog_retry_ms(failures_);
    }
    void reset() { failures_ = 0; }
    unsigned failures() const { return failures_; }
private:
    unsigned failures_ = 0;
};

inline bool emote_connection_close(std::string_view value) {
    while (!value.empty()) {
        const auto comma = value.find(',');
        auto token = value.substr(0, comma);
        while (!token.empty() && (token.front() == ' ' || token.front() == '\t')) token.remove_prefix(1);
        while (!token.empty() && (token.back() == ' ' || token.back() == '\t')) token.remove_suffix(1);
        constexpr std::string_view close = "close";
        bool match = token.size() == close.size();
        for (std::size_t i = 0; match && i < close.size(); ++i) {
            const auto c = token[i];
            match = (c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) == close[i];
        }
        if (match) return true;
        if (comma == std::string_view::npos) break;
        value.remove_prefix(comma + 1);
    }
    return false;
}

class EmoteTransportPolicy {
public:
    static constexpr std::int64_t kStartSpacingMs = 250;
    static constexpr std::int64_t kIdleRetentionMs = 500;
    static constexpr std::int64_t kCatalogBurstGraceMs = 2000;
    static constexpr unsigned kPollMs = 50;
    static constexpr unsigned kProviders = 3;

    bool eligible(unsigned provider, std::int64_t now, bool network_ready,
                  bool seeded = false) const {
        if (seeded) return true;
        return network_ready && provider < kProviders && now >= next_start_ms_ &&
            now >= provider_after_ms_[provider];
    }
    void started(std::int64_t now) { next_start_ms_ = now + kStartSpacingMs; }
    void rate_limited(unsigned provider, std::int64_t now, unsigned seconds) {
        if (provider < kProviders) {
            provider_after_ms_[provider] = std::max(provider_after_ms_[provider],
                now + static_cast<std::int64_t>(std::clamp(seconds, 1u, 600u)) * 1000);
        }
    }
    void completed(unsigned provider, std::int64_t now, bool reusable) {
        retained_provider_ = reusable && provider < kProviders ? static_cast<int>(provider) : -1;
        idle_until_ms_ = reusable ? now + kIdleRetentionMs : 0;
    }
    bool must_close(std::int64_t now, bool network_ready) const {
        return retained_provider_ >= 0 && (!network_ready || now >= idle_until_ms_);
    }
    bool catalog_turn_due(std::int64_t now, std::int64_t scheduled, bool requests_waiting) const {
        if (now < scheduled) return false;
        // Let a warm CDN burst finish before a potentially slow catalog fetch,
        // with a bounded grace period for refreshing channel aliases.
        return !requests_waiting || retained_provider_ < 0 || now >= idle_until_ms_ ||
            now - scheduled >= kCatalogBurstGraceMs;
    }
    bool can_reuse(unsigned provider, std::int64_t now, bool network_ready) const {
        return provider < kProviders && retained_provider_ == static_cast<int>(provider) &&
            !must_close(now, network_ready);
    }
    void closed() { retained_provider_ = -1; idle_until_ms_ = 0; }

private:
    std::int64_t next_start_ms_ = 0;
    std::array<std::int64_t, kProviders> provider_after_ms_{};
    int retained_provider_ = -1;
    std::int64_t idle_until_ms_ = 0;
};
} // namespace forearm
