#include "catalog_gzip.h"

#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#define LODEPNG_NO_COMPILE_CPP
extern "C" {
#include "src/extra/libs/png/lodepng.h"
// The production decoder uses LVGL's custom allocator wrappers. No LVGL UI or
// SDK is required to test its actual gzip DEFLATE payload behavior on the host.
void* lv_mem_alloc(std::size_t bytes) { return std::malloc(bytes); }
void* lv_mem_realloc(void* memory, std::size_t bytes) { return std::realloc(memory, bytes); }
void lv_mem_free(void* memory) { std::free(memory); }
}

#define CHECK(value) do { if (!(value)) { std::cerr << __LINE__ << ": " << #value << '\n'; std::exit(1); } } while (0)
using Bytes = std::vector<std::uint8_t>;
Bytes read(const std::string& name) {
    std::ifstream stream(name, std::ios::binary);
    CHECK(stream.good());
    return Bytes(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}
bool decode(const Bytes& bytes, Bytes* output = nullptr) {
    forearm::CatalogGzipEnvelope envelope;
    if (!forearm::parse_catalog_gzip(bytes.data(), bytes.size(), envelope)) return false;
    LodePNGDecompressSettings settings;
    lodepng_decompress_settings_init(&settings);
    settings.max_output_size = envelope.decoded_size;
    unsigned char* result = nullptr;
    std::size_t size = 0;
    const auto error = lodepng_inflate(&result, &size, envelope.deflate, envelope.deflate_size, &settings);
    const bool okay = !error && forearm::verify_catalog_gzip(envelope, result, size, lodepng_crc32(result, size));
    if (okay && output) output->assign(result, result + size);
    lv_mem_free(result);
    return okay;
}
void check_cleared(const Bytes& bytes) {
    forearm::CatalogGzipEnvelope envelope;
    envelope.deflate = bytes.data(); envelope.deflate_size = 123;
    envelope.decoded_size = envelope.decoded_crc32 = 123;
    CHECK(!forearm::parse_catalog_gzip(bytes.data(), bytes.size(), envelope));
    CHECK(!envelope.deflate && !envelope.deflate_size && !envelope.decoded_size && !envelope.decoded_crc32);
}
int main(int argc, char** argv) {
    CHECK(argc == 2);
    const std::string directory = argv[1];
    const auto valid = read(directory + "/valid.gz");
    const auto plain = read(directory + "/plain.json");
    Bytes decoded;
    CHECK(decode(valid, &decoded) && decoded == plain);
    CHECK(decode(read(directory + "/optional.gz"), &decoded) && decoded == plain);
    CHECK(decode(read(directory + "/limit.gz")));
    check_cleared(read(directory + "/over-limit.gz"));
    check_cleared(read(directory + "/empty.gz"));
    check_cleared(read(directory + "/long-header.gz"));
    CHECK(decode(read(directory + "/max-header.gz")));
    forearm::CatalogGzipEnvelope envelope;
    CHECK(!forearm::parse_catalog_gzip(nullptr, 20, envelope));
    for (std::size_t size = 0; size < valid.size(); ++size)
        CHECK(!decode(Bytes(valid.begin(), valid.begin() + size)));

    for (const auto index : {0u, 1u, 2u}) {
        auto corrupt = valid; corrupt[index] ^= 0xff; check_cleared(corrupt);
    }
    auto corrupt = valid; corrupt[3] |= 0x20; check_cleared(corrupt);
    corrupt = read(directory + "/optional.gz"); corrupt[corrupt.size() - valid.size() + 8] ^= 0x40;
    CHECK(!decode(corrupt)); // Optional header's CRC protects its content.
    corrupt = valid; corrupt[valid.size() - 8] ^= 0x80;
    CHECK(!decode(corrupt));
    corrupt = valid; corrupt.back() = 0x40;
    check_cleared(corrupt); // Advertised output rejected before allocation.
    corrupt = valid; corrupt[valid.size() - 4] ^= 0x01;
    CHECK(!decode(corrupt));
    corrupt = valid; corrupt[10] = static_cast<std::uint8_t>((corrupt[10] & ~6u) | 6u);
    CHECK(!decode(corrupt)); // Invalid raw-DEFLATE block type.
    CHECK(!decode(read(directory + "/two-different.gz")));
    corrupt = valid; corrupt.insert(corrupt.end(), {'j','u','n','k'});
    CHECK(!decode(corrupt));
    corrupt = valid; corrupt.resize(forearm::kCatalogGzipMaxCompressed + 1, 0);
    check_cleared(corrupt);

    CHECK(forearm::parse_catalog_gzip(valid.data(), valid.size(), envelope));
    CHECK(!forearm::verify_catalog_gzip(envelope, nullptr, plain.size(), envelope.decoded_crc32));
    CHECK(!forearm::verify_catalog_gzip(envelope, plain.data(), plain.size() - 1, envelope.decoded_crc32));
    CHECK(!forearm::verify_catalog_gzip(envelope, plain.data(), plain.size(), envelope.decoded_crc32 ^ 1));

    // Explicitly document the existing inflater's boundary: it does not expose
    // consumed input. Identical members can share size+CRC, so envelope/content
    // checks cannot promise strict rejection of all appended compressed bytes.
    CHECK(decode(read(directory + "/two-identical.gz"), &decoded) && decoded == plain);
    std::cout << "catalog gzip with actual LodePNG: PASS\n";
}
