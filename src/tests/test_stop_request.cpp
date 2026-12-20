// test_stop_request.cpp — a stop request (SIGTERM and the like) during hard
// disk writes ends the process cleanly and leaves a consistent disk
// (core/stop_request.hpp).  Driven by tools/stop_request_test.py:
//   test_stop_request write <disk.qcow2>   makes a qcow2 image with a FATX
//       volume, prints "ready", then adds files f0, f1, ... (each 300 KiB, a
//       pattern of its index; 1 GiB volume) until a stop is requested; prints "wrote N" and
//       returns through the normal end, which closes the image.
//   test_stop_request check <disk.qcow2> <N>   reopens the image for writing
//       (refused when its metadata is inconsistent) and checks that f0..fN-1
//       hold their patterns and fN does not exist.
#include "core/stop_request.hpp"
#include "systems/microsoft/xbox/fatx_volume.hpp"
#include "vfs/qcow2_image.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t DISK = 1ull << 30, FILE_BYTES = 300u << 10;

uint8_t pattern(uint32_t file, uint64_t off) { return uint8_t(file * 31u + uint32_t(off >> 9)); }

int write_files(const char* path) {
    std::string err;
    if (!vfs::create_qcow2(path, DISK, err)) { fprintf(stderr, "create: %s\n", err.c_str()); return 1; }
    auto disk = vfs::open_qcow2_disk(path, err);
    systems::xbox::FatxVolume vol;
    if (!disk || !systems::xbox::fatx_format(*disk, 0, DISK, 1) || !vol.open(*disk, 0, DISK)) {
        fprintf(stderr, "format: %s\n", err.c_str());
        return 1;
    }
    xermu::install_stop_handlers();
    printf("ready\n");
    fflush(stdout);
    uint32_t n = 0;
    while (!xermu::stop_requested()) {
        const bool ok = vol.add_file(systems::xbox::FatxVolume::ROOT, "f" + std::to_string(n), FILE_BYTES,
                                     [n](uint8_t* dst, uint64_t off, size_t len) {
                                         for (size_t i = 0; i < len; ++i) dst[i] = pattern(n, off + i);
                                         return true;
                                     });
        if (!ok) {   // the volume is full (the stop came late): wait for it
            printf("full\n");
            fflush(stdout);
            while (!xermu::stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            break;
        }
        ++n;
    }
    xermu::log_stop_request();
    printf("wrote %u\n", n);
    return 0;   // the image closes here
}

int check_files(const char* path, uint32_t n) {
    std::string err;
    auto disk = vfs::open_qcow2_disk(path, err);
    systems::xbox::FatxVolume vol;
    if (!disk || !vol.open(*disk, 0, DISK)) { fprintf(stderr, "open: %s\n", err.c_str()); return 1; }
    std::vector<uint8_t> buf(FILE_BYTES);
    for (uint32_t f = 0; f <= n; ++f) {
        systems::xbox::FatxVolume::Entry e;
        const bool found = vol.find(systems::xbox::FatxVolume::ROOT, "f" + std::to_string(f), &e);
        if (f == n) {
            if (found) { fprintf(stderr, "f%u exists\n", f); return 1; }
            break;
        }
        if (!found || e.size != FILE_BYTES || !disk->read_exact(vol.cluster_offset(e.first), buf.data(), buf.size())) {
            fprintf(stderr, "f%u missing or unreadable\n", f);
            return 1;
        }
        for (uint64_t i = 0; i < FILE_BYTES; ++i)
            if (buf[i] != pattern(f, i)) { fprintf(stderr, "f%u differs at %llu\n", f, (unsigned long long)i); return 1; }
    }
    printf("checked %u files\n", n);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "write")) return write_files(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "check")) return check_files(argv[2], uint32_t(strtoul(argv[3], nullptr, 10)));
    fprintf(stderr, "usage: test_stop_request write <disk.qcow2> | check <disk.qcow2> <N>\n");
    return 2;
}
