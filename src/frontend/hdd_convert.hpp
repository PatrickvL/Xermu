#pragma once
// ---------------------------------------------------------------------------
// frontend/hdd_convert.hpp — Settings' "Convert to qcow2" for a raw hard disk
// image: vfs::qcow2_from_raw on a thread of its own (copy, read back and
// compare), the raw image deleted afterwards only when asked to and only
// after the copy was verified.
// ---------------------------------------------------------------------------
#include "frontend/paths.hpp"
#include "vfs/qcow2_image.hpp"

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

namespace frontend {

class HddConvert {
public:
    struct Result {
        bool ok = false;
        std::string src, dst, message;   // message: the error, or what was done
    };

    bool running() const { return job_ && !job_->finished; }
    // Copied and compared so far, 0-1.
    float progress() const {
        return job_ && job_->total ? float(double(job_->done) / double(job_->total)) : 0.0f;
    }

    // Starts converting `src` to `dst` (false if one runs already).
    bool start(const std::string& src, const std::string& dst, bool delete_src) {
        if (running()) return false;
        job_ = std::make_shared<Job>();
        job_->result.src = src;
        job_->result.dst = dst;
        std::error_code ec;
        job_->total = 2 * std::filesystem::file_size(path_from_utf8(src), ec);
        std::thread([job = job_, delete_src] { run(*job, delete_src); }).detach();
        return true;
    }

    // The result once, when the conversion has ended.
    bool take(Result& out) {
        if (!job_ || !job_->finished) return false;
        out = std::move(job_->result);
        job_.reset();
        return true;
    }

private:
    struct Job {
        std::atomic<uint64_t> done{0};
        uint64_t total = 0;
        Result result;
        std::atomic<bool> finished{false};
    };

    static void run(Job& job, bool delete_src) {
        Result& r = job.result;
        r.ok = vfs::qcow2_from_raw(r.src, r.dst, &job.done, r.message);
        if (r.ok) {
            r.message = "Converted to " + r.dst + " (verified)";
            std::error_code ec;
            if (delete_src && std::filesystem::remove(path_from_utf8(r.src), ec)) r.message += "; " + r.src + " deleted";
            else if (delete_src) r.message += "; " + r.src + " could not be deleted";
        }
        job.finished = true;
    }

    std::shared_ptr<Job> job_;
};

// The qcow2 path a raw image converts to: its extension replaced by .qcow2.
inline std::string qcow2_path_for(const std::string& raw) {
    std::filesystem::path p = path_from_utf8(raw);
    p.replace_extension(".qcow2");
    return path_to_utf8(p);
}

} // namespace frontend
