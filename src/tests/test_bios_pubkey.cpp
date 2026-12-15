// test_bios_pubkey.cpp — finding the XBE signing key in a BIOS image
// (src/systems/microsoft/xbox/bios_pubkey.hpp), on synthetic images only: random bytes from a
// fixed seed, a random 2048-bit "modulus" (no real key), placed in plain
// view or inside a region RC4-encrypted with a random test key.
#include "systems/microsoft/xbox/bios_pubkey.hpp"
#include "systems/microsoft/xbox/stub_pubkey.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

using namespace systems::xbox::bios_pubkey;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

uint32_t g_rng = 0x2545F491u;
uint8_t rnd() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return uint8_t(g_rng >> 24);
}

std::vector<uint8_t> random_image(size_t size) {
    std::vector<uint8_t> v(size);
    for (auto& b : v) b = rnd();
    return v;
}

Blob random_blob() {
    Blob b{};
    memcpy(b.data(), expected_header(), HEADER_SIZE);
    for (size_t i = 0; i < MODULUS_SIZE; ++i) b[HEADER_SIZE + i] = rnd();
    b[HEADER_SIZE] |= 1;                       // odd
    b[HEADER_SIZE + MODULUS_SIZE - 1] |= 0x80;  // 2048 bits
    return b;
}

Rc4Key random_key() {
    Rc4Key k;
    for (auto& b : k) b = rnd();
    return k;
}

// RC4-encrypt image[start, start + len) with `key` (the keystream from the region's start).
void encrypt(std::vector<uint8_t>& image, size_t start, size_t len, const Rc4Key& key) {
    const std::vector<uint8_t> ks = rc4_keystream(key.data(), key.size(), len);
    for (size_t i = 0; i < len; ++i) image[start + i] ^= ks[i];
}

void plain() {
    auto image = random_image(0x40000);
    Blob b = random_blob(), out{};
    Found where;
    CHECK(!find(image.data(), image.size(), {}, out));   // nothing there
    memcpy(image.data() + 0x2A3F1, b.data(), BLOB_SIZE);
    CHECK(find(image.data(), image.size(), {}, out, &where));
    CHECK(out == b);
    CHECK(where.offset == 0x2A3F1 && where.key_index == -1);
}

void decoys() {
    auto image = random_image(0x10000);
    Blob out{};
    Blob even = random_blob();
    even[HEADER_SIZE] &= 0xFE;   // even modulus: not an RSA modulus
    memcpy(image.data() + 0x100, even.data(), BLOB_SIZE);
    Blob shortm = random_blob();
    shortm[HEADER_SIZE + MODULUS_SIZE - 1] = 0x7F;   // fewer than 2048 bits
    memcpy(image.data() + 0x1000, shortm.data(), BLOB_SIZE);
    Blob flat = random_blob();
    memset(flat.data() + HEADER_SIZE, 0x81, MODULUS_SIZE);   // one repeated byte
    memcpy(image.data() + 0x2000, flat.data(), BLOB_SIZE);
    Blob exp3 = random_blob();
    exp3[16] = 3; exp3[18] = 0;   // exponent 3: another header
    memcpy(image.data() + 0x3000, exp3.data(), BLOB_SIZE);
    CHECK(!find(image.data(), image.size(), {}, out));
}

void encrypted() {
    auto image = random_image(0x100000);   // 1 MB flash
    const Rc4Key key = random_key(), other = random_key();
    const Blob b = random_blob();
    const size_t region = 0xC3A00, region_len = 0x9000, in_region = 0x1E44;
    memcpy(image.data() + region + in_region, b.data(), BLOB_SIZE);
    encrypt(image, region, region_len, key);
    Blob out{};
    Found where;
    CHECK(!find(image.data(), image.size(), {}, out));        // not in plain view
    CHECK(!find(image.data(), image.size(), {other}, out));   // another key
    CHECK(find(image.data(), image.size(), {other, key}, out, &where));
    CHECK(out == b);
    CHECK(where.offset == region + in_region && where.key_index == 1 && where.stream_offset == in_region);
}

void from_file() {
    // A 256 KB image whose top block holds the inner key at 0x3FF9C, the
    // key blob encrypted under it; then the same key from a key file with
    // the embedded copy NOP-filled.
    auto image = random_image(0x40000);
    const Rc4Key key = random_key();
    const Blob b = random_blob();
    memcpy(image.data() + 0x30000 + 0x500, b.data(), BLOB_SIZE);
    encrypt(image, 0x30000, 0x8000, key);
    memcpy(image.data() + 0x3FF9C, key.data(), 16);
    std::error_code ec;
    const std::string dir = std::filesystem::temp_directory_path(ec).string();   // not /tmp: Windows has none
    const std::string bios = dir + "/xermu_test_bios_pubkey.bin", keyfile = dir + "/xermu_test_bios_pubkey.key";
    auto write = [](const std::string& path, const uint8_t* d, size_t n) {
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) return false;
        const bool ok = fwrite(d, 1, n, f) == n;
        fclose(f);
        return ok;
    };
    CHECK(write(bios, image.data(), image.size()));
    Blob out{};
    std::string how;
    CHECK(load_from_bios(bios, {}, out, how));
    CHECK(out == b);
    memset(image.data() + 0x3FF9C, 0x90, 16);
    CHECK(write(bios, image.data(), image.size()));
    CHECK(!load_from_bios(bios, {}, out, how));
    CHECK(write(keyfile, key.data(), key.size()));
    out = {};
    CHECK(load_from_bios(bios, {keyfile}, out, how));
    CHECK(out == b);
    CHECK(!load_from_bios(dir + "/xermu_test_bios_pubkey.missing", {}, out, how));
    remove(bios.c_str());
    remove(keyfile.c_str());
}

// The test stub key (tools/gen_stub_pubkey.py) has the layout of a key
// blob: the header, a 2048-bit odd modulus, 8 zero bytes.
void stub_key() {
    const Blob& b = systems::xbox::stub_pubkey::blob();
    CHECK(plausible(b.data()));
    bool tail_zero = true;
    for (size_t i = HEADER_SIZE + MODULUS_SIZE; i < BLOB_SIZE; ++i) tail_zero = tail_zero && b[i] == 0;
    CHECK(tail_zero);
}

}  // namespace

int main() {
    plain();
    decoys();
    encrypted();
    from_file();
    stub_key();
    if (g_failures) {
        printf("test_bios_pubkey: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_bios_pubkey: all passed\n");
    return 0;
}
