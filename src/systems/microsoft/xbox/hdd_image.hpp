#pragma once
// hdd_image.hpp — a raw hard-disk image file as the machine's hard disk.
//
// The file is memory-mapped read-write and shared, so the guest's writes
// land in it (the host writes dirty pages back; sparse files stay sparse
// where the guest never writes).  The ATA device reads and writes the
// mapping like the generated in-memory disk (AtaDevice::image_data).
#include <cstddef>
#include <cstdint>
#include <string>

namespace systems::inline microsoft::xbox {

class HddImageFile {
public:
    HddImageFile() = default;
    HddImageFile(const HddImageFile&) = delete;
    HddImageFile& operator=(const HddImageFile&) = delete;
    ~HddImageFile() { close(); }

    // Map `path` (a whole number of 512-byte sectors).  False with `err`
    // set when it cannot be opened or mapped.
    bool open(const std::string& path, std::string& err);
    // Create `path` (which must not exist) as a sparse file of `size`
    // zero bytes: the host allocates only what is written.  False with
    // `err` set when it cannot be created.
    static bool create_sparse(const std::string& path, uint64_t size, std::string& err);
    void close();
    uint8_t* data() const { return data_; }
    uint64_t size() const { return size_; }

private:
    uint8_t* data_ = nullptr;
    uint64_t size_ = 0;
#ifdef _WIN32
    void* file_ = nullptr;
    void* mapping_ = nullptr;
#else
    int fd_ = -1;
#endif
};

} // namespace systems::xbox
