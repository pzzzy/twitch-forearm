#pragma once

#include <cstddef>
#include <cstdint>

namespace forearm {
constexpr std::size_t kCatalogGzipMaxCompressed = 256 * 1024;
constexpr std::size_t kCatalogGzipMaxDecoded = 1024 * 1024;
constexpr std::size_t kCatalogGzipMaxHeader = 4096;

// A borrowed view: keep the compressed input alive through inflation. The
// caller must also bound its inflater to kCatalogGzipMaxDecoded, check its
// return value, verify the decoded size/CRC below, and parse one JSON document
// successfully before publishing any catalog records.
struct CatalogGzipEnvelope {
    const std::uint8_t* deflate = nullptr;
    std::size_t deflate_size = 0;
    std::uint32_t decoded_size = 0;
    std::uint32_t decoded_crc32 = 0;
};

namespace catalog_gzip_detail {
inline std::uint32_t little32(const std::uint8_t* bytes) {
    return static_cast<std::uint32_t>(bytes[0]) |
        (static_cast<std::uint32_t>(bytes[1]) << 8) |
        (static_cast<std::uint32_t>(bytes[2]) << 16) |
        (static_cast<std::uint32_t>(bytes[3]) << 24);
}

// Used only for the optional bounded header CRC16, whose value is the low
// sixteen bits of the RFC1952 CRC32. Payload CRC uses the caller's existing
// vetted implementation (lodepng_crc32 in firmware).
inline std::uint32_t header_crc32(const std::uint8_t* bytes, std::size_t count) {
    std::uint32_t crc = 0xffffffffu;
    for (std::size_t i = 0; i < count; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}
} // namespace catalog_gzip_detail

// RFC1952 envelope validation, deliberately separate from DEFLATE decoding.
// This accepts only CM=8, rejects reserved flags, bounds all optional fields,
// validates FHCRC when present, and bounds the advertised output before any
// allocation. A false result always clears the borrowed output view.
//
// LodePNG does not expose consumed DEFLATE bytes. Consequently this helper
// cannot prove that only one member, or no bytes after BFINAL, were supplied.
// Normal concatenated/trailing payloads fail the decoded size/CRC check, but
// identical repeated members can share a trailer and are indistinguishable
// through that API. Do not advertise strict compressed-input consumption.
inline bool parse_catalog_gzip(const std::uint8_t* data, std::size_t size,
                               CatalogGzipEnvelope& result) {
    result = {};
    if (!data || size < 19 || size > kCatalogGzipMaxCompressed) return false;
    if (data[0] != 0x1f || data[1] != 0x8b || data[2] != 8 || (data[3] & 0xe0u)) return false;
    const auto trailer = size - 8;
    const auto flags = data[3];
    std::size_t cursor = 10;
    const auto available = [&](std::size_t count) {
        return cursor <= trailer && cursor <= kCatalogGzipMaxHeader &&
            count <= trailer - cursor && count <= kCatalogGzipMaxHeader - cursor;
    };
    if (flags & 4u) {
        if (!available(2)) return false;
        const auto count = static_cast<std::size_t>(data[cursor]) |
            (static_cast<std::size_t>(data[cursor + 1]) << 8);
        cursor += 2;
        if (!available(count)) return false;
        cursor += count;
    }
    for (unsigned flag = 8; flag <= 16; flag *= 2) {
        if (!(flags & flag)) continue;
        for (;;) {
            if (!available(1)) return false;
            if (!data[cursor++]) break;
        }
    }
    if (flags & 2u) {
        if (!available(2)) return false;
        const auto expected = static_cast<std::uint32_t>(data[cursor]) |
            (static_cast<std::uint32_t>(data[cursor + 1]) << 8);
        if ((catalog_gzip_detail::header_crc32(data, cursor) & 0xffffu) != expected) return false;
        cursor += 2;
    }
    if (cursor >= trailer || cursor > kCatalogGzipMaxHeader) return false;
    const auto decoded_size = catalog_gzip_detail::little32(data + trailer + 4);
    if (!decoded_size || decoded_size > kCatalogGzipMaxDecoded) return false;
    result.deflate = data + cursor;
    result.deflate_size = trailer - cursor;
    result.decoded_crc32 = catalog_gzip_detail::little32(data + trailer);
    result.decoded_size = decoded_size;
    return true;
}

// Call only after the inflater succeeds. computed_crc32 must cover the entire
// actual decoded buffer, not the advertised size. A catalog must be nonempty;
// in particular, zero must never become an inflater's "unlimited" size option.
inline bool verify_catalog_gzip(const CatalogGzipEnvelope& envelope,
                                const std::uint8_t* decoded, std::size_t size,
                                std::uint32_t computed_crc32) {
    return envelope.deflate && envelope.deflate_size &&
        decoded && size && size <= kCatalogGzipMaxDecoded &&
        size == envelope.decoded_size && computed_crc32 == envelope.decoded_crc32;
}
} // namespace forearm
