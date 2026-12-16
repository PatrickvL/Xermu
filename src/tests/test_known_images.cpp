// test_known_images.cpp — SHA-256 and the known-image lookup
// (known_images.hpp), with FIPS 180-4 test vectors and a synthetic table
// (no real key or ROM bytes).
#include "systems/microsoft/xbox/known_images.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace systems::xbox;

int main() {
    int fails = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++fails; }
    };
    auto hex = [](const std::string& s) {
        return sha256_hex(sha256(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
    };
    check(hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "empty");
    check(hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "abc");
    check(hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "two blocks");
    const std::vector<uint8_t> million(1000000, 'a');
    check(sha256_hex(sha256(million.data(), million.size())) ==
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "million a");
    // A synthetic table: the hash of "abc" named "test item".
    static const KnownImage table[] = {
        {"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "test item"},
    };
    const uint8_t abc[] = {'a', 'b', 'c'}, abd[] = {'a', 'b', 'd'};
    const char* n = known_image_name(abc, 3, table);
    check(n && !std::strcmp(n, "test item"), "lookup hit");
    check(known_image_name(abd, 3, table) == nullptr, "lookup miss");
    for (const KnownImage& k : KNOWN_IMAGES) check(std::strlen(k.sha256_hex) == 64, "table entry is 64 hex digits");
    if (fails) return 1;
    std::printf("test_known_images: ok\n");
    return 0;
}
