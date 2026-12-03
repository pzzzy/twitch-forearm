#include "forearm/media_enrich.h"
#include "forearm/seventv_catalog.h"
#include "forearm/catalog_store.h"
#include "forearm/media_cache_policy.h"
#include <array>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#define CHECK(x) do { if (!(x)) {std::cerr << "line " << __LINE__ << ": " << #x << '\n'; std::exit(1);} } while (0)
using namespace forearm;
const char* lookup(std::string_view name) {
    if (name == "SYNTHETIC") return "7tv:0123456789abcdef01234567";
    if (name == ":)") return "7tv:0123456789abcdef01234567:a";
    return nullptr;
}
void add(void* context, const CatalogEmote& emote) { static_cast<std::vector<CatalogEmote>*>(context)->push_back(emote); }
bool catalog(std::string_view input, bool global, std::vector<CatalogEmote>& output, unsigned chunk = 1) {
    SevenTvCatalogReader parser(add, &output, global);
    for (std::size_t i = 0; i < input.size(); i += chunk)
        if (!parser.feed(input.data() + i, std::min<std::size_t>(chunk, input.size() - i))) return false;
    return parser.finish();
}
int main() {
    unsigned resized_width = 0, resized_height = 0;
    CHECK(forearm::animation_dimensions(1,128,32,resized_width,resized_height));
    CHECK(resized_width==1 && resized_height==32);
    CHECK(forearm::animation_dimensions(128,1,32,resized_width,resized_height));
    CHECK(resized_width==128 && resized_height==1);
    CHECK(!forearm::animation_dimensions(0,128,32,resized_width,resized_height));
    CHECK(!forearm::animation_dimensions(129,128,32,resized_width,resized_height));
    CHECK(!forearm::animation_dimensions(128,128,33,resized_width,resized_height));
    for(unsigned w=1;w<=128;++w) for(unsigned h=1;h<=128;++h) for(unsigned frames=1;frames<=32;++frames) {
        CHECK(forearm::animation_dimensions(w,h,frames,resized_width,resized_height));
        CHECK(resized_width>=1 && resized_width<=w && resized_height>=1 && resized_height<=h && resized_height<=32);
        CHECK(resized_width*resized_height*frames*3<=96*1024);
    }

    // Long-session LRU: hundreds of distinct assets cannot exhaust the fixed
    // table, while two independently held image leases prevent reuse.
    std::array<MediaCacheSlot, 64> slots{};
    auto at = [&](unsigned i) -> const MediaCacheSlot& { return slots[i]; };
    for (unsigned i = 0; i < slots.size(); ++i) {
        const auto victim = media_cache_victim(slots.size(), at);
        CHECK(victim == static_cast<int>(i));
        slots[i].state = MediaCacheState::Ready; slots[i].used = i + 1;
    }
    CHECK(media_cache_pin(slots[0], 65));
    CHECK(media_cache_pin(slots[0], 66));
    CHECK(media_cache_pin(slots[1], 67));
    for (unsigned i = 0; i < 1000; ++i) {
        const auto victim = media_cache_victim(slots.size(), at);
        CHECK(victim >= 2 && victim < 64);
        slots[victim] = {};
        slots[victim].state = MediaCacheState::Downloading;
        CHECK(!media_cache_pin(slots[victim], 68 + i));
        CHECK(media_cache_victim(slots.size(), at) != victim);
        slots[victim].state = MediaCacheState::Ready; slots[victim].used = 68 + i;
    }
    CHECK(media_cache_unpin(slots[0]) && slots[0].pins == 1);
    CHECK(media_cache_victim(slots.size(), at) != 0);
    CHECK(media_cache_unpin(slots[0]) && media_cache_victim(slots.size(), at) == 0);
    CHECK(!media_cache_unpin(slots[0]));
    for (auto& slot : slots) slot.pins = 1;
    CHECK(media_cache_victim(slots.size(), at) == -1);
    CHECK(media_cache_victim(slots.size(), at, true) == -1);
    slots[7].pins = 0; slots[7].state = MediaCacheState::Failed;
    CHECK(media_cache_victim(slots.size(), at) == 7);
    CHECK(media_cache_victim(slots.size(), at, true) == -1);
    // Failed viewport demand retries without another chat message. Three
    // failures only increase the bounded delay; they never poison an ID forever.
    MediaCacheSlot retry{}; retry.state = MediaCacheState::Failed;
    for (unsigned attempt = 1; attempt <= 10; ++attempt) {
        retry.attempts = attempt;
        retry.retry_at_ms = 1000 + media_cache_retry_delay(attempt);
        retry.wanted_until_ms = retry.retry_at_ms + 60000;
        CHECK(!media_cache_retry_due(retry, retry.retry_at_ms - 1));
        CHECK(media_cache_retry_due(retry, retry.retry_at_ms));
        CHECK(media_cache_retry_delay(attempt) <= 300000);
        CHECK(!media_cache_retry_due(retry, retry.wanted_until_ms));
    }
    retry.state = MediaCacheState::Waiting;
    CHECK(!media_cache_retry_due(retry, retry.retry_at_ms));
    // Transient HTTP/parse failures preserve a known-good same-room snapshot.
    CHECK(catalog_retain_provider(false, true, true));
    CHECK(!catalog_retain_provider(false, true, false)); // Different room.
    CHECK(!catalog_retain_provider(false, false, true));
    CHECK(!catalog_retain_provider(true, true, true)); // Valid empty is authoritative.
    char url[256];
    CHECK(media_url("25", url, sizeof(url)) && std::string_view(url).find("static-cdn.jtvnw.net/emoticons/v2/25/default/dark/1.0") != std::string_view::npos);
    CHECK(media_url("7tv:0123456789abcdef01234567:a", url, sizeof(url)) && std::string_view(url).find("1x.gif") != std::string_view::npos);
    CHECK(media_url("7tv:01FCY771D800007PQ2DF3GDTN6", url, sizeof(url)) && std::string_view(url).find("/1x.png") != std::string_view::npos);
    CHECK(media_url("emoji:1f600", url, sizeof(url)) && std::string_view(url).find("@388f518b756404152f128a3539f5e7f9a6f1ebd6/") != std::string_view::npos);
    for (const auto* bad : {"https://bad.invalid/a", "7tv:../secret", "7tv:0123456789abcdef01234567?x=1", "emoji:../../file", "emoji:1f600?x", "emoji:1f600--200d", "emoji:ABC", "7tv:01FCY771D800007PQ2DF3GDTN6:evil"}) CHECK(!media_url(bad, url, sizeof(url)));
    CHECK(media_url("7tv:0123456789abcdef01234567:a",url,sizeof(url),false) && std::string_view(url).find("1x_static.png")!=std::string_view::npos);
    CHECK(!media_url("emoji:1f600", url, 16));
    unsigned w = 0, h = 0; media_dimensions(72, 72, w, h); CHECK(w == 48 && h == 48);
    media_dimensions(128, 128, w, h); CHECK(w == 48 && h == 48);
    media_dimensions(128, 32, w, h); CHECK(w == 128 && h == 32);
    media_dimensions(25, 28, w, h); CHECK(w == 25 && h == 28);
    media_dimensions(1, 128, w, h); CHECK(w == 1 && h == 48);

    const std::string object = R"({"id":"0123456789abcdef01234567","name":"SYNTHETIC","data":{"id":"0123456789abcdef01234567","animated":true,"host":{"url":"//cdn.7tv.app/emote/0123456789abcdef01234567","files":[]}}})";
    for (unsigned chunk : {1, 2, 7, 1024}) {
        std::vector<CatalogEmote> entries;
        CHECK(catalog("{\"emotes\":[" + object + "]}", true, entries, chunk));
        CHECK(entries.size() == 1 && std::string_view(entries[0].id) == "7tv:0123456789abcdef01234567:a" && entries[0].global);
        entries.clear(); CHECK(catalog("{\"emote_set\":{\"emotes\":[" + object + "]}}", false, entries, chunk));
        CHECK(entries.size() == 1 && !entries[0].global);
    }
    std::vector<CatalogEmote> entries;
    auto hostile = object; hostile.replace(hostile.find("//cdn.7tv.app"), 13, "//bad.invalid");
    CHECK(catalog("{\"emotes\":[" + hostile + "]}", true, entries) && entries.empty());
    for (const auto* invalid : {"{\"emotes\":[}", "{\"emotes\":[],}", "{\"emotes\":[true,]}", "{\"emotes\":[]}garbage", "{\"x\":01,\"emotes\":[]}", "{\"x\":\"\\uD800\",\"emotes\":[]}", "{\"x\":\"\\q\",\"emotes\":[]}"}) {
        entries.clear(); CHECK(!catalog(invalid, true, entries));
    }
    entries.clear(); CHECK(catalog("{\"ignored\":\"" + std::string(2048, 'x') + "\",\"emotes\":[]}", true, entries));
    entries.clear(); CHECK(catalog("{\"emote_set\":null}", false, entries) && entries.empty());
    for (const auto* bad_shape : {"{}", "{\"nested\":{\"emote_set\":null}}", "{\"emote_set\":{\"emotes\":null}}", "{\"emote_set\":null,\"emote_set\":{\"emotes\":[]}}"}) {
        entries.clear(); CHECK(!catalog(bad_shape, false, entries));
    }
    SevenTvCatalogReader no_set(nullptr, nullptr, false);
    CHECK(no_set.feed("{\"emote_set\":null}", 18) && no_set.finish() && !no_set.has_channel_set());
    CatalogEmote aliases[8]{}; unsigned alias_count = 0;
    CatalogEmote global{}; std::strcpy(global.name, "SYNTHETIC"); std::strcpy(global.id, "7tv:0123456789abcdef01234567"); global.global = true;
    CHECK(catalog_add(aliases, alias_count, 8, global));
    const auto original_global = aliases[0]; const auto global_count = alias_count;
    auto channel_alias = global; channel_alias.global = false; std::strcpy(channel_alias.id, "7tv:0123456789abcdef01234567:a");
    CHECK(catalog_add(aliases, alias_count, 8, channel_alias));
    CHECK(alias_count == 2 && !std::memcmp(&original_global, &aliases[0], sizeof(global)));
    alias_count = global_count; // Failed response rollback happens before sorting/publication.
    CHECK(catalog_find(aliases, alias_count, "SYNTHETIC", true)->global);
    CHECK(catalog_add(aliases, alias_count, 8, channel_alias));
    CHECK(!catalog_find(aliases, alias_count, "SYNTHETIC", true)->global);
    CHECK(catalog_find(aliases, alias_count, "SYNTHETIC", false)->global);
    CatalogEmote refreshed[2]{}; unsigned refreshed_count = 0;
    // Fresh globals + retained same-room aliases retain exact override priority.
    CHECK(catalog_add(refreshed, refreshed_count, 2, global));
    CHECK(catalog_append_provider(refreshed, refreshed_count, 2, aliases, alias_count, false));
    std::sort(refreshed, refreshed + refreshed_count,
        [](const auto& a, const auto& b) { return std::strcmp(a.name, b.name) < 0; });
    CHECK(refreshed_count == 2 && !catalog_find(refreshed, refreshed_count, "SYNTHETIC", true)->global);
    CHECK(catalog_find(refreshed, refreshed_count, "SYNTHETIC", false)->global);
    const auto saved_count = refreshed_count;
    const auto saved_alias = refreshed[1];
    CHECK(!catalog_append_provider(refreshed, refreshed_count, 2, aliases, alias_count, false));
    CHECK(refreshed_count == saved_count && !std::memcmp(&saved_alias, &refreshed[1], sizeof(saved_alias)));
    std::swap(aliases[0], aliases[1]); // Equal-name ordering cannot change selection.
    CHECK(!catalog_find(aliases, alias_count, "SYNTHETIC", true)->global);
    CHECK(catalog_find(aliases, alias_count, "SYNTHETIC", false)->global);
    CatalogJson bounded(nullptr, nullptr, 4); CHECK(!bounded.feed("12345", 5));
    CatalogJson depth(nullptr, nullptr); const std::string deep(25, '['); CHECK(!depth.feed(deep.data(), deep.size()));

    const std::vector<std::pair<std::string, std::string>> emoji = {
        {u8"😀", "emoji:1f600"}, {u8"❤️", "emoji:2764"}, {u8"👍🏽", "emoji:1f44d-1f3fd"},
        {u8"👩‍💻", "emoji:1f469-200d-1f4bb"}, {u8"👨‍👩‍👧‍👦", "emoji:1f468-200d-1f469-200d-1f467-200d-1f466"},
        {u8"🇬🇧", "emoji:1f1ec-1f1e7"}, {u8"1️⃣", "emoji:31-20e3"},
        {u8"👩‍❤‍👩", "emoji:1f469-200d-2764-fe0f-200d-1f469"},
    };
    for (const auto& test : emoji) {
        MediaOccurrence result; std::size_t consumed = 0;
        CHECK(emoji_at(test.first, 0, result, consumed)); CHECK(result.id == test.second);
        CHECK(consumed == test.first.size() && result.byte_length == consumed && test.first == result.text);
    }
    for (const auto& literal : {std::string(u8"❤︎"), std::string(u8"😀‍a"), std::string(u8"😀‍"), std::string(u8"👍🏽🏽"), std::string("\xf0\x9f\x98", 3), std::string("\xc0\xaf", 2)}) {
        MediaOccurrence result; std::size_t consumed = 0; CHECK(!emoji_at(literal, 0, result, consumed));
    }
    std::string too_long = u8"😀"; for (unsigned i = 0; i < 20; ++i) too_long += u8"‍😀";
    MediaOccurrence result; std::size_t consumed = 0;
    CHECK(!emoji_at(too_long, 0, result, consumed) && consumed == too_long.size());
    const std::string unknown_chain = u8"\U0001FAFF‍😀";
    CHECK(!emoji_at(unknown_chain, 0, result, consumed) && consumed == unknown_chain.size());
    MediaOccurrence unknown_output[8]{};
    CHECK(collect_media(unknown_chain, unknown_output, 0, 8, lookup) == 0);
    MediaOccurrence occurrences[8]{};
    const std::string message = u8"é SYNTHETIC! xSYNTHETIC SYNTHETICx :) 😀";
    unsigned count = collect_media(message, occurrences, 0, 8, lookup);
    CHECK(count == 3 && occurrences[0].byte_offset == 3 && std::string_view(occurrences[0].text) == "SYNTHETIC");
    CHECK(std::string_view(occurrences[1].text) == ":)" && std::string_view(occurrences[2].id) == "emoji:1f600");
    occurrences[0] = {}; std::strcpy(occurrences[0].id, "25"); std::strcpy(occurrences[0].text, "SYNTHETIC");
    occurrences[0].byte_offset = 3; occurrences[0].byte_length = 9; occurrences[0].position_valid = true;
    count = collect_media(message, occurrences, 1, 8, lookup);
    CHECK(count == 3 && std::string_view(occurrences[0].id) == "25");
    const std::string many = u8"😀 😀 😀 😀 😀 😀 😀 😀 😀 😀";
    CHECK(collect_media(many, occurrences, 0, 8, lookup) == 8);
    MediaOccurrence dense[forearm::kMaxMediaOccurrences]{};
    std::string dense_emoji;
    for (unsigned i = 0; i < forearm::kMaxMediaOccurrences + 5; ++i) dense_emoji += u8"😀 ";
    CHECK(collect_media(dense_emoji, dense, 0, forearm::kMaxMediaOccurrences, lookup) == forearm::kMaxMediaOccurrences);
    for (unsigned i = 0; i < forearm::kMaxMediaOccurrences; ++i)
        CHECK(dense[i].byte_offset == i * 5 && dense[i].byte_length == 4);
    std::string dense_aliases;
    for (unsigned i = 0; i < forearm::kMaxMediaOccurrences; ++i) dense_aliases += "SYNTHETIC ";
    CHECK(collect_media(dense_aliases, dense, 0, forearm::kMaxMediaOccurrences, lookup) == forearm::kMaxMediaOccurrences);
    for (unsigned i = 0; i < forearm::kMaxMediaOccurrences; ++i)
        CHECK(dense[i].byte_offset == i * 10 && dense[i].byte_length == 9);
    // Native occurrences reserve their exact positions. Catalog/emoji matching
    // fills the remaining positions without replacing or deduping repetitions.
    dense[0] = {}; std::strcpy(dense[0].id, "25"); std::strcpy(dense[0].text, "SYNTHETIC");
    dense[0].byte_offset = 10; dense[0].byte_length = 9; dense[0].position_valid = true;
    CHECK(collect_media(dense_aliases, dense, 1, forearm::kMaxMediaOccurrences, lookup) == forearm::kMaxMediaOccurrences);
    CHECK(std::string_view(dense[0].id) == "25" && dense[0].byte_offset == 10);
    CHECK(dense[1].byte_offset == 0 && dense[2].byte_offset == 20);
    std::cout << "Bounded media LRU/leases/retries, provider retention/JSON, exact emoji, URLs and native priority passed\n";
}
