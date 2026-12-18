// hdd_image.cpp — HddImageFile: a raw disk image mapped read-write.
#include "systems/microsoft/xbox/hdd_image.hpp"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <winioctl.h>
#else
#  include <cerrno>
#  include <cstring>
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace systems::inline microsoft::xbox {

namespace {
bool size_ok(uint64_t size, const std::string& path, std::string& err) {
    if (size == 0 || size % 512 != 0) {
        err = path + ": not a whole number of 512-byte sectors";
        return false;
    }
    return true;
}
} // namespace

#ifdef _WIN32

bool HddImageFile::open(const std::string& path, std::string& err) {
    close();
    const int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(size_t(wn > 0 ? wn : 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wn);
    HANDLE f = CreateFileW(wpath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        err = path + ": cannot open it for reading and writing";
        return false;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || !size_ok(uint64_t(sz.QuadPart), path, err)) {
        if (err.empty()) err = path + ": cannot read its size";
        CloseHandle(f);
        return false;
    }
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    void* p = m ? MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 0) : nullptr;
    if (!p) {
        err = path + ": cannot map it";
        if (m) CloseHandle(m);
        CloseHandle(f);
        return false;
    }
    file_ = f;
    mapping_ = m;
    data_ = static_cast<uint8_t*>(p);
    size_ = uint64_t(sz.QuadPart);
    return true;
}

bool HddImageFile::create_sparse(const std::string& path, uint64_t size, std::string& err) {
    const int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(size_t(wn > 0 ? wn : 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wn);
    HANDLE f = CreateFileW(wpath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        err = path + ": cannot create it";
        return false;
    }
    DWORD ret = 0;
    DeviceIoControl(f, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr);   // not sparse on FAT: still works
    LARGE_INTEGER end;
    end.QuadPart = LONGLONG(size);
    const bool ok = SetFilePointerEx(f, end, nullptr, FILE_BEGIN) && SetEndOfFile(f);
    CloseHandle(f);
    if (!ok) {
        err = path + ": cannot set its size";
        DeleteFileW(wpath.c_str());
    }
    return ok;
}

void HddImageFile::close() {
    if (data_) {
        FlushViewOfFile(data_, 0);
        UnmapViewOfFile(data_);
    }
    if (mapping_) CloseHandle(static_cast<HANDLE>(mapping_));
    if (file_) CloseHandle(static_cast<HANDLE>(file_));
    data_ = nullptr;
    mapping_ = file_ = nullptr;
    size_ = 0;
}

#else

bool HddImageFile::open(const std::string& path, std::string& err) {
    close();
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        err = path + ": " + strerror(errno);
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !size_ok(uint64_t(st.st_size), path, err)) {
        if (err.empty()) err = path + ": " + strerror(errno);
        ::close(fd);
        return false;
    }
    void* p = mmap(nullptr, size_t(st.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        err = path + ": cannot map it: " + strerror(errno);
        ::close(fd);
        return false;
    }
    fd_ = fd;
    data_ = static_cast<uint8_t*>(p);
    size_ = uint64_t(st.st_size);
    return true;
}

bool HddImageFile::create_sparse(const std::string& path, uint64_t size, std::string& err) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        err = path + ": " + strerror(errno);
        return false;
    }
    const bool ok = ftruncate(fd, off_t(size)) == 0;
    if (!ok) err = path + ": cannot set its size: " + strerror(errno);
    ::close(fd);
    if (!ok) ::unlink(path.c_str());
    return ok;
}

void HddImageFile::close() {
    if (data_) {
        msync(data_, size_t(size_), MS_ASYNC);
        munmap(data_, size_t(size_));
    }
    if (fd_ >= 0) ::close(fd_);
    data_ = nullptr;
    fd_ = -1;
    size_ = 0;
}

#endif

} // namespace systems::xbox
