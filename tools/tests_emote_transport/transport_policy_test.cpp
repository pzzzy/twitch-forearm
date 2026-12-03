#include "emote_transport_policy.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <limits>

#define CHECK(value) do { if (!(value)) { std::cerr << __LINE__ << ": " << #value << '\n'; std::exit(1); } } while (0)

using forearm::EmoteTransportPolicy;

// A fake clock/transport measures scheduling, never Internet performance. The
// transfer duration is intentionally much shorter than a cold TLS connection.
struct FakeTransport {
    EmoteTransportPolicy policy;
    std::int64_t now = 0;
    bool connected = false;
    unsigned connections = 0, reuse = 0, closes = 0;

    void close() {
        if (connected) ++closes;
        connected = false;
        policy.closed();
    }
    void tick(std::int64_t time, bool network_ready = true) {
        now = time;
        if (policy.must_close(now, network_ready)) close();
    }
    void get(unsigned provider, bool complete = true, bool server_close = false) {
        while (!policy.eligible(provider, now, true)) tick(now + EmoteTransportPolicy::kPollMs);
        policy.started(now);
        if (connected && policy.can_reuse(provider, now, true)) ++reuse;
        else {
            close();
            connected = true;
            ++connections;
            now += 2500;
        }
        now += 20;
        policy.completed(provider, now, complete && !server_close);
        if (!complete || server_close) close();
    }
};

int main() {
    CHECK(forearm::emote_catalog_retry_ms(0) == 60000);
    CHECK(forearm::emote_catalog_retry_ms(1) == 60000);
    CHECK(forearm::emote_catalog_retry_ms(2) == 120000);
    CHECK(forearm::emote_catalog_retry_ms(3) == 240000);
    CHECK(forearm::emote_catalog_retry_ms(4) == 480000);
    CHECK(forearm::emote_catalog_retry_ms(5) == 900000);
    CHECK(forearm::emote_catalog_retry_ms(1000000) == 900000);
    CHECK(forearm::emote_catalog_retry_ms(std::numeric_limits<unsigned>::max()) == 900000);
    forearm::EmoteCatalogRetry catalog_retry;
    const std::int64_t retries[] = {60000, 120000, 240000, 480000, 900000};
    for (const auto delay : retries) CHECK(catalog_retry.complete(false) == delay);
    CHECK(catalog_retry.failures() == 5);
    for (unsigned i = 0; i < 1000; ++i) CHECK(catalog_retry.complete(false) == 900000);
    CHECK(catalog_retry.failures() == 5);
    CHECK(catalog_retry.complete(true) == 900000 && catalog_retry.failures() == 0);
    CHECK(catalog_retry.complete(false) == 60000 && catalog_retry.failures() == 1);
    catalog_retry.reset(); // A newly selected room starts promptly.
    CHECK(catalog_retry.failures() == 0 && catalog_retry.complete(false) == 60000);
    for (const auto value : {"close", "CLOSE", " keep-alive,\tClose ", ",,close,,"})
        CHECK(forearm::emote_connection_close(value));
    for (const auto value : {"", "keep-alive", "disclose", "close-ish", "close keep-alive", ", ,"})
        CHECK(!forearm::emote_connection_close(value));
    EmoteTransportPolicy policy;
    CHECK(!policy.can_reuse(0, 0, true));
    CHECK(!policy.can_reuse(std::numeric_limits<unsigned>::max(), 0, true));
    CHECK(policy.eligible(0, 0, true));
    CHECK(!policy.eligible(0, 0, false));
    CHECK(!policy.eligible(3, 0, true));
    policy.started(1000);
    CHECK(!policy.eligible(0, 1249, true));
    CHECK(!policy.eligible(1, 1249, true)); // Pacing is global, not per-provider.
    CHECK(policy.eligible(0, 1250, true));

    // Same-origin only, deadline inclusive, priority cancels immediately.
    policy.completed(1, 1100, true);
    CHECK(policy.can_reuse(1, 1599, true));
    CHECK(!policy.can_reuse(0, 1200, true));
    CHECK(!policy.can_reuse(1, 1600, true));
    CHECK(policy.must_close(1600, true));
    CHECK(policy.must_close(1100, false));
    CHECK(!policy.catalog_turn_due(1100, 1000, true));
    CHECK(policy.catalog_turn_due(1100, 1000, false)); // No burst to protect.
    CHECK(policy.catalog_turn_due(1600, 1000, true)); // Retention expired.
    policy.completed(1, 2990, true);
    CHECK(!policy.catalog_turn_due(2999, 1000, true));
    CHECK(policy.catalog_turn_due(3000, 1000, true)); // Even a busy CDN must yield.
    policy.closed();
    CHECK(!policy.can_reuse(1, 1100, true));
    CHECK(!policy.must_close(1100, false));
    policy.completed(1, 1200, false); // Partial body, invalid response, or close.
    CHECK(!policy.can_reuse(1, 1200, true));

    // Retry-After gates only the affected origin, cannot be shortened by a
    // subsequent response, and survives connection cleanup/network recovery.
    policy.rate_limited(1, 2000, 60);
    policy.rate_limited(1, 2001, 1);
    policy.closed();
    CHECK(!policy.eligible(1, 61999, true));
    CHECK(policy.eligible(1, 62000, true));
    CHECK(policy.eligible(0, 3000, true));
    policy.rate_limited(2, 3000, 9999);
    CHECK(!policy.eligible(2, 602999, true));
    CHECK(policy.eligible(2, 603000, true));
    // Offline seeds neither require networking nor consume/reset its pacing.
    policy.started(5000);
    for (unsigned i = 0; i < 64; ++i) CHECK(policy.eligible(1, 5000, false, true));
    CHECK(!policy.eligible(0, 5249, true));
    CHECK(policy.eligible(0, 5250, true));
    CHECK(!policy.eligible(1, 5250, true));

    FakeTransport burst;
    for (unsigned i = 0; i < 4; ++i) burst.get(1);
    CHECK(burst.connections == 1 && burst.reuse == 3);
    CHECK(burst.now < 4000); // Schedule removes three simulated handshakes.
    burst.tick(burst.now + 500);
    CHECK(!burst.connected && burst.closes == 1);
    burst.get(1);
    CHECK(burst.connections == 2);
    burst.get(0); // Changing fixed provider never reuses a TLS origin.
    CHECK(burst.connections == 3 && burst.reuse == 3);
    burst.tick(burst.now + 1, false); // Auth, disconnected radio, or clock loss.
    CHECK(!burst.connected);
    burst.get(0, false);
    CHECK(!burst.connected); // Partial responses are discarded.
    burst.get(0, true, true);
    CHECK(!burst.connected); // Server-requested close is authoritative.
    burst.get(0);
    CHECK(burst.connected);

    // Model bounded queue rotation with 63 throttled/blocked IDs before a seed:
    // admission can select it in one pass; no time or retry budget is spent.
    std::array<bool, 64> seeds{};
    seeds.back() = true;
    unsigned selected = 64, checked = 0;
    for (; checked < seeds.size(); ++checked) {
        if (policy.eligible(1, 6000, false, seeds[checked])) { selected = checked; break; }
    }
    CHECK(selected == 63 && checked < 64);

    std::cout << "emote transport policy: PASS\n";
}
