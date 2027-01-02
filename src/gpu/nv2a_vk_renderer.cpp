// ---------------------------------------------------------------------------
// nv2a_vk_renderer.cpp — GPU-driven NV2A renderer implementation.
// ---------------------------------------------------------------------------

#include "nv2a_fetch.hpp"         // (nv2a_color_bpp, nv2a_zeta_bpp)
#include "nv2a_ram_mirror.hpp"
#include "nv2a_vk_renderer.hpp"
#include "nv2a_shaders.hpp"       // precompiled SPIR-V
#include "costselftest.vert.glsl.h"
#include "costselftest.frag.glsl.h"
#include <algorithm>
#include <functional>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <semaphore>
#include <thread>
#include "cpu/log.hpp"
#include "gpu/gpu_fault.hpp"
#include "gpu/nv2a_glsl_cpp.hpp"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#ifdef __GLIBC__
#include <malloc.h>   // (malloc_trim)
#endif
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// SPIRV-Tools' optimiser over a module (specialize_spirv()): the spec constants'
// defaults set and frozen, then the passes.  false: it failed, or SPIRV-Tools is
// not built in (CMake XERMU_SPIRV_OPT=OFF: macOS, whose MoltenVK goes through MSL
// and folds function constants itself), as spirv_opt_built_in() says.
#ifdef XERMU_SPIRV_OPT
#include <spirv-tools/optimizer.hpp>
namespace {
constexpr bool spirv_opt_built_in() { return true; }
bool run_spirv_opt(const uint32_t* words, size_t n, const std::unordered_map<uint32_t, std::string>& values,
                   const std::vector<std::string>& flags, std::vector<uint32_t>& out) {
    spvtools::Optimizer opt(SPV_ENV_VULKAN_1_2);
    opt.SetMessageConsumer([](spv_message_level_t, const char*, const spv_position_t&, const char*) {});
    opt.RegisterPass(spvtools::CreateSetSpecConstantDefaultValuePass(values));
    opt.RegisterPass(spvtools::CreateFreezeSpecConstantValuePass());
    if (!opt.RegisterPassesFromFlags(flags)) return false;
    spvtools::ValidatorOptions vo;
    spvtools::OptimizerOptions oo;
    oo.set_run_validator(false);
    oo.set_validator_options(vo);
    return opt.Run(words, n, &out, oo);
}
}
#else
namespace {
constexpr bool spirv_opt_built_in() { return false; }
bool run_spirv_opt(const uint32_t*, size_t, const std::unordered_map<uint32_t, std::string>&,
                   const std::vector<std::string>&, std::vector<uint32_t>&) { return false; }
}
#endif

// The spirv-spec cache's files: a header (magic, word count, FNV-1a of the
// words), then the words.  A file that is cut short or not what was written
// (read_spec_file(): false) is deleted, and the variant is specialised again.
namespace {
struct SpecFileHeader {
    uint32_t magic, words;
    uint64_t hash;
};
constexpr uint32_t SPEC_FILE_MAGIC = 0x31565053u;   // "SPV1"
uint64_t fnv1a64(const void* data, size_t bytes) {
    uint64_t h = 1469598103934665603ull;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}
uint64_t spec_words_hash(const uint32_t* w, size_t n) { return fnv1a64(w, n * 4); }
SpecFileHeader spec_file_header(const std::vector<uint32_t>& w) {
    return { SPEC_FILE_MAGIC, uint32_t(w.size()), spec_words_hash(w.data(), w.size()) };
}
bool read_spec_file(const std::string& path, std::vector<uint32_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    SpecFileHeader h = {};
    std::error_code ec;   // (the file's size first: nothing allocated from a bad header)
    bool ok = std::fread(&h, sizeof h, 1, f) == 1 && h.magic == SPEC_FILE_MAGIC && h.words > 5 &&
              h.words < (64u << 20) &&   // (a variant: ~250k words)
              std::filesystem::file_size(path, ec) == sizeof h + uintmax_t(h.words) * 4u && !ec;
    if (ok) {
        out.resize(h.words);
        ok = std::fread(out.data(), 4, out.size(), f) == out.size() && std::fgetc(f) == EOF &&
             out[0] == 0x07230203u && spec_words_hash(out.data(), out.size()) == h.hash;
    }
    std::fclose(f);
    if (!ok) {
        out.clear();
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(path), ec);
    }
    return ok;
}
}

namespace systems::inline microsoft::xbox {

namespace {

// A folder of Xermu's cache directory, next to the VFS cache (vfs.cpp
// default_cache_dir()); the knob named overrides it ("0": none).  "" when none.
std::string xermu_cache_dir(const char* knob, const char* name) {
    if (const char* e = getenv(knob); e && *e) return std::string(e[0] == '0' && !e[1] ? "" : e);
#if defined(_WIN32)
    if (const char* e = getenv("LOCALAPPDATA"); e && *e) return std::string(e) + "\\Xermu\\cache\\" + name;
#elif defined(__APPLE__)
    if (const char* e = getenv("HOME"); e && *e) return std::string(e) + "/Library/Caches/Xermu/" + name;
#else
    if (const char* e = getenv("XDG_CACHE_HOME"); e && *e) return std::string(e) + "/xermu/" + name;
    if (const char* e = getenv("HOME"); e && *e) return std::string(e) + "/.cache/xermu/" + name;
#endif
    return std::string();
}

// A cache folder's files with the extension trimmed to the knob's MB (default
// 1024), the least recently used first (a hit touches its file), down to three
// quarters of it.  Once per folder and run.
void trim_cache_dir(const std::string& dir, const char* ext, const char* mb_knob) {
    if (dir.empty()) return;
    const char* e = getenv(mb_knob);
    const uint64_t cap = uint64_t(e && *e ? std::strtoull(e, nullptr, 10) : 1024ull) << 20;
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, std::pair<fs::path, uint64_t>>> files;
    uint64_t total = 0;
    for (fs::directory_iterator it(fs::path(dir), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->path().extension() != ext) continue;
        const uint64_t sz = it->file_size(ec);
        files.push_back({ it->last_write_time(ec), { it->path(), sz } });
        total += sz;
    }
    if (total <= cap) return;
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& f : files) {
        if (total <= cap / 4 * 3) break;
        if (fs::remove(f.second.first, ec)) total -= f.second.second;
    }
}

// A cache file written whole or not at all: a temporary file of this writer's
// own (process, thread, sequence: two emulators may share the folder), then
// renamed over the old one (a crash leaves the old one).
bool write_cache_file(const std::string& dir, const std::string& path, const void* a, size_t a_len,
                      const void* b = nullptr, size_t b_len = 0) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(fs::path(dir), ec);
    static std::atomic<uint32_t> seq{0};
#ifdef _WIN32
    const unsigned long pid = GetCurrentProcessId();
#else
    const unsigned long pid = (unsigned long)getpid();
#endif
    const std::string tmp = path + "." + std::to_string(pid) + "." +
                            std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + "." +
                            std::to_string(seq++) + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(a, 1, a_len, f) == a_len && (!b_len || std::fwrite(b, 1, b_len, f) == b_len);
    ok = std::fclose(f) == 0 && ok;
    if (ok) fs::rename(fs::path(tmp), fs::path(path), ec);
    if (!ok || ec) { fs::remove(fs::path(tmp), ec); return false; }
    return true;
}

// A variant worker: its builds pass Nv2aVkRenderer::pipe_cache_turnstile
// (the render thread's do not, so that it never waits for a save's turn).
thread_local bool tl_pipe_cache_turnstile = false;
int64_t steady_ticks() { return std::chrono::steady_clock::now().time_since_epoch().count(); }

// The draw fragment shader's variants pre-specialised (fs_pre_specialize:
// drivers that do not fold specialisation constants themselves): the
// constants written into the module (SPIRV-Tools: set the defaults, freeze
// them) and the module optimised (inlining, constant propagation, dead
// branches and code removed) before the driver sees it.  Intel's Windows
// driver (IGC) does not fold them this far: Ford Racing 2's variants were
// ~11k SIMD8 instructions with ~6 KB of scratch per thread, ~1k and none
// pre-specialised (draw 13.3 -> 2.4 ns per fragment, Iris Xe).  On
// failure or timeout: the module as built.
enum class SpecResult { ok, failed, timed_out };

// The optimiser's deadline per variant.  SPIRV-Tools cannot be cancelled, and
// a pass that never ends must hold neither the variant worker nor exit
// (fs_stop() joins the workers): SPIRV-Tools f289d047 did not finish one of
// these in 25 minutes.  v2026.3.rc1 takes ~2 s per variant, ~5 s cold with the
// emulator running beside it (i7-1370P).
constexpr std::chrono::seconds SPEC_DEADLINE{45};

SpecResult specialize_spirv(const uint32_t* words, size_t n, const VkSpecializationInfo& si, std::vector<uint32_t>& out) {
    // The module's boolean spec constants (OpSpecConstantTrue / False with a SpecId): SPIRV-Tools
    // takes their values as "true" / "false" (a bit pattern leaves them at their default).
    std::unordered_map<uint32_t, uint32_t> spec_id_of;   // (result id -> SpecId)
    std::vector<uint32_t> bool_ids;
    for (size_t i = 5; i < n;) {
        const uint32_t wc = words[i] >> 16, op = words[i] & 0xFFFFu;
        if (wc == 0 || i + wc > n) break;
        if (op == 71u && wc >= 4 && words[i + 2] == 1u) spec_id_of[words[i + 1]] = words[i + 3];   // OpDecorate SpecId
        if ((op == 48u || op == 49u) && wc >= 3) bool_ids.push_back(words[i + 2]);                  // OpSpecConstantTrue / False
        i += wc;
    }
    std::unordered_map<uint32_t, bool> is_bool;
    for (uint32_t id : bool_ids)
        if (auto it = spec_id_of.find(id); it != spec_id_of.end()) is_bool[it->second] = true;
    std::unordered_map<uint32_t, std::string> values;
    for (uint32_t i = 0; i < si.mapEntryCount; ++i) {
        const VkSpecializationMapEntry& e = si.pMapEntries[i];
        uint32_t v = 0;
        std::memcpy(&v, static_cast<const uint8_t*>(si.pData) + e.offset, std::min<size_t>(e.size, 4));
        values[e.constantID] = is_bool.count(e.constantID) ? std::string(v ? "true" : "false") : std::to_string(v);
    }
    if (const char* d = getenv("XERMU_VK_SPECIALIZE_DUMP")) {   // (offline pass tuning: spirv-opt input)
        static std::atomic<uint32_t> seq{0};
        std::string base = std::string(d) + "/fs_" + std::to_string(seq++);
        if (FILE* f = std::fopen((base + ".spv").c_str(), "wb")) { std::fwrite(words, 4, n, f); std::fclose(f); }
        if (FILE* f = std::fopen((base + ".spec").c_str(), "w")) {
            for (const auto& [id, v] : values) {
                char kv[48];
                const int len = std::snprintf(kv, sizeof kv, "%u:%s ", id, v.c_str());
                if (len > 0) std::fwrite(kv, 1, std::min<size_t>(size_t(len), sizeof kv - 1), f);
            }
            std::fclose(f);
        }
    }
    // The passes after the freeze: XERMU_VK_SPECIALIZE_PASSES (spirv-opt flags, space-separated),
    // else everything inlined, the constants propagated, dead branches and code removed (the
    // full -O set costs ~10 s per variant, this ~2 s; the driver makes the same size of both).
    static const std::string flag_text = [] {
        const char* e = getenv("XERMU_VK_SPECIALIZE_PASSES");
        return std::string(e && *e ? e
            : "--fold-spec-const-op-composite --merge-return --inline-entry-points-exhaustive "
              "--eliminate-dead-functions --private-to-local --eliminate-local-single-block "
              "--eliminate-local-single-store --ccp --eliminate-dead-branches --merge-blocks "
              "--eliminate-dead-code-aggressive --ssa-rewrite --ccp --eliminate-dead-branches "
              "--merge-blocks --eliminate-dead-code-aggressive --scalar-replacement=0 --ssa-rewrite --ccp "
              "--simplify-instructions --eliminate-dead-branches --merge-blocks --eliminate-dead-code-aggressive");
    }();
    static const std::vector<std::string> flags = [] {
        std::vector<std::string> v;
        for (size_t i = 0; i < flag_text.size();) {
            size_t j = flag_text.find(' ', i);
            if (j == std::string::npos) j = flag_text.size();
            if (j > i) v.push_back(flag_text.substr(i, j - i));
            i = j + 1;
        }
        return v;
    }();
    // The disk cache, next to the VFS cache in Xermu's cache directory (XERMU_VK_SPEC_CACHE
    // overrides it, "0": off): the result keyed by the module, the constants and the passes,
    // so that each variant is optimised once per machine.
    static const std::string cache_dir = xermu_cache_dir("XERMU_VK_SPEC_CACHE", "spirv-spec");
    // (Once per run: trimmed to XERMU_VK_SPEC_CACHE_MB; a variant's file is ~1 MB.)
    static const bool trimmed = (trim_cache_dir(cache_dir, ".spv", "XERMU_VK_SPEC_CACHE_MB"), true);
    (void)trimmed;
    // The key: the module, the constants and the passes.
    uint64_t h = 1469598103934665603ull;
    {
        auto mix = [&](const void* p, size_t len) {
            for (size_t i = 0; i < len; ++i) { h ^= static_cast<const uint8_t*>(p)[i]; h *= 1099511628211ull; }
        };
        mix(words, n * 4);
        std::vector<std::pair<uint32_t, std::string>> kv(values.begin(), values.end());
        std::sort(kv.begin(), kv.end());
        for (const auto& [id, v] : kv) { mix(&id, sizeof id); mix(v.data(), v.size()); mix(":", 1); }
        mix(flag_text.data(), flag_text.size());
        mix("v3", 2);   // (v1: boolean constants left at their defaults; v2: no file header)
    }
    // The keys that timed out this session: the module as built from then on (not kept on disk).
    static std::mutex timed_out_mu;
    static std::unordered_set<uint64_t> timed_out;
    {
        std::lock_guard<std::mutex> lk(timed_out_mu);
        if (timed_out.count(h)) return SpecResult::timed_out;
    }
    std::string cache_file;
    if (!cache_dir.empty()) {
        char name[32];
        std::snprintf(name, sizeof name, "/%016llx.spv", static_cast<unsigned long long>(h));
        cache_file = cache_dir + name;
        if (read_spec_file(cache_file, out)) {   // (used: the trim keeps it longest)
            std::error_code ec;
            std::filesystem::last_write_time(std::filesystem::path(cache_file),
                                             std::filesystem::file_time_type::clock::now(), ec);
            return SpecResult::ok;
        }
    }
    // The optimiser on a thread of its own, waited for until SPEC_DEADLINE.  The thread owns
    // everything it touches (the job: its input, output, constants, passes and the abandoned
    // flag); past the deadline it is left to finish, or not, alone and drops its result: no
    // cache write, nothing of the renderer's.  Exit does not wait for it.
    struct Job {
        std::vector<uint32_t> in, out;
        std::unordered_map<uint32_t, std::string> values;
        std::vector<std::string> flags;
        std::mutex m;
        std::condition_variable cv;
        bool done = false, ok = false;
        std::atomic<bool> abandoned{false};
    };
    auto job = std::make_shared<Job>();
    job->in.assign(words, words + n);
    job->values = values;
    job->flags = flags;
    std::thread([job] {
        const bool ok = run_spirv_opt(job->in.data(), job->in.size(), job->values, job->flags, job->out);
        if (job->abandoned.load(std::memory_order_acquire)) return;   // (its data goes with the last owner)
        {
            std::lock_guard<std::mutex> lk(job->m);
            job->ok = ok;
            job->done = true;
        }
        job->cv.notify_one();
    }).detach();
    {
        std::unique_lock<std::mutex> lk(job->m);
        if (!job->cv.wait_for(lk, SPEC_DEADLINE, [&] { return job->done; })) {
            job->abandoned.store(true, std::memory_order_release);
            lk.unlock();
            std::lock_guard<std::mutex> tl(timed_out_mu);
            timed_out.insert(h);
            return SpecResult::timed_out;
        }
    }
    if (!job->ok) return SpecResult::failed;
    out = std::move(job->out);
    if (!cache_file.empty()) {
        const SpecFileHeader hdr = spec_file_header(out);
        write_cache_file(cache_dir, cache_file, &hdr, sizeof hdr, out.data(), out.size() * 4);
    }
    return SpecResult::ok;
}

// The host's physical RAM in bytes, 0 when unknown.
uint64_t host_ram_bytes() {
#ifdef _WIN32
    MEMORYSTATUSEX m = {};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? m.ullTotalPhys : 0;
#else
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    return pages > 0 && page > 0 ? uint64_t(pages) * uint64_t(page) : 0;
#endif
}

void vk_check(VkResult r, const char* msg) {
    if (r != VK_SUCCESS)
        xlog::print(xlog::Level::error, "[nv2a_vk] %s failed: %d\n", msg, (int)r);
}

VkShaderModule create_shader(VkDevice dev, const uint32_t* code, size_t words) {
    VkShaderModuleCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = words * sizeof(uint32_t);
    ci.pCode = code;
    VkShaderModule sm = VK_NULL_HANDLE;
    vk_check(vkCreateShaderModule(dev, &ci, nullptr, &sm), "vkCreateShaderModule");
    return sm;
}

// Push constants shared by all pipelines (16 bytes).
struct PushConstants {
    uint32_t a, b, c, d;
};

// Surface pass modes (surface.comp).
constexpr uint32_t SURFACE_LOAD  = 0;
constexpr uint32_t SURFACE_STORE = 1;
constexpr uint32_t SURFACE_CLEAR = 2;
constexpr uint32_t SURFACE_CULL  = 3;   // draw command slots past the draw count
constexpr uint32_t SURFACE_STORE_ROWS = 4;   // the store, one workgroup per row

void barrier_all(VkCommandBuffer cmd) {
    VkMemoryBarrier bar = {};
    bar.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    bar.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 1, &bar, 0, nullptr, 0, nullptr);
}

} // namespace

uint32_t Nv2aVkRenderer::find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mem_props;
    vkGetPhysicalDeviceMemoryProperties(physical, &mem_props);
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & props) == props)
            return i;
    }
    return UINT32_MAX;
}

namespace {
// XERMU_VK_DISABLE: comma-separated optional features to leave off (testing
// the fallbacks on a device that has them): interlock, dic
// (drawIndirectCount), mdi (multiDrawIndirect), import (host memory),
// depthclamp, all.
bool vk_feature_disabled(const char* name) {
    const char* e = getenv("XERMU_VK_DISABLE");
    if (!e || !*e) return false;
    size_t len = strlen(name);
    for (const char* p = e; *p;) {
        const char* q = strchr(p, ',');
        size_t n = q ? size_t(q - p) : strlen(p);
        if ((n == len && strncmp(p, name, n) == 0) || (n == 3 && strncmp(p, "all", 3) == 0))
            return true;
        if (!q) break;
        p = q + 1;
    }
    return false;
}
} // namespace

bool Nv2aVkRenderer::prepare_device(VkPhysicalDevice phys, DeviceSetup& setup) {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    setup.caps = {};
    setup.extension_count = 0;
    if (props.apiVersion < VK_API_VERSION_1_2) {
        // (The shaders are SPIR-V 1.5, the feature query is Vulkan 1.2's.)
        xlog::print(xlog::Level::warning, "[nv2a_vk] %s: Vulkan %u.%u; the NV2A renderer needs Vulkan 1.2\n",
                    props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
                    VK_API_VERSION_MINOR(props.apiVersion));
        setup.features = {};
        setup.features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        return false;
    }

    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr);
    VkExtensionProperties* exts = new VkExtensionProperties[n ? n : 1];
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &n, exts);
    bool interlock_ext = false, host_memory_ext = false, portability_subset = false, exec_props_ext = false, locations_ext = false;
    for (uint32_t i = 0; i < n; ++i) {
        if (strcmp(exts[i].extensionName, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME) == 0) exec_props_ext = true;
        // MoltenVK (macOS): a portability implementation, which must be
        // enabled as such when it says so.
        if (strcmp(exts[i].extensionName, "VK_KHR_portability_subset") == 0) portability_subset = true;
        if (strcmp(exts[i].extensionName, DEVICE_EXTENSION_HOST_MEMORY) == 0) host_memory_ext = true;
        if (strcmp(exts[i].extensionName, DEVICE_EXTENSION_INTERLOCK) == 0) interlock_ext = true;
        if (strcmp(exts[i].extensionName, DEVICE_EXTENSION_SAMPLE_LOCATIONS) == 0) locations_ext = true;
    }
    delete[] exts;

    // Query, then request exactly what the renderer uses.
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT il = {};
    il.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT;
    VkPhysicalDeviceVulkan12Features v12 = {};
    v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    v12.pNext = interlock_ext ? &il : nullptr;
    VkPhysicalDeviceFeatures2 f2 = {};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &v12;
    vkGetPhysicalDeviceFeatures2(phys, &f2);

    // Required: the raster operations are storage-image writes (and the
    // occlusion count an atomic) in the fragment shader.
    bool ok = f2.features.fragmentStoresAndAtomics;
    if (!ok)
        xlog::print(xlog::Level::warning, "[nv2a_vk] %s lacks fragmentStoresAndAtomics, which the NV2A renderer "
                                          "requires\n", props.deviceName);

    const bool enough_draws = props.limits.maxDrawIndirectCount >= GpuBufferLayout::MAX_DRAWS;
    Capabilities& c = setup.caps;
    c.supported = ok;
    c.host_memory = host_memory_ext && !vk_feature_disabled("import");
    c.interlock = interlock_ext && il.fragmentShaderPixelInterlock &&
                  !vk_feature_disabled("interlock");
    c.draw_indirect_count = v12.drawIndirectCount && enough_draws && !vk_feature_disabled("dic");
    c.multi_draw_indirect = f2.features.multiDrawIndirect && enough_draws &&
                            !vk_feature_disabled("mdi");
    c.depth_clamp = f2.features.depthClamp && !vk_feature_disabled("depthclamp");
    c.bc_textures = f2.features.textureCompressionBC && !vk_feature_disabled("bc");
    c.host_images = c.interlock && v12.shaderSampledImageArrayNonUniformIndexing && v12.runtimeDescriptorArray &&
                    props.limits.maxPerStageDescriptorSampledImages >= 64 &&
                    props.limits.maxDescriptorSetSampledImages >= 64 && !vk_feature_disabled("hostimg");
    {
        // (Fewer than 1024 host image slots beside the 16 other sampled images: Road Rage evicted
        // and re-made host images all the time with 184, each drop waiting for the GPU.)
        VkPhysicalDeviceVulkan12Properties p12 = {};
        p12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
        VkPhysicalDeviceProperties2 pp2 = {};
        pp2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        pp2.pNext = &p12;
        vkGetPhysicalDeviceProperties2(phys, &pp2);
        const uint32_t plain = std::min(props.limits.maxPerStageDescriptorSampledImages,
                                        props.limits.maxDescriptorSetSampledImages);
        const uint32_t uab = std::min({ p12.maxPerStageDescriptorUpdateAfterBindSampledImages,
                                        p12.maxDescriptorSetUpdateAfterBindSampledImages,
                                        p12.maxPerStageUpdateAfterBindResources });
        c.host_images_uab = c.host_images && v12.descriptorBindingSampledImageUpdateAfterBind &&
                            plain < 1024u + 16u && uab >= 1024u + 64u && !vk_feature_disabled("uab");
    }
    c.timeline = v12.timelineSemaphore && !vk_feature_disabled("timeline");
    {
        // Anti-aliased surfaces on the pixel grid (Capabilities::msaa_modes).
        VkPhysicalDeviceSampleLocationsPropertiesEXT sl = {};
        sl.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 pp2 = {};
        pp2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        pp2.pNext = locations_ext ? &sl : nullptr;
        vkGetPhysicalDeviceProperties2(phys, &pp2);
        const VkSampleCountFlags fb = props.limits.framebufferNoAttachmentsSampleCounts;
        // (Positions 0 and 1/2 of the pixel: a range from 0, one sub-pixel bit.)
        const bool locations = locations_ext && sl.sampleLocationCoordinateRange[0] == 0.0f &&
                               sl.sampleLocationCoordinateRange[1] >= 0.5f && sl.sampleLocationSubPixelBits >= 1 &&
                               sl.maxSampleLocationGridSize.width >= 1 && sl.maxSampleLocationGridSize.height >= 1 &&
                               !vk_feature_disabled("samplelocations");
        const bool loc = locations && (sl.sampleLocationSampleCounts & VK_SAMPLE_COUNT_2_BIT) &&
                         (sl.sampleLocationSampleCounts & VK_SAMPLE_COUNT_4_BIT);
        const bool grid = c.interlock && c.draw_indirect_count && !vk_feature_disabled("msaa");
        if (grid && (fb & VK_SAMPLE_COUNT_2_BIT) && (loc || props.limits.standardSampleLocations))
            c.msaa_modes |= 1u << NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_CENTER_CORNER_2;
        if (grid && (fb & VK_SAMPLE_COUNT_4_BIT) && loc)
            c.msaa_modes |= 1u << NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_SQUARE_OFFSET_4;
        c.sample_locations = c.msaa_modes && loc;
        c.variable_ms_rate = f2.features.variableMultisampleRate;
    }

    if (portability_subset) setup.add_extension("VK_KHR_portability_subset");
    if (c.host_memory) setup.add_extension(DEVICE_EXTENSION_HOST_MEMORY);
    if (c.interlock) setup.add_extension(DEVICE_EXTENSION_INTERLOCK);
    if (c.sample_locations) setup.add_extension(DEVICE_EXTENSION_SAMPLE_LOCATIONS);
    setup.interlock = {};
    setup.interlock.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT;
    setup.interlock.fragmentShaderPixelInterlock = c.interlock;
    setup.vk12 = {};
    setup.vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    setup.vk12.pNext = c.interlock ? &setup.interlock : nullptr;
    setup.vk12.drawIndirectCount = c.draw_indirect_count;
    setup.vk12.shaderSampledImageArrayNonUniformIndexing = c.host_images;
    setup.vk12.runtimeDescriptorArray = c.host_images;
    setup.vk12.descriptorBindingSampledImageUpdateAfterBind = c.host_images_uab;
    setup.vk12.timelineSemaphore = c.timeline;
    setup.features = {};
    setup.features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    setup.features.pNext = &setup.vk12;
    setup.features.features.fragmentStoresAndAtomics = f2.features.fragmentStoresAndAtomics;
    setup.features.features.multiDrawIndirect = c.multi_draw_indirect;
    setup.features.features.depthClamp = c.depth_clamp;
    setup.features.features.variableMultisampleRate = c.variable_ms_rate && c.msaa_modes;
    const char* ps = std::getenv("XERMU_VK_PIPELINE_STATS");
    c.pipeline_stats = exec_props_ext && ps && *ps == '1';
    if (c.pipeline_stats) {
        setup.add_extension(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
        setup.exec_props = {};
        setup.exec_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR;
        setup.exec_props.pipelineExecutableInfo = VK_TRUE;
        setup.exec_props.pNext = setup.vk12.pNext;
        setup.vk12.pNext = &setup.exec_props;
    }
    setup.features.features.textureCompressionBC = c.bc_textures;

    xlog::print(xlog::Level::info, "[nv2a_vk] device: %s (Vulkan %u.%u.%u, driver 0x%08X)\n", props.deviceName,
                VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
                VK_API_VERSION_PATCH(props.apiVersion), props.driverVersion);
    xlog::print(xlog::Level::info, "[nv2a_vk] anti-aliased surfaces: CENTER_CORNER_2 %s, SQUARE_OFFSET_4 %s\n",
                !(c.msaa_modes & 2u) ? "per sample" : c.sample_locations ? "on the pixel grid" : "on the pixel grid (standard positions)",
                (c.msaa_modes & 4u) ? "on the pixel grid" : "per sample");
    xlog::print(xlog::Level::info, "[nv2a_vk] path: raster ops %s; draws %s; guest RAM %s; depth range %s; host images %s\n",
                c.interlock ? "in an ordered pixel interlock"
                            : "under a per-pixel spinlock (portable shader)",
                !c.interlock ? "one call per slot with a barrier after each, unused slots culled"
                : c.draw_indirect_count ? "by indirect count"
                : c.multi_draw_indirect ? "fixed max count, unused slots culled"
                                        : "one call per slot, unused slots culled",
                c.host_memory ? "import when possible" : "mirrored (copy mode)",
                c.depth_clamp ? "culled / clamped per pixel" : "clipped by Vulkan",
                !c.host_images      ? "off"
                : c.host_images_uab ? "on, array update-after-bind"
                                    : "on");
    // Profiling only: draw-pass vertex / primitive / fragment counts.
    bool stats = Nv2aVkProfiler::requested() && f2.features.pipelineStatisticsQuery;
    setup.features.features.pipelineStatisticsQuery = stats;
    Nv2aVkProfiler::stats_feature_enabled() = stats;
    return ok;
}

// ---------------------------------------------------------------------------
// Buffers
// ---------------------------------------------------------------------------

bool Nv2aVkRenderer::create_state_buffer() {
    // Slot 0 (see state_slots); the others come with arm_state_slots().
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical, &props);
    const VkDeviceSize align = std::max<VkDeviceSize>(props.limits.minStorageBufferOffsetAlignment, 4096);
    state_stride = (VkDeviceSize(slot_size()) + align - 1) / align * align;
    state_slots = 1;
    VkBufferCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size  = slot_size();
    ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    vk_check(vkCreateBuffer(device, &ci, nullptr, &state_buffer), "state buffer");
    if (!state_buffer) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, state_buffer, &req);
    const uint32_t mt = find_memory_type(req.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    if (vkAllocateMemory(device, &ai, nullptr, &state_memory) != VK_SUCCESS || !state_memory) {
        state_memory = VK_NULL_HANDLE;
        xlog::print(xlog::Level::error, "[nv2a_vk] no memory for the state buffer\n");
        return false;
    }
    // The constant tables (binding 12, nv2a_tables.glsl), filled once.
    if (!arena_alloc(const_tables, Nv2aCpuPusher::CONST_TABLE_DWORDS)) return false;
    Nv2aCpuPusher::fill_const_tables(const_tables.ptr);
    // The arena data of slot 0 (without the memory: the arena off).
    if (!arena_alloc(arena_dummy, 1024)) return false;
    if (vertex_arena_on && !arena_alloc(arena_data[0], arena_want)) {
        xlog::print(xlog::Level::warning, "[nv2a_vk] no memory for the vertex arena: off\n");
        vertex_arena_on = false;
    }
    vk_check(vkBindBufferMemory(device, state_buffer, state_memory, 0), "bind state");
    vk_check(vkMapMemory(device, state_memory, 0, VK_WHOLE_SIZE, 0, &state_ptr), "map state");
    if (!state_ptr) return false;
    state_base = static_cast<uint8_t*>(state_ptr);
    state_slot = 0;
    Nv2aVertexArena::clear_masks(arena_of(0));
    arena_masks_set = false;
    {
        uint32_t* ptrs[MAX_STATE_SLOTS] = {};
        ptrs[0] = reinterpret_cast<uint32_t*>(state_base);
        slot_sync.init(1, GpuBufferLayout::TOTAL_SIZE / 4, ptrs);
        using L = GpuBufferLayout;
        const uint32_t starts[SLOT_REGIONS] = { L::PGRAPH_STATE_OFFSET / 4, L::CTL_OFFSET / 4, L::DRAW_CMD_OFFSET / 4,
                                                L::DRAW_STATE_OFFSET / 4, L::VS_PROGRAM_OFFSET / 4, L::DRAW_EXT_OFFSET / 4,
                                                L::IMMEDIATE_OFFSET / 4, L::SCRATCH_OFFSET / 4, L::VSTATE_OFFSET / 4,
                                                L::TEXREC_OFFSET / 4 };
        slot_sync.set_regions(starts, SLOT_REGIONS);
    }
    xlog::print(xlog::Level::info, "[nv2a_vk] state slots: %u wanted, 1 until the CPU pusher is chosen\n", state_slots_max);
    reset_state();
    return true;
}

// An arena data buffer of `dwords` (a power of two; see arena_data),
// mapped.  Device-local and host-visible where such memory's heap is large
// (1 GB or more: resizable BAR, unified memory; not a 256 MB BAR window),
// else host-visible system memory; each detected, with the second as the
// fallback when the first allocation fails.
bool Nv2aVkRenderer::arena_alloc(ArenaData& a, uint32_t dwords) {
    a = {};
    VkBufferCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = VkDeviceSize(dwords) * 4;
    ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &ci, nullptr, &a.buf) != VK_SUCCESS) { a.buf = VK_NULL_HANDLE; return false; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, a.buf, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(physical, &mp);
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags local = host | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    uint32_t types[2] = { UINT32_MAX, find_memory_type(req.memoryTypeBits, host) };
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if (((req.memoryTypeBits >> i) & 1u) && (mp.memoryTypes[i].propertyFlags & local) == local &&
            mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size >= (VkDeviceSize(1) << 30)) { types[0] = i; break; }
    for (uint32_t k = 0; k < 2 && !a.mem; ++k) {
        if (types[k] == UINT32_MAX || (k == 1 && types[1] == types[0])) continue;
        VkMemoryAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = types[k];
        if (vkAllocateMemory(device, &ai, nullptr, &a.mem) != VK_SUCCESS) a.mem = VK_NULL_HANDLE;
        else arena_device_local = (mp.memoryTypes[types[k]].propertyFlags & local) == local;
    }
    void* p = nullptr;
    if (!a.mem || vkBindBufferMemory(device, a.buf, a.mem, 0) != VK_SUCCESS ||
        vkMapMemory(device, a.mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) {
        arena_free(a);
        return false;
    }
    a.ptr = static_cast<uint32_t*>(p);
    a.dwords = dwords;
    return true;
}

void Nv2aVkRenderer::arena_free(ArenaData& a) {
    if (a.ptr) vkUnmapMemory(device, a.mem);
    if (a.buf) vkDestroyBuffer(device, a.buf, nullptr);
    if (a.mem) vkFreeMemory(device, a.mem, nullptr);
    a = {};
}

// Slot s's arena data at arena_want dwords, before its batch's fill (the
// slot's last batch is done: switch_slot; descriptor writes as the texture
// cache's, before the batch's commands are recorded).  The old buffer is
// freed when the device is idle.  False: the slot has none.
bool Nv2aVkRenderer::arena_ensure(uint32_t s) {
    ArenaData& a = arena_data[s];
    if (a.dwords >= arena_want || arena_grow_failed) return a.ptr != nullptr;
    ArenaData grown;
    if (!arena_alloc(grown, arena_want)) {
        xlog::print(xlog::Level::warning, "[nv2a_vk] vertex arena: no memory for %u MB, staying at %u MB\n",
                    arena_want >> 18, a.dwords >> 18);
        arena_grow_failed = true;
        return a.ptr != nullptr;
    }
    if (a.buf) arena_retired.push_back(a);
    a = grown;
    ++arena_grows;
    arena_write_set(s);
    return true;
}

// Binding 9 of slot s's set: its arena data, else the placeholder.
void Nv2aVkRenderer::arena_write_set(uint32_t s) {
    if (!desc_sets[s]) return;
    const ArenaData& a = arena_data[s].buf ? arena_data[s] : arena_dummy;
    VkDescriptorBufferInfo bi = { a.buf, 0, VkDeviceSize(a.dwords) * 4 };
    VkWriteDescriptorSet wr = {};
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = desc_sets[s];
    wr.dstBinding = 9;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr.pBufferInfo = &bi;
    vkUpdateDescriptorSets(device, 1, &wr, 0, nullptr);
}

// The CPU pusher is chosen: the state slots 1.. (see state_slots).  Between
// renders, the device idle.  Each slot starts as a copy of slot 0, so none is
// stale; without the memory, the renderer stays on one slot.
bool Nv2aVkRenderer::arm_state_slots() {
    state_slots_tried = true;
    const uint32_t n = state_slots_max;
    if (n <= 1 || state_slots > 1 || !state_base || !desc_sets[0]) return false;
    {
        std::lock_guard<std::mutex> q(queue_m);   // (the queue's external synchronisation)
        vkDeviceWaitIdle(device);
    }
    auto fail = [&](const char* what) {
        xlog::print(xlog::Level::warning, "[nv2a_vk] no %s for %u state slots: one\n", what, n);
        if (desc_pool2) vkDestroyDescriptorPool(device, desc_pool2, nullptr);
        desc_pool2 = VK_NULL_HANDLE;
        for (uint32_t s = 1; s <= MAX_STATE_SLOTS; ++s) desc_sets[s] = VK_NULL_HANDLE;
        save_slot = 0;
        if (state_base2) vkUnmapMemory(device, state_memory2);
        if (state_buffer2) vkDestroyBuffer(device, state_buffer2, nullptr);
        if (state_memory2) vkFreeMemory(device, state_memory2, nullptr);
        state_base2 = nullptr;
        state_buffer2 = VK_NULL_HANDLE;
        state_memory2 = VK_NULL_HANDLE;
        zq_ring = nullptr;
        return false;
    };
    // Slots 1..n-1 and the save slot n, then the report ring: one buffer.
    zq_ring_off = state_stride * n;
    VkBufferCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size  = zq_ring_off + Nv2aCpuPusher::ZpassList::RING * 4u;
    ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &ci, nullptr, &state_buffer2) != VK_SUCCESS) { state_buffer2 = VK_NULL_HANDLE; return fail("buffer"); }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, state_buffer2, &req);
    const uint32_t mt = find_memory_type(req.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    if (mt == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &state_memory2) != VK_SUCCESS) {
        state_memory2 = VK_NULL_HANDLE;
        return fail("memory");
    }
    void* p = nullptr;
    if (vkBindBufferMemory(device, state_buffer2, state_memory2, 0) != VK_SUCCESS ||
        vkMapMemory(device, state_memory2, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p)
        return fail("mapping");
    state_base2 = static_cast<uint8_t*>(p);
    zq_ring = reinterpret_cast<const uint32_t*>(state_base2 + zq_ring_off);
    // The descriptor sets, then the texture cache's tables.
    const uint32_t nsets = n;   // (slots 1..n-1, the save slot)
    VkDescriptorPoolSize sizes[5] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 7 * nsets },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * nsets },
        { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, nsets },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, nsets * texcache.image_slots },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 9 * nsets },
    };
    VkDescriptorPoolCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.maxSets = nsets;
    pci.poolSizeCount = 5;
    pci.pPoolSizes = sizes;
    if (caps.host_images_uab) pci.flags |= VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    if (vkCreateDescriptorPool(device, &pci, nullptr, &desc_pool2) != VK_SUCCESS) { desc_pool2 = VK_NULL_HANDLE; return fail("descriptor pool"); }
    VkDescriptorSetLayout layouts[MAX_STATE_SLOTS + 1];
    for (uint32_t s = 0; s < nsets; ++s) layouts[s] = dsl;
    VkDescriptorSetAllocateInfo dai = {};
    dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dai.descriptorPool = desc_pool2;
    dai.descriptorSetCount = nsets;
    dai.pSetLayouts = layouts;
    if (vkAllocateDescriptorSets(device, &dai, desc_sets + 1) != VK_SUCCESS) return fail("descriptor sets");
    if (!texcache.set_slots(n)) return fail("texture cache tables");
    // Each new slot: a copy of slot 0 (the state as it stands).
    for (uint32_t s = 1; s <= n; ++s) {
        std::memcpy(slot_base(s), state_base, GpuBufferLayout::TOTAL_SIZE);
        Nv2aVertexArena::clear_masks(arena_of(s));
    }
    state_slots = n;
    save_slot = n;
    // (Their arena data; a slot without one fills no arena.)
    for (uint32_t s = 1; s < n && vertex_arena_on; ++s) arena_alloc(arena_data[s], arena_want);
    for (uint32_t s = 0; s <= n; ++s) write_slot_set(s);   // (slot 0: the grown texture cache table)
    for (uint32_t s = 1; s <= n; ++s) {
        // The bindings others write per set: RAM mirror, render targets.
        VkDescriptorImageInfo ii[3] = { { VK_NULL_HANDLE, rt_color_view, VK_IMAGE_LAYOUT_GENERAL },
                                        { VK_NULL_HANDLE, rt_zeta_view, VK_IMAGE_LAYOUT_GENERAL },
                                        { VK_NULL_HANDLE, rt_lock_view ? rt_lock_view : rt_zeta_view, VK_IMAGE_LAYOUT_GENERAL } };
        VkWriteDescriptorSet wr[4] = {};
        for (uint32_t i = 0; i < 3; ++i) {
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstSet = desc_sets[s];
            wr[i].dstBinding = 2 + i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr[i].pImageInfo = &ii[i];
        }
        VkDescriptorBufferInfo bi = { ram_buffer, 0, VK_WHOLE_SIZE };
        wr[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[3].dstSet = desc_sets[s];
        wr[3].dstBinding = 1;
        wr[3].descriptorCount = 1;
        wr[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wr[3].pBufferInfo = &bi;
        vkUpdateDescriptorSets(device, ram_buffer ? 4 : 3, wr, 0, nullptr);
    }
    texcache.bind_host_images(desc_sets, n);
    uint32_t* ptrs[MAX_STATE_SLOTS] = {};
    for (uint32_t s = 0; s < n; ++s) ptrs[s] = reinterpret_cast<uint32_t*>(slot_base(s));
    slot_sync.init(n, GpuBufferLayout::TOTAL_SIZE / 4, ptrs);   // (nothing stale)
    slot_sync.set_local(STATE_LOCAL_AREAS, int(std::size(STATE_LOCAL_AREAS)));
    cpu_parser.track_writes(true);
    xlog::print(xlog::Level::info, "[nv2a_vk] state slots: %u (CPU pusher chosen: the next parse overlaps the raster passes)\n", n);
    return true;
}

void Nv2aVkRenderer::use_state_slot(uint32_t s) {
    state_slot = s < state_slots ? s : 0;
    state_ptr = slot_base(state_slot);
    if (desc_sets[state_slot]) desc_set = desc_sets[state_slot];
    texcache.set_slot(state_slot);
}

// Any thread: GPU work a render left in flight (defer_drain).
bool Nv2aVkRenderer::gpu_pending_mt() {
    const uint64_t s = gpu_deferred_serial.load(std::memory_order_acquire);
    if (!s || gpu_done_mt.load(std::memory_order_acquire) >= s) return false;
    if (!timeline.sem || gpu_fault::device_lost()) return false;
    uint64_t v = 0;
    if (vkGetSemaphoreCounterValue(device, timeline.sem, &v) != VK_SUCCESS) return false;
    uint64_t d = gpu_done_mt.load(std::memory_order_relaxed);
    while (v > d && !gpu_done_mt.compare_exchange_weak(d, v, std::memory_order_acq_rel)) {}
    return v < s;
}

bool Nv2aVkRenderer::gpu_done_now_mt(uint64_t serial) {
    uint64_t d = gpu_done_mt.load(std::memory_order_acquire);
    if (d >= serial || !timeline.sem) return true;
    uint64_t v = 0;
    if (vkGetSemaphoreCounterValue(device, timeline.sem, &v) != VK_SUCCESS) return false;
    while (v > d && !gpu_done_mt.compare_exchange_weak(d, v, std::memory_order_acq_rel)) {}
    return v >= serial;
}

void Nv2aVkRenderer::wait_gpu_mt(uint64_t serial) {
    if (!serial || gpu_done_mt.load(std::memory_order_acquire) >= serial || !timeline.sem) return;
    // (The open group's serial, not submitted yet: its submission first.)
    if (serial > submitted_mt.load(std::memory_order_acquire) && close_hook) close_hook(parsed_user);
    uint64_t v = 0;
    if (vkGetSemaphoreCounterValue(device, timeline.sem, &v) != VK_SUCCESS || v < serial) {
        mt_waits.fetch_add(1, std::memory_order_relaxed);
        VkSemaphoreWaitInfo wi = {};
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.semaphoreCount = 1;
        wi.pSemaphores = &timeline.sem;
        wi.pValues = &serial;
        for (uint32_t slice = 1; !gpu_fault::device_lost(); ++slice) {
            const VkResult wr = vkWaitSemaphores(device, &wi, 2'000'000'000ull);
            if (wr == VK_TIMEOUT) {
                gpu_fault::report_fence_timeout("NV2A renderer timeline semaphore (deferred work)", 2.0 * slice);
                if (gpu_fault::fence_wait_gives_up("the NV2A renderer's vkWaitSemaphores", 2.0 * slice)) break;
                continue;
            }
            if (wr == VK_ERROR_DEVICE_LOST) gpu_fault::report_device_lost("the NV2A renderer's vkWaitSemaphores");
            break;
        }
        v = serial;
    }
    uint64_t d = gpu_done_mt.load(std::memory_order_relaxed);
    while (v > d && !gpu_done_mt.compare_exchange_weak(d, v, std::memory_order_acq_rel)) {}
}

uint64_t Nv2aVkRenderer::zpass_serial(uint32_t q0, uint32_t q1) {
    // (Submitted once the render that parsed them has ended: a render
    // ends its open submission while it holds uncopied report draws.)
    std::unique_lock<std::mutex> g(zq_m);
    for (;;) {
        if (gpu_fault::device_lost()) return 0;
        while (!zq_pub.empty() && int32_t(zq_pub.front().first - q0) <= 0) zq_pub.pop_front();
        for (const auto& e : zq_pub)
            if (int32_t(e.first - q1) >= 0) return e.second;
        zq_cv.wait_for(g, std::chrono::milliseconds(2));
    }
}

uint64_t Nv2aVkRenderer::zpass_counts(uint32_t q0, uint32_t q1) const {
    uint64_t sum = 0;
    for (uint32_t q = q0; q != q1; ++q) sum += zq_ring[q % Nv2aCpuPusher::ZpassList::RING];
    return sum;
}

uint64_t Nv2aVkRenderer::zpass_sum(uint32_t q0, uint32_t q1) {
    const uint64_t serial = zpass_serial(q0, q1);
    if (!serial) return 0;
    wait_gpu_mt(serial);
    return zpass_counts(q0, q1);
}

// After a batch's last raster part: the report list draws' counts into the
// report ring (Nv2aCpuPusher::ZpassList, EXT_ZPASS_*).
void Nv2aVkRenderer::record_zpass_copies(VkCommandBuffer cmd, uint32_t draws) {
    using namespace nv2a_rec;
    const uint32_t* hs = cpu_parser.host_state();
    if (!cpu_parser.zq.on || !hs || !zq_ring) return;
    const uint32_t* ext = hs + GpuBufferLayout::DRAW_EXT_OFFSET / 4;
    const VkDeviceSize from = slot_buf_offset(state_slot) + GpuBufferLayout::DRAW_EXT_OFFSET + EXT_ZPASS_PASSED * 4u;
    zq_copies.clear();
    for (uint32_t d = 0; d < draws && d < GpuBufferLayout::MAX_DRAWS; ++d, ext += GpuBufferLayout::DRAW_EXT_DWORDS) {
        if (!(ext[EXT_TWO_SIDE_LIGHT] & 4u)) continue;
        const uint32_t q = ext[EXT_ZPASS_SEQ];
        zq_copies.push_back({ from + VkDeviceSize(d) * GpuBufferLayout::DRAW_EXT_DWORDS * 4u,
                              zq_ring_off + VkDeviceSize(q % Nv2aCpuPusher::ZpassList::RING) * 4u, 4u });
        zq_rec_end = q + 1u;
    }
    if (zq_copies.empty()) return;
    barrier_all(cmd);
    vkCmdCopyBuffer(cmd, slot_buffer(state_slot), state_buffer2, uint32_t(zq_copies.size()), zq_copies.data());
    VkMemoryBarrier hb = {};
    hb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, nullptr, 0, nullptr);
}

// (Between renders, the renderer lock held: an open group's submission
// goes first, as the render thread, waiting for that lock, cannot send it.)
void Nv2aVkRenderer::ctl_written(const void* field, size_t bytes) {
    close_group();
    wait_gpu_idle_mt();   // (writes every slot: none may be in flight)
    if (!state_base || !state_ptr) return;
    // (The current slot's field: slot 0's, or another's after a deferred
    // render end.)
    const uint8_t* cur = static_cast<const uint8_t*>(state_ptr);
    const size_t off = static_cast<const uint8_t*>(field) - cur;
    const uint32_t dw = uint32_t(off / 4), n = uint32_t((off + bytes + 3) / 4 - off / 4);
    if (off >= GpuBufferLayout::TOTAL_SIZE) return;
    const uint32_t* from = reinterpret_cast<const uint32_t*>(cur);
    cpu_parser.poke(from, dw, n);
    for (uint32_t s = 0; s < state_slots; ++s)
        if (s != state_slot) std::memcpy(slot_base(s) + size_t(dw) * 4, from + dw, size_t(n) * 4);
}

void Nv2aVkRenderer::vsh_const_write(uint32_t dword, uint32_t value) {
    if (!state_base || dword >= VSH_CONST_DWORDS) return;
    close_group();        // (as ctl_written)
    wait_gpu_idle_mt();   // (writes every slot: none may be in flight)
    const uint32_t dw = VSH_CONST_DWORD + dword;
    for (uint32_t s = 0; s < state_slots; ++s)
        reinterpret_cast<uint32_t*>(slot_base(s))[dw] = value;
    cpu_parser.poke(reinterpret_cast<const uint32_t*>(state_ptr), dw, 1);   // (the current slot, as ctl_written)
}

// The vertex pre-transform records (see vxf_buffer).  Without them (off, or
// no memory) a buffer of one record keeps binding 5 valid.
bool Nv2aVkRenderer::create_vxf_buffer() {
    static const bool on = [] { const char* e = getenv("XERMU_VXF"); return !(e && e[0] == '0'); }();
    constexpr uint32_t RECORDS = 1u << 18;   // 40 MB
    constexpr uint32_t RECORD_DWORDS = VXF_RECORD_DWORDS, HEADER_DWORDS = VXF_HEADER_DWORDS * VXF_HEADERS;
    auto make = [&](uint32_t records) {
        VkBufferCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size  = VkDeviceSize(4) * (HEADER_DWORDS + VkDeviceSize(records) * RECORD_DWORDS);
        ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device, &ci, nullptr, &vxf_buffer) != VK_SUCCESS) { vxf_buffer = VK_NULL_HANDLE; return false; }
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device, vxf_buffer, &req);
        uint32_t mt = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) mt = find_memory_type(req.memoryTypeBits, 0);
        VkMemoryAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = mt;
        if (mt == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &vxf_memory) != VK_SUCCESS) {
            vkDestroyBuffer(device, vxf_buffer, nullptr);
            vxf_buffer = VK_NULL_HANDLE; vxf_memory = VK_NULL_HANDLE;
            return false;
        }
        vk_check(vkBindBufferMemory(device, vxf_buffer, vxf_memory, 0), "bind vxf");
        return true;
    };
    vxf_records = 0;
    if (on && make(RECORDS)) { vxf_records = RECORDS; return true; }
    if (on) xlog::print(xlog::Level::warning, "[nv2a_vk] no memory for the vertex pre-transform records: off\n");
    return make(1);
}

void Nv2aVkRenderer::reset_state() {
    close_group();
    wait_gpu_idle_mt();   // (a deferred render end's work: done first)
    cost_harvest();
    if (state_base) {
        use_state_slot(0);
        for (uint32_t s = 0; s < state_slots; ++s) power_on_state(slot_base(s));
        slot_sync.clear();
    }
    // The CPU pusher's host copy: the whole state buffer; refreshed per
    // dispatch: the control fields this renderer writes that the parser
    // reads (dwords 0..63: DMA_PUT / GET / base, RAMHT, PRAMIN, subroutine,
    // status, dirty count, RAM size, loop budget; 2128..2132: PGRAPH
    // surface, trap, DMA limit; PGRAPH DEBUG_7; NV_PFB_TILE) and the GPU's
    // zpass count.
    // A new control field written outside the parser goes here too.
    {
        const uint32_t c = GpuBufferLayout::CTL_OFFSET / 4;
        auto dw = [](size_t byte_offset) { return uint32_t(byte_offset / 4); };
        cpu_parser.state_dwords = GpuBufferLayout::TOTAL_SIZE / 4;
        cpu_parser.refresh_n = 0;
        auto add = [&](uint32_t first, uint32_t count) { cpu_parser.refresh[cpu_parser.refresh_n++] = {c + first, count}; };
        add(0, 64);
        add(dw(offsetof(PfifoControlBlock, pgraph_surface)), dw(offsetof(PfifoControlBlock, dma_limit)) + 1 -
                                                             dw(offsetof(PfifoControlBlock, pgraph_surface)));
        add(dw(offsetof(PfifoControlBlock, zpass_count)), 1);
        add(dw(offsetof(PfifoControlBlock, pgraph_debug7)), 1);
        add(dw(offsetof(PfifoControlBlock, pfb_tiles)), uint32_t(sizeof(PfifoControlBlock::pfb_tiles) / 4));
        static_assert(offsetof(PfifoControlBlock, ptimer_lo) == offsetof(PfifoControlBlock, opt_off) + 4);
        add(dw(offsetof(PfifoControlBlock, opt_off)), 3);   // (opt_off, ptimer_lo / hi)
        add(dw(offsetof(PfifoControlBlock, gpu_cost)), 1);
        add(dw(offsetof(PfifoControlBlock, msaa_modes)), 1);
    }
    cpu_parser.track_writes(state_slots > 1);
    cpu_parser.invalidate();
    texcache.reset();
}

void Nv2aVkRenderer::save_guest_state(Nv2aPgrs& p) {
    constexpr uint32_t n = GpuBufferLayout::TOTAL_SIZE / 4;
    p.state.assign(n, 0);
    if (state_ptr) std::memcpy(p.state.data(), state_ptr, size_t(n) * 4);
    for (const Nv2aCpuPusher::Range& r : STATE_LOCAL_AREAS)
        std::fill_n(p.state.begin() + r.first, std::min<uint32_t>(r.count, n - r.first), 0u);
    // The drawn-row flags: each batch's surface load starts them anew
    // (surface.comp.glsl), the surfaces' host copies are dropped at a load.
    std::fill_n(p.state.begin() + GpuBufferLayout::ROWS_DRAWN_OFFSET / 4, GpuBufferLayout::ROWS_DRAWN_SIZE / 4, 0u);
    // The dirty list past its count (all of it when it overflowed: the
    // count alone says so): earlier batches' entries, never read.
    {
        const uint32_t c = GpuBufferLayout::CTL_OFFSET / 4, list = c + uint32_t(offsetof(PfifoControlBlock, dirty) / 4);
        const uint32_t used = std::min(p.state[c + offsetof(PfifoControlBlock, dirty_count) / 4], PfifoControlBlock::MAX_DIRTY + 1);
        const uint32_t keep = used > PfifoControlBlock::MAX_DIRTY ? 0 : used;
        std::fill_n(p.state.begin() + list + 2 * keep, 2 * (PfifoControlBlock::MAX_DIRTY - keep), 0u);
        // The parser's loop budget: the host's (its GPU time per dispatch),
        // set before every parse.
        p.state[c + offsetof(PfifoControlBlock, loop_budget) / 4] = 0;
    }
    cpu_parser.save_eval(p.eval);
    p.zq_seq = cpu_parser.zq.seq;
    p.zq_mark = cpu_parser.zq.mark;
}

void Nv2aVkRenderer::load_guest_state(const Nv2aPgrs& p) {
    reset_state();   // (waits for the GPU; power-on state, then the state below on top)
    if (state_base && p.state.size() == GpuBufferLayout::TOTAL_SIZE / 4)
        for (uint32_t s = 0; s < state_slots; ++s) std::memcpy(slot_base(s), p.state.data(), GpuBufferLayout::TOTAL_SIZE);
    slot_sync.clear();
    cpu_parser.invalidate();
    cpu_parser.load_eval(p.eval);
    cpu_parser.zq.seq = p.zq_seq;
    cpu_parser.zq.mark = p.zq_mark;
    surf_pool.invalidate_all();
    pend_store = {};
}

void Nv2aVkRenderer::destroy_ram_buffer() {
    if (!device) return;
    {
        std::lock_guard<std::mutex> q(queue_m);   // (the queue's external synchronisation)
        vkDeviceWaitIdle(device);
    }
    if (ram_mirror) vkUnmapMemory(device, ram_memory);
    if (ram_buffer) vkDestroyBuffer(device, ram_buffer, nullptr);
    if (ram_memory) vkFreeMemory(device, ram_memory, nullptr);
#ifdef _WIN32
    if (import_view) UnmapViewOfFile(import_view);     // after the memory that imported it
#else
    if (import_view) munmap(import_view, ram_bytes);   // after the memory that imported it
#endif
    import_view = nullptr;
    ram_buffer = VK_NULL_HANDLE;
    ram_memory = VK_NULL_HANDLE;
    ram_mirror = nullptr;
    mirror_gen.clear();
    mirror_ref.clear();
    ram_imported = false;
    guest_ram = nullptr;
    ram_bytes = 0;
}

bool Nv2aVkRenderer::attach_guest_ram(uint8_t* ram, uint32_t size, int backing_fd, void* backing_section) {
    destroy_ram_buffer();   // (waits for the device to be idle)
    // Another machine: nothing of the previous one's pusher and PGRAPH state
    // may reach it.  A title stopped while its pusher waited in a flip stall
    // left the FLIP_STALL in CACHE1: the next title's pusher ran it first and
    // never got past it (its flip counters said "still displayed"), GET
    // stayed where it was and the title waited for it forever, each poll of
    // DMA_GET a GPU submission.  The same goes for a pending draw, a
    // subroutine return address, object bindings and surface addresses.
    reset_state();
    texcache.ram_watch = {};
    if (!ram || size == 0 || (size & (size - 1)) != 0) return false;
    const VkDeviceSize ram_size = size;
    // All of guest RAM is one storage buffer binding.  Vulkan guarantees
    // 128 MB (2^27) of range, which covers retail (64) and debug (128 MB)
    // RAM; 256 MB needs a driver that allows more.
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical, &props);
    if (ram_size > props.limits.maxStorageBufferRange) {
        xlog::print(xlog::Level::error, "[nv2a_vk] guest RAM (%u MB) exceeds the device's maxStorageBufferRange "
                                        "(%u MB)\n", size >> 20, props.limits.maxStorageBufferRange >> 20);
        return false;
    }

    // 1. Import (zero copy) a view of the guest RAM's backing object of our
    // own.  Not the emulator's view: its code pages are made read-only for
    // SMC detection, and the import (an i915 userptr on Mesa anv) pins its
    // pages for writing, so the first GPU access to it lost the device.
    // XERMU_VK_IMPORT=0 forces copy mode.  (Copy mode keeps the view: the
    // GPU's writes go back to RAM through it, as they land on imported RAM:
    // write_back_dirty.)
    const char* import_env = getenv("XERMU_VK_IMPORT");
    const bool import_off = import_env && *import_env == '0';
#ifdef _WIN32
    // Windows: a view of the pagefile-backed section behind guest RAM (RAM
    // at offset 0), mapped by us, outside the fastmem window.
    (void)backing_fd;
    if (backing_section)
        import_view = MapViewOfFile(static_cast<HANDLE>(backing_section), FILE_MAP_ALL_ACCESS, 0, 0, size);
#else
    (void)backing_section;
    if (backing_fd >= 0) {
        void* v = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, backing_fd, 0);
        if (v != MAP_FAILED) import_view = v;
    }
#endif
    if (import_view && !import_off && host_memory_ext && vkGetMemoryHostPointerPropertiesEXT) {
        VkMemoryHostPointerPropertiesEXT hp = {};
        hp.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
        VkResult r = vkGetMemoryHostPointerPropertiesEXT(
            device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, import_view, &hp);
        VkExternalMemoryBufferCreateInfo ext = {};
        ext.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
        ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        VkBufferCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.pNext = &ext;
        ci.size  = ram_size;
        ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (r == VK_SUCCESS && vkCreateBuffer(device, &ci, nullptr, &ram_buffer) == VK_SUCCESS) {
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(device, ram_buffer, &req);
            uint32_t bits = req.memoryTypeBits & hp.memoryTypeBits;
            uint32_t mt = find_memory_type(bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkImportMemoryHostPointerInfoEXT imp = {};
            imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
            imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            imp.pHostPointer = import_view;
            VkMemoryAllocateInfo ai = {};
            ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            ai.pNext = &imp;
            ai.allocationSize = ram_size;
            ai.memoryTypeIndex = mt;
            if (mt != UINT32_MAX &&
                vkAllocateMemory(device, &ai, nullptr, &ram_memory) == VK_SUCCESS &&
                vkBindBufferMemory(device, ram_buffer, ram_memory, 0) == VK_SUCCESS) {
                ram_imported = true;
            } else {
                if (ram_memory) vkFreeMemory(device, ram_memory, nullptr);
                vkDestroyBuffer(device, ram_buffer, nullptr);
                ram_memory = VK_NULL_HANDLE;
                ram_buffer = VK_NULL_HANDLE;
            }
        }
    }

    // 2. Fallback: a mirror, synced around each render.
    if (!ram_imported) {
        VkBufferCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size  = ram_size;
        ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        vk_check(vkCreateBuffer(device, &ci, nullptr, &ram_buffer), "RAM buffer");
        if (!ram_buffer) return false;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device, ram_buffer, &req);
        uint32_t mt = find_memory_type(req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mt == UINT32_MAX)
            mt = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = mt;
        vk_check(vkAllocateMemory(device, &ai, nullptr, &ram_memory), "RAM memory");
        if (!ram_memory) return false;
        vk_check(vkBindBufferMemory(device, ram_buffer, ram_memory, 0), "bind RAM");
        void* p = nullptr;
        vk_check(vkMapMemory(device, ram_memory, 0, VK_WHOLE_SIZE, 0, &p), "map RAM");
        ram_mirror = static_cast<uint8_t*>(p);
        if (!ram_mirror) return false;
    }
    guest_ram = ram;
    ram_bytes = size;
    ctl()->ram_size = size;

    VkDescriptorBufferInfo bi = { ram_buffer, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet wr = {};
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstBinding = 1;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr.pBufferInfo = &bi;
    for (uint32_t s = 0; s < sets_count(); ++s) {
        wr.dstSet = desc_sets[s];
        vkUpdateDescriptorSets(device, 1, &wr, 0, nullptr);
    }
    hz.reset(size);

    xlog::print(xlog::Level::info, "[nv2a_vk] guest RAM (%u MB) %s\n", size >> 20,
                ram_imported ? "imported (zero copy)" : "mirrored (copy mode)");
    // The title's parser: the mode's, Auto starting on the CPU and measuring
    // anew (reset_state() above invalidated the CPU parser's state copy).
    cpu_pusher = pusher_mode != PusherMode::Gpu;
    choice = PusherChoice{};
    gpu_parse_cost_ns = 0;
    need_parser_pipeline();
    return true;
}

// ---------------------------------------------------------------------------
// Descriptors, render target, pipelines
// ---------------------------------------------------------------------------

// State slot s's set: binding 0 its state buffer copy, 5 the vertex records,
// 6 its texture cache table (whole buffers with one slot), 7, 8 the arena,
// 9 its vertex arena data.
void Nv2aVkRenderer::write_slot_set(uint32_t s) {
    VkDescriptorBufferInfo bi[5] = {
        { slot_buffer(s), slot_buf_offset(s), s ? VkDeviceSize(slot_size()) : VK_WHOLE_SIZE },
        { vxf_buffer, vxf_records > 1 ? VkDeviceSize(s) * VXF_HEADER_DWORDS * 4u : 0u, VK_WHOLE_SIZE },   // (its header region first)
        { texcache.table_buf, texcache.table_offset(s % texcache.slot_count()), texcache.table_range() },
        { texcache.arena_buf, 0, VK_WHOLE_SIZE },
        { const_tables.buf, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet wr[6] = {};
    const uint32_t bindings[5] = { 0, 5, 6, 7, 12 };
    for (uint32_t i = 0; i < 5; ++i) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = desc_sets[s];
        wr[i].dstBinding = bindings[i];
        wr[i].descriptorCount = 1;
        wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wr[i].pBufferInfo = &bi[i];
    }
    wr[5].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr[5].dstSet = desc_sets[s];
    wr[5].dstBinding = 8;
    wr[5].descriptorCount = 1;
    wr[5].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    wr[5].pTexelBufferView = &texcache.arena_view;
    vkUpdateDescriptorSets(device, 6, wr, 0, nullptr);
    arena_write_set(s);
}

bool Nv2aVkRenderer::create_descriptors() {
    // 6, 7: the decoded-texture cache's table and arena, 8: the arena as an
    // R8G8B8A8_UNORM texel buffer (nv2a_vk_texcache.hpp).
    // 9: the state slot's vertex arena data (arena_data).
    // 12: the constant tables (nv2a_tables.glsl; const_tables).
    // 10: the texture cache's host images (sampled images), 11: their 9
    // samplers (nv2a_vk_texcache.hpp).
    VkDescriptorSetLayoutBinding b[13] = {};
    for (uint32_t i : { 0u, 1u, 6u, 7u }) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_ALL;
    }
    // 2, 3: the full-size targets (the shaders take the targets from set 2),
    // 4: pixel locks (portable path only).
    for (uint32_t i = 2; i < 5; ++i) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    b[5].binding = 5;   // vertex pre-transform records
    b[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[5].descriptorCount = 1;
    b[5].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT;
    b[8].binding = 8;
    b[8].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    b[8].descriptorCount = 1;
    b[8].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    b[9].binding = 10;
    b[9].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    b[9].descriptorCount = texcache.image_slots;
    b[9].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    b[10].binding = 11;
    b[10].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    b[10].descriptorCount = 9;
    b[10].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    b[11].binding = 9;
    b[11].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[11].descriptorCount = 1;
    b[11].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT;
    b[12].binding = 12;
    b[12].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[12].descriptorCount = 1;
    b[12].stageFlags = VK_SHADER_STAGE_ALL;

    VkDescriptorSetLayoutCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dci.bindingCount = 13;
    dci.pBindings = b;
    // (caps.host_images_uab: the host images' array update-after-bind, so its descriptors
    // count against the update-after-bind limits; written as before, between submits.)
    VkDescriptorBindingFlags bflags[13] = {};
    bflags[9] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfci = {};
    bfci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
    bfci.bindingCount = 13;
    bfci.pBindingFlags = bflags;
    if (caps.host_images_uab) {
        dci.pNext = &bfci;
        dci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    }
    vk_check(vkCreateDescriptorSetLayout(device, &dci, nullptr, &dsl), "descriptor set layout");

    // Set 1: a combined image sampler per texture stage, for its 2D / cube
    // host image (bindings 0-3) and its 3D one (4-7).
    VkDescriptorSetLayoutBinding sb[2 * NV097_TEXTURE_STAGES] = {};
    for (uint32_t t = 0; t < 2 * NV097_TEXTURE_STAGES; ++t) {
        sb[t].binding = t;
        sb[t].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sb[t].descriptorCount = 1;
        sb[t].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    sci.bindingCount = 2 * NV097_TEXTURE_STAGES;
    sci.pBindings = sb;
    vk_check(vkCreateDescriptorSetLayout(device, &sci, nullptr, &stage_dsl), "stage set layout");

    // Set 2: the colour and zeta targets of the surface pool entry a batch
    // draws into (one set per entry).
    VkDescriptorSetLayoutBinding rb[2] = {};
    for (uint32_t i = 0; i < 2; ++i) {
        rb[i].binding = i;
        rb[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        rb[i].descriptorCount = 1;
        rb[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    sci.bindingCount = 2;
    sci.pBindings = rb;
    vk_check(vkCreateDescriptorSetLayout(device, &sci, nullptr, &rt_dsl), "render target set layout");
    const VkDescriptorPoolSize rsize = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * Nv2aSurfacePool::MAX_ENTRIES };
    VkDescriptorPoolCreateInfo rpci = {};
    rpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    rpci.maxSets = Nv2aSurfacePool::MAX_ENTRIES;
    rpci.poolSizeCount = 1;
    rpci.pPoolSizes = &rsize;
    vk_check(vkCreateDescriptorPool(device, &rpci, nullptr, &rt_set_pool), "render target set pool");
    if (const char* e = getenv("XERMU_SURFACE_POOL_MB")) {
        surf_pool.budget = strtoull(e, nullptr, 10) << 20;
    } else {   // (scaled to the device's memory: low-VRAM devices keep room)
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(physical, &mp);
        VkDeviceSize heap = 0;
        for (uint32_t i = 0; i < mp.memoryHeapCount; ++i)
            if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) heap = std::max(heap, mp.memoryHeaps[i].size);
        surf_pool.budget = std::clamp<uint64_t>(heap / 32, 16ull << 20, 256ull << 20);
    }
    xlog::print(xlog::Level::info, "[nv2a_vk] surface pool: %llu MB, at most %u entries\n",
                (unsigned long long)(surf_pool.budget >> 20), Nv2aSurfacePool::MAX_ENTRIES);

    VkPushConstantRange pc = { VK_SHADER_STAGE_ALL, 0, sizeof(PushConstants) };
    const VkDescriptorSetLayout set_layouts[3] = { dsl, stage_dsl, rt_dsl };
    VkPipelineLayoutCreateInfo pli = {};
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 3;
    pli.pSetLayouts = set_layouts;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pc;
    vk_check(vkCreatePipelineLayout(device, &pli, nullptr, &layout), "pipeline layout");

    // Sets of the one layout: desc_sets (one per state slot) and the
    // scanout's display_set.
    const uint32_t nsets = state_slots + 1;
    VkDescriptorPoolSize sizes[5] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 7 * nsets },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * nsets },
        { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, nsets },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, nsets * texcache.image_slots },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 9 * nsets },
    };
    VkDescriptorPoolCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.maxSets = nsets;
    pci.poolSizeCount = 5;
    pci.pPoolSizes = sizes;
    if (caps.host_images_uab) pci.flags |= VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    vk_check(vkCreateDescriptorPool(device, &pci, nullptr, &desc_pool), "descriptor pool");

    VkDescriptorSetLayout layouts[MAX_STATE_SLOTS];
    for (uint32_t s = 0; s < state_slots; ++s) layouts[s] = dsl;
    VkDescriptorSetAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = desc_pool;
    ai.descriptorSetCount = state_slots;
    ai.pSetLayouts = layouts;
    vk_check(vkAllocateDescriptorSets(device, &ai, desc_sets), "descriptor set");
    if (!desc_sets[0]) return false;
    desc_set = desc_sets[state_slot];

    write_slot_set(0);
    texcache.bind_host_images(desc_sets, state_slots);
    return create_stage_sets();
}

// ---- The texture stages' host image sets (set 1) ----

bool Nv2aVkRenderer::create_stage_sets() {
    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 * (STAGE_SETS_MAX + 1) };
    VkDescriptorPoolCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.maxSets = STAGE_SETS_MAX + 1;
    pci.poolSizeCount = 1;
    pci.pPoolSizes = &size;
    vk_check(vkCreateDescriptorPool(device, &pci, nullptr, &stage_pool), "stage set pool");
    const uint32_t none[4] = { Nv2aTexCache::NONE, Nv2aTexCache::NONE, Nv2aTexCache::NONE, Nv2aTexCache::NONE };
    const uint32_t smp[4] = {};
    stage_default = write_stage_set(none, smp);
    return stage_default != VK_NULL_HANDLE;
}

VkDescriptorSet Nv2aVkRenderer::write_stage_set(const uint32_t slot[4], const uint32_t smp[4]) {
    VkDescriptorSetAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = stage_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &stage_dsl;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(device, &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    // (A 3D image in its stage's binding 4 + t, the placeholders in the other.)
    VkDescriptorImageInfo ii[2 * NV097_TEXTURE_STAGES];
    for (uint32_t t = 0; t < NV097_TEXTURE_STAGES; ++t) {
        const uint32_t e = slot[t] - Nv2aTexCache::POOL_SLOT;   // (a resident target: GENERAL for its whole life)
        const bool vol = texcache.slot_vol(slot[t]);
        const VkSampler sm = texcache.host_sampler(smp[t]);
        ii[t] = e < Nv2aSurfacePool::MAX_ENTRIES
                    ? VkDescriptorImageInfo{ sm, pool_rt[e].sampled, VK_IMAGE_LAYOUT_GENERAL }
                    : VkDescriptorImageInfo{ sm, vol ? texcache.slot_view(Nv2aTexCache::NONE) : texcache.slot_view(slot[t]),
                                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        ii[NV097_TEXTURE_STAGES + t] = { sm, vol ? texcache.slot_view(slot[t]) : texcache.vol_placeholder(),
                                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    }
    VkWriteDescriptorSet w = {};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 2 * NV097_TEXTURE_STAGES;   // (bindings 0-7: consecutive, one descriptor each)
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = ii;
    vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    return set;
}

// The set of draw slot `draw`: its stages' host images, each with the
// sampler of the stage's address modes (as nv_tex_host_ok(): U and V wrap,
// mirror or clamp to edge; another mode's stage samples no host image and
// gets the placeholder).  Null: no stage has one (any bound set serves).
VkDescriptorSet Nv2aVkRenderer::stage_set_for(uint32_t draw) {
    if (!texcache.host_images || !texcache.host_mask(draw)) return VK_NULL_HANDLE;
    const uint32_t* ext = reinterpret_cast<const uint32_t*>(read_state() + GpuBufferLayout::DRAW_EXT_OFFSET) +
                          size_t(draw) * GpuBufferLayout::DRAW_EXT_DWORDS;
    uint32_t slot[4], smp[4];
    uint64_t key = 0;
    for (uint32_t t = 0; t < NV097_TEXTURE_STAGES; ++t) {
        const uint32_t am = ext[nv2a_rec::EXT_TEX_ADDRESS + t], u = am & 15u, v = (am >> 8) & 15u;
        // (Border, mode 4: its host image through the clamp-to-edge sampler, for
        // the footprints inside the level; nv_tex_host_ok(), nv2a_draw.frag.glsl.)
        const bool ok = u >= 1 && u <= 4 && v >= 1 && v <= 4;
        slot[t] = ok ? texcache.host_slot(draw, t) : Nv2aTexCache::NONE;
        smp[t] = slot[t] != Nv2aTexCache::NONE ? (std::min(u, 3u) - 1) * 3 + (std::min(v, 3u) - 1) : 0u;
        key |= uint64_t(((slot[t] & 0xFFFu) << 4) | smp[t]) << (16 * t);   // (NONE: FFF; slots are < 1024)
    }
    if (key == stage_last_key) return stage_last_set;
    StageSet& s = stage_sets[key];
    bool fresh = s.set != VK_NULL_HANDLE;
    for (uint32_t t = 0; t < 4 && fresh; ++t) fresh = s.gen[t] == texcache.slot_gen(slot[t]);
    if (!fresh) {
        s.set = write_stage_set(slot, smp);
        for (uint32_t t = 0; t < NV097_TEXTURE_STAGES; ++t) s.gen[t] = texcache.slot_gen(slot[t]);
        ++stage_sets_used;
        ++fs_stats.stage_sets_made;
    }
    stage_last_key = key;
    stage_last_set = s.set;
    return s.set;
}

// Before a batch is recorded: room for a set per draw, else every set goes
// (with no batch on the GPU: the texture cache's wait for its images).
void Nv2aVkRenderer::stage_sets_trim() {
    stage_last_key = ~0ull;   // (a slot's image may have changed)
    if (stage_sets_used + GpuBufferLayout::MAX_DRAWS <= STAGE_SETS_MAX) return;
    if (texcache.hooks.images) texcache.hooks.images(texcache.hooks.user);
    vkResetDescriptorPool(device, stage_pool, 0);
    ++fs_stats.stage_set_resets;
    stage_sets.clear();
    stage_sets_used = 0;
    const uint32_t none[4] = { Nv2aTexCache::NONE, Nv2aTexCache::NONE, Nv2aTexCache::NONE, Nv2aTexCache::NONE };
    const uint32_t smp[4] = {};
    stage_default = write_stage_set(none, smp);
}

// A device-local storage image (GENERAL once its first use transitions it)
// and its view; false (nothing left made) when that fails.
bool Nv2aVkRenderer::make_storage_image(VkFormat fmt, uint32_t width, uint32_t height, VkImageUsageFlags extra_usage,
                                        VkImage& img, Nv2aVkBlocks::Allocation& mem, VkImageView& view) {
    VkImageCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = { width, height, 1 };
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | extra_usage;
    vk_check(vkCreateImage(device, &ici, nullptr, &img), "render target");
    if (!img) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, img, &req);
    const uint32_t type = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    const bool bound = type != UINT32_MAX && rt_blocks.bind(img, req, type, mem);
    VkImageViewCreateInfo vci = {};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = img;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (!bound || vkCreateImageView(device, &vci, nullptr, &view) != VK_SUCCESS) {
        vkDestroyImage(device, img, nullptr);
        rt_blocks.release(mem);
        img = VK_NULL_HANDLE; view = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

// Set 2 of pool entry `entry`: its colour and zeta targets.
void Nv2aVkRenderer::write_rt_set(uint32_t entry, VkImageView color, VkImageView zeta) {
    VkDescriptorSet& set = pool_rt[entry].set;
    if (!set) {
        VkDescriptorSetAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = rt_set_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &rt_dsl;
        if (vkAllocateDescriptorSets(device, &ai, &set) != VK_SUCCESS) { set = VK_NULL_HANDLE; return; }
    }
    VkDescriptorImageInfo ii[2] = { { VK_NULL_HANDLE, color, VK_IMAGE_LAYOUT_GENERAL },
                                    { VK_NULL_HANDLE, zeta, VK_IMAGE_LAYOUT_GENERAL } };
    VkWriteDescriptorSet wr = {};
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = set;
    wr.dstBinding = 0;
    wr.descriptorCount = 2;   // (bindings 0, 1: consecutive, one descriptor each)
    wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wr.pImageInfo = ii;
    vkUpdateDescriptorSets(device, 1, &wr, 0, nullptr);
}

bool Nv2aVkRenderer::make_pool_entry(uint32_t w, uint32_t h) {
    const uint32_t e = surf_pool.count;
    auto& t = pool_rt[e];
    w = Nv2aSurfacePool::round_size(w);
    h = Nv2aSurfacePool::round_size(h);
    // (Failed: no further entries; what was made goes with destroy().)
    if (!make_storage_image(VK_FORMAT_R8G8B8A8_UNORM, w, h, VK_IMAGE_USAGE_SAMPLED_BIT, t.img[0], t.mem[0], t.view[0]) ||
        !make_storage_image(VK_FORMAT_R32_UINT, w, h, 0, t.img[1], t.mem[1], t.view[1]) ||
        (write_rt_set(e, t.view[0], t.view[1]), !t.set)) {
        surf_pool.budget = 0;
        return false;
    }
    VkImageViewCreateInfo vci = {};   // (failed: never sampled, surface_image())
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = t.img[0];
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (vkCreateImageView(device, &vci, nullptr, &t.sampled) != VK_SUCCESS) t.sampled = VK_NULL_HANDLE;
    surf_fresh |= uint64_t(1) << e;
    return true;
}

void Nv2aVkRenderer::bind_surface_set(VkCommandBuffer cmd) {
    const VkDescriptorSet set = pool_rt[surf_cur].set;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 2, 1, &set, 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 2, 1, &set, 0, nullptr);
}

bool Nv2aVkRenderer::create_render_target() {
    // Two storage images, written only by shaders: the colour target
    // (RGBA8; the surface passes convert from / to the guest's surface
    // format) and the zeta target (R32UI, the raw depth/stencil word).  The
    // draws rasterize without attachments: the fragment shader performs the
    // NV2A raster operations (alpha test, depth/stencil, blending, colour
    // mask) on them inside an ordered pixel interlock (portable path: a
    // per-pixel spinlock), so that every draw of a batch can carry its own
    // state.
    auto make_image = [&](VkFormat fmt, VkImage& img, Nv2aVkBlocks::Allocation& mem, VkImageView& view,
                          uint32_t binding, uint32_t width, VkImageUsageFlags extra_usage) {
        if (!make_storage_image(fmt, width, rt_height, extra_usage, img, mem, view)) return false;
        VkDescriptorImageInfo ii = { VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet wr = {};
        wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr.dstBinding = binding;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        wr.pImageInfo = &ii;
        for (uint32_t s = 0; s < sets_count(); ++s) {
            wr.dstSet = desc_sets[s];
            vkUpdateDescriptorSets(device, 1, &wr, 0, nullptr);
        }
        return true;
    };
    auto drop = [&](VkImage& img, Nv2aVkBlocks::Allocation& mem, VkImageView& view) {
        if (view) vkDestroyImageView(device, view, nullptr);
        if (img)  vkDestroyImage(device, img, nullptr);
        rt_blocks.release(mem);
        view = VK_NULL_HANDLE; img = VK_NULL_HANDLE;
    };
    // The targets hold RT_SURFACE_SAMPLES² surface samples (surface pixels
    // times the anti-aliasing factor) at the render scale, so their size
    // grows with render_scale (a 640 × 480 2 × 2 multisampled surface is
    // 1280 samples wide: 2560 render-target pixels at scale 2).  Within the
    // device's image limit; if the memory isn't there, smaller (down to the
    // native size), and surfaces past the edge are then cut.
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical, &props);
    uint32_t size = std::min(RT_SURFACE_SAMPLES * std::max(render_scale, 1u),
                             props.limits.maxImageDimension2D);
    for (;;) {
        rt_width = rt_height = size;
        // Portable path: the pixel lock bits (cleared once, at first use;
        // every holder releases its bit).  R32_UINT storage atomics are
        // guaranteed.
        surf_pool.invalidate_all();
        if (make_image(VK_FORMAT_R8G8B8A8_UNORM, rt_color, rt_color_mem, rt_color_view, 2, rt_width, 0) &&
            make_image(VK_FORMAT_R32_UINT, rt_zeta, rt_zeta_mem, rt_zeta_view, 3, rt_width, 0) &&
            (caps.interlock ||
             make_image(VK_FORMAT_R32_UINT, rt_lock, rt_lock_mem, rt_lock_view, 4, (rt_width + 31) / 32,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT))) {
            if (caps.interlock) {
                // Binding 4 unused (no pixel locks): the zeta target as its
                // placeholder, so that every binding of the set is written.
                VkDescriptorImageInfo ii = { VK_NULL_HANDLE, rt_zeta_view, VK_IMAGE_LAYOUT_GENERAL };
                VkWriteDescriptorSet wr = {};
                wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                wr.dstBinding = 4;
                wr.descriptorCount = 1;
                wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                wr.pImageInfo = &ii;
                for (uint32_t s = 0; s < sets_count(); ++s) {
                    wr.dstSet = desc_sets[s];
                    vkUpdateDescriptorSets(device, 1, &wr, 0, nullptr);
                }
            }
            break;
        }
        drop(rt_color, rt_color_mem, rt_color_view);
        drop(rt_zeta, rt_zeta_mem, rt_zeta_view);
        drop(rt_lock, rt_lock_mem, rt_lock_view);
        if (size <= RT_SURFACE_SAMPLES) return false;
        size = std::max(size / 2, RT_SURFACE_SAMPLES);
        xlog::print(xlog::Level::warning, "[nv2a_vk] render target: retrying at %u x %u\n", size, size);
    }
    // Surface pool entry 0: these targets.
    write_rt_set(0, rt_color_view, rt_zeta_view);
    if (!pool_rt[0].set) return false;
    surf_pool.e[0].width = rt_width;
    surf_pool.e[0].height = rt_height;
    if (rt_width < RT_SURFACE_SAMPLES * std::max(render_scale, 1u))
        xlog::print(xlog::Level::warning, "[nv2a_vk] render target %u x %u: surfaces wider than %u samples are cut at scale %u\n",
                    rt_width, rt_height, rt_width / std::max(render_scale, 1u), render_scale);

    // A render pass without attachments (the images stay in GENERAL).
    VkSubpassDescription sub = {};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    VkSubpassDependency deps[3] = {};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[1].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkRenderPassCreateInfo rpi = {};
    rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    // Portable path: a self-dependency, for the barrier between draws (the
    // raster operations of one draw complete before the next draw's;
    // by region: they only touch the fragment's own pixel).
    deps[2].srcSubpass = 0;
    deps[2].dstSubpass = 0;
    deps[2].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[2].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[2].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    deps[2].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    deps[2].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
    rpi.dependencyCount = caps.interlock ? 2 : 3;
    rpi.pDependencies = deps;
    vk_check(vkCreateRenderPass(device, &rpi, nullptr, &rt_render_pass), "render target pass");

    VkFramebufferCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fci.renderPass = rt_render_pass;
    fci.width = rt_width;
    fci.height = rt_height;
    fci.layers = 1;
    vk_check(vkCreateFramebuffer(device, &fci, nullptr, &rt_framebuffer), "render target framebuffer");
    return rt_framebuffer != VK_NULL_HANDLE;
}

// The driver's statistics of each of a pipeline's executables (one line).
void Nv2aVkRenderer::log_pipeline_stats(VkPipeline p) {
    VkPipelineInfoKHR pi = {};
    pi.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR;
    pi.pipeline = p;
    uint32_t n = 0;
    vkGetPipelineExecutablePropertiesKHR(device, &pi, &n, nullptr);
    std::vector<VkPipelineExecutablePropertiesKHR> props(n);
    for (auto& e : props) e.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR;
    vkGetPipelineExecutablePropertiesKHR(device, &pi, &n, props.data());
    for (uint32_t i = 0; i < n; ++i) {
        VkPipelineExecutableInfoKHR ei = {};
        ei.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR;
        ei.pipeline = p;
        ei.executableIndex = i;
        uint32_t m = 0;
        vkGetPipelineExecutableStatisticsKHR(device, &ei, &m, nullptr);
        std::vector<VkPipelineExecutableStatisticKHR> st(m);
        for (auto& s : st) s.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR;
        vkGetPipelineExecutableStatisticsKHR(device, &ei, &m, st.data());
        std::string line;
        for (const auto& s : st) {
            char v[64];
            switch (s.format) {
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: std::snprintf(v, sizeof v, "%u", s.value.b32); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: std::snprintf(v, sizeof v, "%lld", (long long)s.value.i64); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: std::snprintf(v, sizeof v, "%llu", (unsigned long long)s.value.u64); break;
            default: std::snprintf(v, sizeof v, "%g", s.value.f64); break;
            }
            line += std::string(" ") + s.name + "=" + v + ";";
        }
        xlog::print(xlog::Level::info, "[nv2a_vk] pipeline stats: %s (subgroup %u):%s\n", props[i].name,
                    props[i].subgroupSize, line.c_str());
    }
}

VkPipeline Nv2aVkRenderer::create_graphics_pipeline(const uint32_t* vs, size_t vs_words,
                                                    const uint32_t* fs, size_t fs_words,
                                                    VkRenderPass pass, uint32_t color_attachments,
                                                    const Nv2aFsKey* key, bool lean, uint32_t xf_parts,
                                                    uint32_t msaa) {
    VkShaderModule vm = create_shader(device, vs, vs_words);
    VkShaderModule fm = create_shader(device, fs, fs_words);
    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vm;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fm;
    stages[1].pName = "main";
    // The fragment shader's specialisation constants (nv2a_fs_key.hpp;
    // constant_id = key index; shaders that do not declare one ignore it):
    // the key's, or the uber shader's (all generic but TC_ON).
    Nv2aFsKey uber;
    uber.sc[Nv2aFsKey::TC_ON] = texcache.enabled ? 1u : 0u;
    // (The shader tuning switches are the renderer's, the same in every key.)
    Nv2aFsKey fk = key ? *key : uber;
    fk.sc[Nv2aFsKey::OPT_ISUM_BYTES] = opt_isum_bytes ? 1u : 0u;
    fk.sc[Nv2aFsKey::OPT_TEXREC] = opt_texrec ? 1u : 0u;
    fk.sc[Nv2aFsKey::OPT_LEAN] = lean ? 1u : 0u;   // (the lean pipeline: the uber key but for this)
    fk.sc[Nv2aFsKey::OPT_COST] = gpu_cost ? 1u : 0u;
    if (!key) fk.sc[Nv2aFsKey::MSAA] = msaa;
    msaa = fk.sc[Nv2aFsKey::MSAA];
    // (The key's cull word is the rasteriser's: the same shader for every cull mode.)
    const VkCullModeFlags cull = fk.sc[Nv2aFsKey::CULL] & 3u;
    fk.sc[Nv2aFsKey::CULL] = 0;
    // (The vertex word is the vertex shader's constant: a fragment shader per key less it.)
    const uint32_t vert_word = fk.sc[Nv2aFsKey::VERT];
    fk.sc[Nv2aFsKey::VERT] = 0;
    VkSpecializationMapEntry fs_entries[Nv2aFsKey::COUNT];
    for (uint32_t i = 0; i < Nv2aFsKey::COUNT; ++i)
        fs_entries[i] = { i, uint32_t(i * sizeof(uint32_t)), sizeof(uint32_t) };   // (bool constants: VkBool32)
    const VkSpecializationInfo frag_spec = { Nv2aFsKey::COUNT, fs_entries, sizeof fk.sc, fk.sc };
    stages[1].pSpecializationInfo = &frag_spec;
    // (Variants only: the uber and lean pipelines read their state at run time, and
    // inlining all of that made them larger, not smaller.)
    if (fs_pre_specialize && key && !lean) {
        std::vector<uint32_t> spec;
        const auto t0 = std::chrono::steady_clock::now();
        const SpecResult r = specialize_spirv(fs, fs_words, frag_spec, spec);
        xlog::print(xlog::Level::info, "[nv2a_vk] specialised fs: %s, %zu -> %zu words in %.0f ms\n",
                    r == SpecResult::ok ? "ok" : r == SpecResult::failed ? "failed" : "timed out (the module as built)",
                    fs_words, spec.size(),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        if (r == SpecResult::ok) {
            vkDestroyShaderModule(device, fm, nullptr);
            fm = create_shader(device, spec.data(), spec.size());
            stages[1].module = fm;
        }
    }
    // The vertex shader's: constants 3 / 4, the transform parts compiled in
    // (nv2a_xform.glsl XF_PROGRAM / XF_FIXED; other shaders declare none).
    // and constant 5, the draw's vertex word (nv2a_draw.vert.glsl SC_VERT; 0 = every path);
    // constant 10, the raster mode (SC_MSAA, as the fragment shader's).
    const VkSpecializationMapEntry xf_entries[4] = { { 3, 0, sizeof(uint32_t) }, { 4, sizeof(uint32_t), sizeof(uint32_t) },
                                                     { 5, 2 * sizeof(uint32_t), sizeof(uint32_t) },
                                                     { Nv2aFsKey::MSAA, 3 * sizeof(uint32_t), sizeof(uint32_t) } };
    const uint32_t xf_data[4] = { (xf_parts & 1u) ? VK_TRUE : VK_FALSE, (xf_parts & 2u) ? VK_TRUE : VK_FALSE, vert_word, msaa };
    const VkSpecializationInfo vert_spec = { 4, xf_entries, sizeof xf_data, xf_data };
    stages[0].pSpecializationInfo = &vert_spec;

    VkPipelineVertexInputStateCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia = {};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    // No clipping at the depth range where the device can clamp instead:
    // the fragment shader culls or clamps per ZMIN_MAX_CONTROL.
    rs.depthClampEnable = caps.depth_clamp ? VK_TRUE : VK_FALSE;
    rs.cullMode = cull;   // (nv2a_cull_key(); none: the fragment shader's cull test alone)
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    // The pixel grid's raster modes: the NV2A samples' coverage (with
    // VK_EXT_sample_locations at their positions, nv2a_common.glsl
    // msaa_position(); MSAA_CC2_STD at the standard ones).
    const uint32_t ms_n = msaa == Nv2aCpuPusher::MSAA_SO4 ? 4u : msaa ? 2u : 1u;
    ms.rasterizationSamples = VkSampleCountFlagBits(ms_n);
    VkSampleLocationEXT ms_locs[4] = {};
    VkPipelineSampleLocationsStateCreateInfoEXT ms_sl = {};
    if (msaa && msaa != Nv2aCpuPusher::MSAA_CC2_STD) {
        for (uint32_t i = 0; i < ms_n; ++i) Nv2aCpuPusher::msaa_position(msaa, i, ms_locs[i].x, ms_locs[i].y);
        ms_sl.sType = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT;
        ms_sl.sampleLocationsEnable = VK_TRUE;
        ms_sl.sampleLocationsInfo.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT;
        ms_sl.sampleLocationsInfo.sampleLocationsPerPixel = ms.rasterizationSamples;
        ms_sl.sampleLocationsInfo.sampleLocationGridSize = { 1, 1 };
        ms_sl.sampleLocationsInfo.sampleLocationsCount = ms_n;
        ms_sl.sampleLocationsInfo.pSampleLocations = ms_locs;
        ms.pNext = &ms_sl;
    }
    VkPipelineDepthStencilStateCreateInfo ds = {};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    VkPipelineColorBlendAttachmentState cba = {};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = color_attachments;
    cb.pAttachments = color_attachments ? &cba : nullptr;
    VkDynamicState dyn_states[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = {};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkGraphicsPipelineCreateInfo gp = {};
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.stageCount = 2;
    gp.pStages = stages;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &dyn;
    gp.layout = layout;
    gp.renderPass = pass;
    if (caps.pipeline_stats) gp.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    VkPipeline p = VK_NULL_HANDLE;
    {
        if (tl_pipe_cache_turnstile) std::lock_guard<std::mutex> gate(pipe_cache_turnstile);   // (an overdue save first)
        std::shared_lock<std::shared_mutex> lk(pipe_cache_rw);   // (not during a save)
        vk_check(vkCreateGraphicsPipelines(device, pipe_cache, 1, &gp, nullptr, &p),
                 "graphics pipeline");
    }
    if (p) pipe_cache_built();
    if (caps.pipeline_stats && p) log_pipeline_stats(p);
    vkDestroyShaderModule(device, vm, nullptr);
    vkDestroyShaderModule(device, fm, nullptr);
    return p;
}

// ---- The pipeline cache on disk ----
// Every pipeline the renderer builds goes through one VkPipelineCache, kept in
// Xermu's cache directory (XERMU_VK_PIPELINE_CACHE overrides it, "0": not kept),
// one file per device, <vendor>-<device>.bin: a header of ours (vendorID,
// deviceID, driverVersion, pipelineCacheUUID, data size, FNV-1a of the data),
// then the driver's data.  Loaded only when ours and the driver's own header
// match the device and the data its hash (drivers do not all check what they
// are given); else the cache starts empty and the next save replaces the
// file.  Saved whole (a temporary file renamed over it) every
// PIPE_CACHE_SAVE_EVERY new pipelines, so that a crash keeps most of a
// session's (put off while a build runs; put off PIPE_CACHE_SAVE_OVERDUE, a
// variant worker waits for its turn), and at shutdown.  The
// folder is trimmed like spirv-spec's (XERMU_VK_PIPELINE_CACHE_MB, default
// 1024).  Without it, every run compiled every pipeline again: Intel's Windows
// driver took ~7 s per draw fragment variant on an Iris Xe.  Mesa's drivers
// (driverInfo "Mesa ...") keep their own shader disk cache, and ANV gained
// nothing from the file: there it is not kept unless XERMU_VK_PIPELINE_CACHE
// names a folder (the cache still serves the session).
namespace {
struct PipeCacheFileHeader {
    char magic[8];
    uint32_t vendor, device, driver, size;
    uint8_t uuid[VK_UUID_SIZE];
    uint64_t hash;   // fnv1a64 of the data
};
constexpr char PIPE_CACHE_MAGIC[8] = { 'X', 'e', 'r', 'm', 'u', 'P', 'C', '2' };   // (PC1: no hash)
constexpr uint32_t PIPE_CACHE_SAVE_EVERY = 8;
// A save put off this long (builds running back to back) waits for the lock.
constexpr auto PIPE_CACHE_SAVE_OVERDUE = std::chrono::seconds(30);
}

void Nv2aVkRenderer::pipe_cache_open(const VkPhysicalDeviceProperties& props, bool driver_disk_cache) {
    pipe_cache_ids[0] = props.vendorID;
    pipe_cache_ids[1] = props.deviceID;
    pipe_cache_ids[2] = props.driverVersion;
    std::memcpy(pipe_cache_uuid, props.pipelineCacheUUID, VK_UUID_SIZE);
    const char* knob = getenv("XERMU_VK_PIPELINE_CACHE");
    const bool skip = driver_disk_cache && !(knob && *knob);
    pipe_cache_dir = skip ? std::string() : xermu_cache_dir("XERMU_VK_PIPELINE_CACHE", "vk-pipeline");
    pipe_cache_path.clear();
    pipe_cache_new = 0;
    pipe_cache_saves = 0;
    std::vector<uint8_t> data;
    const char* status = skip ? "not kept on disk (the driver keeps its own shader cache)"
                              : "not kept on disk (XERMU_VK_PIPELINE_CACHE=0)";
    if (!pipe_cache_dir.empty()) {
        trim_cache_dir(pipe_cache_dir, ".bin", "XERMU_VK_PIPELINE_CACHE_MB");
        char name[32];
        std::snprintf(name, sizeof name, "/%04x-%04x.bin", props.vendorID, props.deviceID);
        pipe_cache_path = pipe_cache_dir + name;
        status = "new (no file yet)";
        if (FILE* f = std::fopen(pipe_cache_path.c_str(), "rb")) {
            PipeCacheFileHeader h = {};
            if (std::fread(&h, sizeof h, 1, f) != 1 || std::memcmp(h.magic, PIPE_CACHE_MAGIC, sizeof h.magic)) {
                status = "started empty (not a pipeline cache file)";
            } else if (h.vendor != props.vendorID || h.device != props.deviceID || h.driver != props.driverVersion ||
                       std::memcmp(h.uuid, props.pipelineCacheUUID, VK_UUID_SIZE)) {
                status = "started empty (written by another driver version)";
            } else if (std::error_code ec; std::filesystem::file_size(pipe_cache_path, ec) != sizeof h + uintmax_t(h.size) || ec) {
                status = "started empty (file size unlike its header's)";   // (nothing allocated from a bad size)
            } else {
                data.resize(h.size);
                VkPipelineCacheHeaderVersionOne vh = {};
                if (h.size < sizeof vh || std::fread(data.data(), 1, h.size, f) != h.size) {
                    status = "started empty (file cut short)";
                } else if (fnv1a64(data.data(), data.size()) != h.hash) {
                    status = "started empty (the data does not match its hash)";
                } else {
                    std::memcpy(&vh, data.data(), sizeof vh);
                    status = vh.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && vh.vendorID == props.vendorID &&
                             vh.deviceID == props.deviceID &&
                             !std::memcmp(vh.pipelineCacheUUID, props.pipelineCacheUUID, VK_UUID_SIZE)
                        ? nullptr : "started empty (the driver's header does not match)";
                }
            }
            std::fclose(f);
            if (status) data.clear();
        }
    }
    VkPipelineCacheCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    if (vkCreatePipelineCache(device, &ci, nullptr, &pipe_cache) != VK_SUCCESS && !data.empty()) {
        status = "started empty (the driver refused the file)";
        data.clear();
        ci.initialDataSize = 0;
        ci.pInitialData = nullptr;
        if (vkCreatePipelineCache(device, &ci, nullptr, &pipe_cache) != VK_SUCCESS) pipe_cache = VK_NULL_HANDLE;
    }
    if (!pipe_cache) {
        status = "none (vkCreatePipelineCache failed)";
        pipe_cache_path.clear();
    }
    if (!status) {   // (used: the trim keeps it longest)
        status = "loaded";
        std::error_code ec;
        std::filesystem::last_write_time(std::filesystem::path(pipe_cache_path),
                                         std::filesystem::file_time_type::clock::now(), ec);
    }
    pipe_cache_loaded = pipe_cache_saved = data.size();
    pipe_cache_saved_at.store(steady_ticks(), std::memory_order_relaxed);
    xlog::print(xlog::Level::info, "[nv2a_vk] pipeline cache: %s, %.1f MB%s%s\n", status, data.size() / 1048576.0,
                pipe_cache_path.empty() ? "" : " - ", pipe_cache_path.c_str());
}

void Nv2aVkRenderer::pipe_cache_built() {
    if (!pipe_cache) return;
    if ((pipe_cache_new.fetch_add(1, std::memory_order_relaxed) + 1) % PIPE_CACHE_SAVE_EVERY == 0 ||
        pipe_cache_save_due.load(std::memory_order_relaxed))
        pipe_cache_save(false);
}

void Nv2aVkRenderer::pipe_cache_save_overdue() {
    if (!pipe_cache_save_due.load(std::memory_order_relaxed) ||
        steady_ticks() - pipe_cache_saved_at.load(std::memory_order_relaxed) <
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(PIPE_CACHE_SAVE_OVERDUE).count())
        return;
    std::unique_lock<std::mutex> gate(pipe_cache_turnstile);   // (the workers' new builds wait)
    if (pipe_cache_save_due.load(std::memory_order_relaxed)) pipe_cache_save(true, &gate);   // (not saved meanwhile)
}

void Nv2aVkRenderer::pipe_cache_save(bool wait, std::unique_lock<std::mutex>* gate) {
    if (!pipe_cache || pipe_cache_path.empty()) return;
    std::unique_lock<std::shared_mutex> lk(pipe_cache_rw, std::defer_lock);
    if (wait && gate) {
        // Polled, not lk.lock(): a waiting writer holds back new shared
        // lockers (SRWLOCK, libc++), and the render thread's builds would
        // queue behind the variant builds still running.  The turnstile
        // keeps new variant builds out meanwhile.
        while (!lk.try_lock()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        gate->unlock();   // (the builds after it wait for the lock now)
    } else if (wait) {
        lk.lock();
    } else if (!lk.try_lock()) {   // (a build is running: the next pipe_cache_built() saves)
        pipe_cache_save_due.store(true, std::memory_order_relaxed);
        return;
    }
    // Not saved after all: still due, and as overdue as before.
    const int64_t prev_at = pipe_cache_saved_at.load(std::memory_order_relaxed);
    auto failed = [&] {
        pipe_cache_save_due.store(true, std::memory_order_relaxed);
        pipe_cache_saved_at.store(prev_at, std::memory_order_relaxed);
    };
    pipe_cache_save_due.store(false, std::memory_order_relaxed);
    pipe_cache_saved_at.store(steady_ticks(), std::memory_order_relaxed);
    std::vector<uint8_t> data;
    VkResult r = VK_INCOMPLETE;
    for (int tries = 0; r == VK_INCOMPLETE && tries < 4; ++tries) {   // (it may grow in between)
        size_t n = 0;
        if (vkGetPipelineCacheData(device, pipe_cache, &n, nullptr) != VK_SUCCESS || n < sizeof(VkPipelineCacheHeaderVersionOne))
            return failed();
        data.resize(n + (n >> 3));
        n = data.size();
        r = vkGetPipelineCacheData(device, pipe_cache, &n, data.data());
        data.resize(n);
    }
    const uint64_t snap = ++pipe_cache_snap;
    lk.unlock();   // (the builds go on: the hash and the file need only the copy)
    if (r != VK_SUCCESS) return failed();
    std::lock_guard<std::mutex> fl(pipe_cache_file_m);
    if (snap < pipe_cache_written || data.size() == pipe_cache_saved) return;   // (a newer copy written, or nothing new)
    PipeCacheFileHeader h = {};
    std::memcpy(h.magic, PIPE_CACHE_MAGIC, sizeof h.magic);
    h.vendor = pipe_cache_ids[0];
    h.device = pipe_cache_ids[1];
    h.driver = pipe_cache_ids[2];
    h.size = uint32_t(data.size());
    std::memcpy(h.uuid, pipe_cache_uuid, VK_UUID_SIZE);
    h.hash = fnv1a64(data.data(), data.size());
    if (write_cache_file(pipe_cache_dir, pipe_cache_path, &h, sizeof h, data.data(), data.size())) {
        pipe_cache_saved = data.size();
        pipe_cache_written = snap;
        ++pipe_cache_saves;
    } else {
        failed();
    }
}

// ---- Draw fragment shader variants (nv2a_fs_key.hpp) ----

// Variant build threads: XERMU_FS_WORKERS=<n>, else one per four host
// threads, at most 6 (the CPU, render and APU threads run beside them:
// on 4 cores / 8 threads a third worker slowed every build so much that
// the variants came later; with 20 threads, Ford 2 from a cold driver
// cache ran 0.26x real time with 2 workers and 1.12x with 6), and one on
// a host with under 8 GB (a driver's compile holds its own memory, as
// start_pipeline_build's bound).
static uint32_t fs_workers_wanted() {
    if (const char* e = getenv("XERMU_FS_WORKERS"); e && *e) return std::clamp(std::atoi(e), 1, 8);
    const uint64_t ram = host_ram_bytes();
    if (ram && ram < (7ull << 30)) return 1;
    return std::clamp(std::thread::hardware_concurrency() / 4u, 1u, 6u);
}

void Nv2aVkRenderer::fs_start() {
    // XERMU_FS_VARIANTS=0: the uber pipeline only (as before the variants);
    // =2: each variant built on the render thread at its first use, the
    // draw waiting for it (correctness tests: every draw uses its variant).
    const char* e = getenv("XERMU_FS_VARIANTS");
    fs_on = !(e && e[0] == '0');
    fs_sync = e && e[0] == '2';
    // XERMU_FS_AXES=t / c / r: only the texture / combiner / raster axis keyed (diagnosis).
    if (const char* a = getenv("XERMU_FS_AXES")) {
        fs_axes.texture = a[0] == 't';
        fs_axes.combiner = a[0] == 'c';
        fs_axes.raster = a[0] == 'r';
    }
    if (!fs_on || fs_sync) return;
    fs_quit = false;
    // The queued key the most uber draw work waits on first (FsVariant::
    // waiting), the latest of equals: Halo - Combat Evolved from a cold
    // shader cache drew 20k draws with the uber pipeline while builds were
    // pending, 41k with the latest key first.
    fs_stats.workers = fs_workers_wanted();
    for (uint32_t n = fs_stats.workers; n--;) fs_workers.emplace_back([this] {
        tl_pipe_cache_turnstile = true;
        for (;;) {
            FsJob job;
            {
                std::unique_lock<std::mutex> lk(fs_mu);
                auto pick = fs_queue.end();   // (the waiting job most draw work waits on)
                fs_cv.wait(lk, [&] {
                    if (fs_quit) return true;
                    pick = fs_queue.end();
                    for (auto it = fs_queue.begin(); it != fs_queue.end(); ++it)
                        if (!(it->vxf && vxf_building) && (pick == fs_queue.end() ||
                            it->waiting->load(std::memory_order_relaxed) > pick->waiting->load(std::memory_order_relaxed))) pick = it;
                    return pick != fs_queue.end();
                });
                if (fs_quit) return;
                job = std::move(*pick);
                fs_queue.erase(pick);
                ++fs_building;
                vxf_building |= job.vxf;
            }
            const auto t0 = std::chrono::steady_clock::now();
            VkPipeline d = job.build();
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            job.pipe->store(d, std::memory_order_relaxed);
            const bool ok = d != VK_NULL_HANDLE;
            {
                std::lock_guard<std::mutex> lk(fs_mu);
                if (job.vxf) {
                    vxf_building = false;
                    xf_stats.build_seconds += secs;
                    xf_stats.max_build_seconds = std::max(xf_stats.max_build_seconds, secs);
                    ++(ok ? xf_stats.built : xf_stats.failed);
                } else {
                    fs_stats.build_seconds += secs;
                    ++(ok ? fs_stats.built : fs_stats.failed);
                }
                if (!--fs_building && fs_queue.empty())
                    fs_stats.busy_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - fs_busy_since).count();
            }
            job.state->store(ok ? 1 : 2, std::memory_order_release);
            pipe_cache_save_overdue();   // (after the pipeline is handed over)
            if (job.vxf) {
#ifdef __GLIBC__
                malloc_trim(0);   // (a program build's freed compiler memory: back to the host)
#endif
                fs_cv.notify_all();   // (a waiting vertex program build may start)
            }
        }
    });
}

void Nv2aVkRenderer::fs_stop() {
    if (!fs_workers.empty()) {
        { std::lock_guard<std::mutex> lk(fs_mu); fs_quit = true; }
        fs_cv.notify_all();
        for (auto& t : fs_workers) t.join();
        fs_workers.clear();
        // Builds still queued at the stop: their span closes here (a worker
        // closes it only when the queue drains).
        std::lock_guard<std::mutex> lk(fs_mu);
        if (!fs_queue.empty())
            fs_stats.busy_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - fs_busy_since).count();
    }
    if (fs_on && (fs_stats.keys || fs_stats.generic_draws))
        xlog::print(xlog::Level::info,
                    "[nv2a_vk] fs variants: %llu keys, %llu built (%.1f s, %u workers, %.1f s with builds pending), %llu failed, %llu evicted, max %llu live; "
                    "draws: %llu variant, %llu uber while building (first use), %llu generic key; %llu with host image "
                    "stages; host image sets: %llu binds, %llu made, %llu pool resets\n",
                    (unsigned long long)fs_stats.keys, (unsigned long long)fs_stats.built, fs_stats.build_seconds,
                    fs_stats.workers, fs_stats.busy_seconds, (unsigned long long)fs_stats.failed, (unsigned long long)fs_stats.evicted,
                    (unsigned long long)fs_stats.max_live, (unsigned long long)fs_stats.variant_draws,
                    (unsigned long long)fs_stats.fallback_draws, (unsigned long long)fs_stats.generic_draws,
                    (unsigned long long)fs_stats.host_image_draws, (unsigned long long)fs_stats.stage_set_binds,
                    (unsigned long long)fs_stats.stage_sets_made, (unsigned long long)fs_stats.stage_set_resets);
    if (opt_xf_split && (xf_stats.class_draws[0] || xf_stats.class_draws[1] || xf_stats.class_draws[2]))
        xlog::print(xlog::Level::info,
                    "[nv2a_vk] vertex pre-transform: %llu draws with the vertex program pipeline, %llu with the fixed "
                    "function one, %llu with both parts' (lit vertex programs), %llu waits for that one (%.1f s); "
                    "%llu vertices transformed (%llu / %llu / %llu by those pipelines) for %llu stream vertices; %llu pipeline binds (%llu in draw order), %llu dispatches; "
                    "program variants: %llu built (%.1f s, longest %.1f s), %llu failed; "
                    "draws: %llu with a variant, %llu with the interpreter (%llu while a variant builds, %llu over the variant limit)\n",
                    (unsigned long long)xf_stats.class_draws[0], (unsigned long long)xf_stats.class_draws[1],
                    (unsigned long long)xf_stats.class_draws[2], (unsigned long long)xf_stats.waits,
                    xf_stats.wait_seconds, (unsigned long long)xf_stats.vertices,
                    (unsigned long long)xf_stats.class_vertices[0], (unsigned long long)xf_stats.class_vertices[1],
                    (unsigned long long)xf_stats.class_vertices[2],
                    (unsigned long long)xf_stats.stream_vertices, (unsigned long long)xf_stats.binds,
                    (unsigned long long)xf_stats.binds_in_order, (unsigned long long)xf_stats.dispatches, (unsigned long long)xf_stats.built, xf_stats.build_seconds,
                    xf_stats.max_build_seconds, (unsigned long long)xf_stats.failed,
                    (unsigned long long)xf_stats.variant_draws, (unsigned long long)xf_stats.interp_draws,
                    (unsigned long long)xf_stats.building_draws, (unsigned long long)xf_stats.cap_draws);
    if (lean_stats.lean_draws || lean_stats.waits)
        xlog::print(xlog::Level::info,
                    "[nv2a_vk] lean pipeline: %llu draws with it, %llu with the full uber pipeline, %llu waits for "
                    "the full one (%.1f s)\n",
                    (unsigned long long)lean_stats.lean_draws, (unsigned long long)lean_stats.full_draws,
                    (unsigned long long)lean_stats.waits, lean_stats.wait_seconds);
    fs_queue.clear();
    if (device) {
        for (auto& kv : fs_variants)
            for (auto& q : kv.second->pipe)
                if (VkPipeline p = q.load()) vkDestroyPipeline(device, p, nullptr);
        for (VkPipeline p : fs_retired) vkDestroyPipeline(device, p, nullptr);
        for (auto& kv : vxf_variants)
            if (VkPipeline p = kv.second->pipe.load()) vkDestroyPipeline(device, p, nullptr);
    }
    fs_variants.clear();
    vxf_variants.clear();
    vxf_memo = nullptr;
    vxf_memo_key = ~uint64_t(0);
    fs_last = nullptr;
    fs_retired.clear();
}

void Nv2aVkRenderer::fs_collect() {
    for (VkPipeline p : fs_retired) vkDestroyPipeline(device, p, nullptr);
    fs_retired.clear();
}

// (Null: the draw uses the uber pipeline.)
VkPipeline Nv2aVkRenderer::fs_variant_pipeline(FsVariant& v, const Nv2aFsKey& key, bool vxf, uint64_t weight) {
    const VkPipeline uber = VK_NULL_HANDLE;
    const int f = vxf ? 1 : 0;
    const int st = v.state[f].load(std::memory_order_acquire);
    if (st == -1 && fs_sync) {   // (XERMU_FS_VARIANTS=2) built now
        const auto t0 = std::chrono::steady_clock::now();
        VkPipeline p = create_draw_pipeline(vxf, &key);
        fs_stats.build_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        v.pipe[f].store(p, std::memory_order_relaxed);
        v.state[f].store(p ? 1 : 2, std::memory_order_release);
        ++(p ? fs_stats.built : fs_stats.failed);
        if (p) { ++fs_stats.variant_draws; return p; }
        ++fs_stats.generic_draws;
        return uber;
    }
    if (st == -1) {   // first use of this flavour: queue its build
        v.state[f].store(0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(fs_mu);
            if (fs_queue.empty() && !fs_building) fs_busy_since = std::chrono::steady_clock::now();
            fs_queue.push_back({[this, key, f] { return create_draw_pipeline(f == 1, &key); }, &v.pipe[f], &v.state[f], &v.waiting[f], false});
        }
        fs_cv.notify_one();
        v.waiting[f].fetch_add(weight, std::memory_order_relaxed);
        ++fs_stats.fallback_draws;
        return uber;
    }
    if (st == 1) {
        ++fs_stats.variant_draws;
        return v.pipe[f].load(std::memory_order_relaxed);
    }
    if (st == 2) { ++fs_stats.generic_draws; return uber; }
    v.waiting[f].fetch_add(weight, std::memory_order_relaxed);
    ++fs_stats.fallback_draws;
    return uber;
}

VkPipeline Nv2aVkRenderer::uber_pipeline(bool vxf, bool lean_ok, uint32_t xf_class) {
    const int f = vxf ? 1 : 0;
    int st = draw_full_state[f].load(std::memory_order_acquire);
    // (The full vertex shader's lean pipeline: per transform class when split.)
    const VkPipeline lean = vxf ? draw_lean_pipeline[1]
                          : draw_lean_pipeline[0] ? draw_lean_pipeline[0]
                          : xf_class == 1u ? draw_lean_pipeline[2] : xf_class == 2u ? draw_lean_pipeline[3]
                          : VK_NULL_HANDLE;
    // The lean pipeline for every draw it covers, also once the full one is
    // built: it has fewer instructions and register spills (HL2, uber only:
    // 60.5 against 77.2 ns per fragment).
    if (lean && lean_ok) {
        ++lean_stats.lean_draws;
        return lean;
    }
    if (st == 0) {   // a draw the lean pipeline does not cover (or no lean one of this flavour)
        const auto t0 = std::chrono::steady_clock::now();
        do {
            draw_full_state[f].wait(0, std::memory_order_acquire);
            st = draw_full_state[f].load(std::memory_order_acquire);
        } while (st == 0);
        ++lean_stats.waits;
        lean_stats.wait_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }
    if (st != 1) return VK_NULL_HANDLE;   // (the build failed: pipeline_build_failed is set)
    ++lean_stats.full_draws;
    return vxf ? draw_vxf_pipeline : draw_pipeline;
}

uint32_t Nv2aVkRenderer::msaa_shader_mode(uint32_t raster_mode) const {
    return raster_mode == Nv2aCpuPusher::MSAA_CC2 && !caps.sample_locations ? Nv2aCpuPusher::MSAA_CC2_STD : raster_mode;
}

VkPipeline Nv2aVkRenderer::msaa_uber_pipeline(uint32_t msaa, bool vxf) {
    VkPipeline& p = msaa_uber[msaa - 1][vxf ? 1 : 0];
    if (!p) {
        const auto t0 = std::chrono::steady_clock::now();
        p = create_draw_pipeline(vxf, nullptr, false, 3, msaa);
        xlog::print(xlog::Level::info, "[nv2a_vk] draw pipeline (raster mode %u%s): %.1f s\n", msaa, vxf ? ", vxf" : "",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        if (!p) pipeline_build_failed.store(true, std::memory_order_relaxed);
    }
    return p;
}

VkPipeline Nv2aVkRenderer::uber_pipeline_for(uint32_t draw, bool vxf, uint32_t msaa) {
    if (msaa) return msaa_uber_pipeline(msaa, vxf);   // (no lean pipelines on the pixel grid)
    // The stages' class words are needed only where the lean pipeline may draw.
    bool lean_ok = false;
    uint32_t xf_class = 3;
    const bool have_lean = vxf ? draw_lean_pipeline[1] != VK_NULL_HANDLE
                               : draw_lean_pipeline[0] || draw_lean_pipeline[2] || draw_lean_pipeline[3];
    if (have_lean) {
        const auto* base = read_state();
        if (!vxf) xf_class = nv2a_xf_class(reinterpret_cast<const uint32_t*>(base), draw);
        const auto* ds = reinterpret_cast<const uint32_t*>(base + GpuBufferLayout::DRAW_STATE_OFFSET) + size_t(draw) * nv2a_rec::DRAW_STATE_DWORDS;
        const auto* ext = reinterpret_cast<const uint32_t*>(base + GpuBufferLayout::DRAW_EXT_OFFSET) + size_t(draw) * GpuBufferLayout::DRAW_EXT_DWORDS;
        lean_ok = true;
        for (unsigned t = 0; t < 4 && lean_ok; ++t) lean_ok = nv2a_tex_lean_ok(nv2a_tex_stage_key(ds, ext, t));
    }
    return uber_pipeline(vxf, lean_ok, xf_class);
}

VkPipeline Nv2aVkRenderer::fs_pipeline_for(uint32_t draw, bool vxf, uint32_t vertices, bool zmono, uint32_t msaa) {
    if (!fs_on) return uber_pipeline_for(draw, vxf, msaa);
    const auto* base = read_state();
    const auto* ds = reinterpret_cast<const uint32_t*>(base + GpuBufferLayout::DRAW_STATE_OFFSET) + size_t(draw) * nv2a_rec::DRAW_STATE_DWORDS;
    const auto* ext = reinterpret_cast<const uint32_t*>(base + GpuBufferLayout::DRAW_EXT_OFFSET) + size_t(draw) * GpuBufferLayout::DRAW_EXT_DWORDS;
    const uint32_t host_mask = texcache.host_images ? texcache.host_mask(draw) : 0u;
    // (The draw's vertex state version's registers, as the shaders' vs_read().)
    const uint32_t version = ext[nv2a_rec::EXT_VSTATE] & 0xFFFFu;
    const uint32_t* regs = version < 256u ? reinterpret_cast<const uint32_t*>(base + GpuBufferLayout::VSTATE_OFFSET) +
                                                size_t(version) * GpuBufferLayout::VSTATE_REG_DWORDS
                                          : nullptr;
    Nv2aFsKey key = nv2a_fs_key_for(ds, ext, texcache.enabled, fs_axes, host_mask, regs, fs_scissor);
    if (zmono && key.sc[Nv2aFsKey::RASTER] && nv2a_early_depth_ok(ds, ext)) key.sc[Nv2aFsKey::RASTER] |= RK_EARLY_DEPTH;
    key.sc[Nv2aFsKey::MSAA] = msaa;
    if (key.generic()) { ++fs_stats.generic_draws; return uber_pipeline_for(draw, vxf, msaa); }
    for (unsigned t = 0; t < 4; ++t)
        if (key.sc[Nv2aFsKey::TEX_STAGE + t] & 0x200u) { ++fs_stats.host_image_draws; break; }
    ++fs_tick;
    if (!fs_last || key != fs_last_key) {
        auto it = fs_variants.find(key);
        if (it == fs_variants.end()) {
            // A new key: retire the least recently used variant beyond the
            // bound (only a finished one: the worker may hold the others).
            if (fs_variants.size() >= FS_VARIANT_MAX) {
                auto lru = fs_variants.end();
                for (auto j = fs_variants.begin(); j != fs_variants.end(); ++j)
                    if (!j->second->busy() &&
                        (lru == fs_variants.end() || j->second->last_use < lru->second->last_use)) lru = j;
                if (lru != fs_variants.end()) {
                    for (auto& q : lru->second->pipe)
                        if (VkPipeline p = q.load()) fs_retired.push_back(p);
                    fs_variants.erase(lru);
                    ++fs_stats.evicted;
                }
            }
            it = fs_variants.emplace(key, std::make_unique<FsVariant>()).first;
            ++fs_stats.keys;
            fs_stats.max_live = std::max<uint64_t>(fs_stats.max_live, fs_variants.size());
        }
        fs_last_key = key;
        fs_last = it->second.get();
    }
    FsVariant& v = *fs_last;
    v.last_use = fs_tick;
    // (A draw's weight: an upper bound of its pixels, the batch clip's area,
    // plus its vertices; vertices alone rank a full-screen pass, 4 vertices
    // for some 300k pixels, below a small mesh.)
    const uint64_t area = fs_scissor ? uint64_t(fs_scissor[2]) * fs_scissor[3] : 0;
    if (VkPipeline p = fs_variant_pipeline(v, key, vxf, area + uint64_t(vertices) * 16)) return p;
    return uber_pipeline_for(draw, vxf, msaa);
}

VkPipeline Nv2aVkRenderer::create_draw_pipeline(bool vxf, const Nv2aFsKey* key, bool lean, uint32_t xf_parts,
                                                uint32_t msaa) {
    const uint32_t* vs = vxf ? spv_nv2a_draw_vert_vxf : spv_nv2a_draw_vert;
    const size_t vs_words = vxf ? spv_nv2a_draw_vert_vxf_size : spv_nv2a_draw_vert_size;
    // (With host images possible: the NV2A_HOST_IMAGES build, which keys
    // without class bit 9 compile to the shader without them.)
    if (caps.interlock && texcache.host_capable)
        return create_graphics_pipeline(vs, vs_words, spv_nv2a_draw_frag_hostimg, spv_nv2a_draw_frag_hostimg_size,
                                        rt_render_pass, 0, key, lean, xf_parts, msaa);
    return caps.interlock
        ? create_graphics_pipeline(vs, vs_words, spv_nv2a_draw_frag, spv_nv2a_draw_frag_size, rt_render_pass, 0, key,
                                   lean, xf_parts, msaa)
        : create_graphics_pipeline(vs, vs_words, spv_nv2a_draw_frag_portable, spv_nv2a_draw_frag_portable_size,
                                   rt_render_pass, 0, key, lean, xf_parts, msaa);
}

VkPipeline Nv2aVkRenderer::create_compute_pipeline(const uint32_t* code, size_t words,
                                                   const VkSpecializationInfo* spec) {
    VkShaderModule m = create_shader(device, code, words);
    VkComputePipelineCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = spec;
    ci.layout = layout;
    if (caps.pipeline_stats) ci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    VkPipeline p = VK_NULL_HANDLE;
    {
        if (tl_pipe_cache_turnstile) std::lock_guard<std::mutex> gate(pipe_cache_turnstile);   // (an overdue save first)
        std::shared_lock<std::shared_mutex> lk(pipe_cache_rw);   // (not during a save)
        vk_check(vkCreateComputePipelines(device, pipe_cache, 1, &ci, nullptr, &p),
                 "compute pipeline");
    }
    if (p) pipe_cache_built();
    vkDestroyShaderModule(device, m, nullptr);
    if (caps.pipeline_stats && p) log_pipeline_stats(p);
    return p;
}

// One pipeline built on a thread of its own: pipeline creation compiles the
// ubershaders, seconds each on a cold driver shader cache (logged with its
// time), so they build in parallel, and the caller goes on meanwhile.
void Nv2aVkRenderer::start_pipeline_build(const char* what, uint64_t weight, VkPipeline* out,
                                          std::function<VkPipeline()> build, bool required,
                                          std::atomic<int>* state) {
    if (pipeline_threads.empty()) pipeline_builds_start = std::chrono::steady_clock::now();
    if (required) {
        pipeline_weight_total += weight;
        pipeline_builds_pending.fetch_add(1, std::memory_order_acq_rel);
    }
    pipeline_threads.emplace_back([this, what, weight, out, required, state, build = std::move(build)] {
        // A driver's compile holds its own host memory: at most two compiles
        // at a time, one on a host with under 8 GB (which reports somewhat
        // less than 8 GiB), which bounds what pipeline builds take.
        static std::counting_semaphore<2> slots([] {
            const uint64_t ram = host_ram_bytes();
            return ram && ram < (7ull << 30) ? 1 : 2;
        }());
        slots.acquire();
        const auto t0 = std::chrono::steady_clock::now();
        *out = build();
        slots.release();
        if (!*out && (required || state)) pipeline_build_failed.store(true, std::memory_order_relaxed);
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        xlog::print(xlog::Level::debug, "[nv2a_vk] %s pipeline: %.1f s (%.1f s after the first build's start)\n", what,
                    secs, pipeline_build_seconds());
        if (state) {
            state->store(*out ? 1 : 2, std::memory_order_release);
            state->notify_all();
        }
        if (!required && state) return;   // (a background build with a state of its own)
        if (!required) {   // (the GLSL parser's, see parser_pipeline_done)
            parser_pipeline_done.store(true, std::memory_order_release);
            parser_pipeline_done.notify_all();
            return;
        }
        pipeline_weight_done.fetch_add(weight, std::memory_order_acq_rel);
        if (pipeline_builds_pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            xlog::print(xlog::Level::info, "[nv2a_vk] pipelines ready after %.1f s\n", pipeline_build_seconds());
            pipeline_builds_pending.notify_all();
        }
    });
}

bool Nv2aVkRenderer::wait_pipelines() {
    for (uint32_t n = pipeline_builds_pending.load(std::memory_order_acquire); n != 0;
         n = pipeline_builds_pending.load(std::memory_order_acquire))
        pipeline_builds_pending.wait(n, std::memory_order_acquire);
    if (parser_pipeline_required) {
        while (!parser_pipeline_done.load(std::memory_order_acquire))
            parser_pipeline_done.wait(false, std::memory_order_acquire);
        if (!pushbuf_pipeline) return false;
    }
    return !pipeline_build_failed.load(std::memory_order_relaxed);
}

void Nv2aVkRenderer::choose_pusher() {
    // Higher-order patches: only the CPU parser evaluates them (the GPU
    // parser flags them, pushbuf_parse.glsl evaluator_method()).
    if (!cpu_pusher && ctl()->evaluator[3] != 0u) {
        if (pusher_mode == PusherMode::Gpu) {
            static bool told = false;
            if (!told) xlog::print(xlog::Level::warning, "[nv2a_vk] higher-order patches: not drawn by the GPU parser "
                                                         "(XERMU_PUSHER=gpu)\n");
            told = true;
        } else {
            xlog::print(xlog::Level::info, "[nv2a_vk] push buffer parser: CPU (higher-order patches)\n");
            cpu_pusher = true;
            cpu_parser.invalidate();   // (the GPU parser wrote the state buffer)
            choice.phase = PusherChoice::Decided;
            return;
        }
    }
    if (pusher_mode != PusherMode::Auto || choice.phase == PusherChoice::Decided) return;
    using clk = std::chrono::steady_clock;
    constexpr double WARMUP_S = 1.0, CPU_S = 0.75, GPU_S = 1.0;
    constexpr uint64_t MIN_METHODS = 2000;   // fewer in a window: too little to tell
    const clk::time_point now = clk::now();
    const PfifoControlBlock* c = ctl();
    using P = PusherChoice;
    auto next = [&](P::Phase p) {
        choice.phase = p;
        choice.window_start = now;
        choice.methods_at_window = c->stat_methods;
    };
    if (choice.window_start == clk::time_point{}) { next(P::Warmup); return; }
    const double secs = std::chrono::duration<double>(now - choice.window_start).count();
    const uint64_t window_methods = uint32_t(c->stat_methods - choice.methods_at_window);
    switch (choice.phase) {
    case P::Warmup:
        if (secs >= WARMUP_S) next(P::Cpu1);
        break;
    case P::Cpu1:
        if (secs < CPU_S) break;
        choice.methods[0] += window_methods;
        next(P::WaitGpu);
        [[fallthrough]];
    case P::WaitGpu:
        if (!parser_pipeline_done.load(std::memory_order_acquire)) break;
        // (Its draws use the full uber pipeline: not before that is built.)
        if (draw_full_state[0].load(std::memory_order_acquire) == 0) break;
        if (!pushbuf_pipeline) {   // (the GLSL parser's pipeline failed to build)
            xlog::print(xlog::Level::info, "[nv2a_vk] push buffer parser: CPU (no GPU parser pipeline)\n");
            choice.phase = P::Decided;
            break;
        }
        cpu_pusher = false;
        gpu_parse_cost_ns = 0;
        next(P::Gpu);
        break;
    case P::Gpu:
        if (secs < GPU_S) break;
        choice.cost_ns[1] = gpu_parse_cost_ns;
        choice.methods[1] = window_methods;
        cpu_pusher = true;
        cpu_parser.invalidate();   // (the GPU parser wrote the state buffer)
        next(P::Cpu2);
        break;
    case P::Cpu2: {
        if (secs < CPU_S) break;
        choice.methods[0] += window_methods;
        choice.phase = P::Decided;
        const double cpu = choice.methods[0] ? choice.cost_ns[0] / double(choice.methods[0]) : 0.0;
        const double gpu = choice.methods[1] ? choice.cost_ns[1] / double(choice.methods[1]) : 0.0;
        const bool enough = choice.methods[0] >= MIN_METHODS && choice.methods[1] >= MIN_METHODS;
        // The GPU only when clearly cheaper: the CPU parser leaves the GPU
        // and its queue to the raster passes.
        cpu_pusher = !(enough && gpu < 0.8 * cpu);
        if (enough)
            xlog::print(xlog::Level::info, "[nv2a_vk] push buffer parser: %s (measured: CPU %.1f ns per method "
                                           "over %llu, GPU %.1f ns per method over %llu)\n",
                        cpu_pusher ? "CPU" : "GPU", cpu, (unsigned long long)choice.methods[0], gpu,
                        (unsigned long long)choice.methods[1]);
        else
            xlog::print(xlog::Level::info, "[nv2a_vk] push buffer parser: CPU (too few methods to measure: %llu, %llu)\n",
                        (unsigned long long)choice.methods[0], (unsigned long long)choice.methods[1]);
        break;
    }
    case P::Decided:
        break;
    }
}

void Nv2aVkRenderer::need_parser_pipeline() {
    if (cpu_puller) return;
    if (pusher_mode == PusherMode::Gpu) parser_pipeline_required = true;
    if (pusher_mode == PusherMode::Cpu || parser_pipeline_started || !device) return;
    parser_pipeline_started = true;
    // (Counted in the progress when it is waited for.)
    const bool counted = parser_pipeline_required;
    if (counted) pipeline_weight_total += spv_pushbuf_parse_comp_size;
    // Specialization constant 0: the workgroup size (parser_lanes).
    start_pipeline_build("push buffer parser", spv_pushbuf_parse_comp_size, &pushbuf_pipeline, [this, counted] {
        // Specialization constant 1: TEX_EXTENT_BY_FORMAT (XERMU_TEX_EXTENT);
        // 2: PROGRAM_SAME (XERMU_PROGRAM_SAME).
        const VkSpecializationMapEntry lanes_entry[3] = { { 0, 0, sizeof(uint32_t) },
                                                          { 1, sizeof(uint32_t), sizeof(VkBool32) },
                                                          { 2, 2 * sizeof(uint32_t), sizeof(VkBool32) } };
        const uint32_t spec_data[3] = { parser_lanes, cpu_parser.tex_extent_by_format ? VK_TRUE : VK_FALSE,
                                        cpu_parser.program_same ? VK_TRUE : VK_FALSE };
        const VkSpecializationInfo lanes_spec = { 3, lanes_entry, sizeof spec_data, spec_data };
        VkPipeline p = create_compute_pipeline(spv_pushbuf_parse_comp, spv_pushbuf_parse_comp_size, &lanes_spec);
        if (counted) pipeline_weight_done.fetch_add(spv_pushbuf_parse_comp_size, std::memory_order_acq_rel);
        return p;
    }, false);
}

bool Nv2aVkRenderer::create_pipelines(VkRenderPass present_pass) {
    // The GLSL parser when it is or may be used (Gpu, Auto): its ubershader
    // takes the longest to compile.
    need_parser_pipeline();
    // The store gets a pipeline object of its own although the shader is
    // the same: Mesa ANV (22.3) keeps running a stale compute pipeline when
    // the compute pipeline bound before a render pass is bound again after
    // it (the parser ran in the store's place, corrupting the pusher state
    // and hanging the GPU).  So do the clear and the draw slot cull.
    const uint64_t surface_words = spv_surface_comp_size;
    VkPipeline* surfaces[] = { &surface_pipeline, &surface_store_pipeline, &surface_clear_pipeline,
                               caps.full() ? nullptr : &draw_cull_pipeline };
    for (VkPipeline* p : surfaces)
        if (p) start_pipeline_build("surface", surface_words, p, [this] {
            return create_compute_pipeline(spv_surface_comp, spv_surface_comp_size);
        });
    if (texcache.enabled)
        start_pipeline_build("texture decode", spv_texdecode_comp_size, &texcache.decode_pipeline, [this] {
            return create_compute_pipeline(spv_texdecode_comp, spv_texdecode_comp_size);
        });
    // One of the draw fragment shaders: only its pipelines are compiled.
    // With the lean pipeline (opt_lean) the draws' first pipeline is the
    // lean one of the flavour they use ([1] with the vertex pre-transform),
    // and that flavour's full pipeline builds in the background; the other
    // flavour (the full vertex shader, which draws use when the records do
    // not fit, and the GPU parser's own draws always) has the full pipeline
    // only, built in the background too unless the GPU parser is asked for.
    const uint64_t frag_words = caps.interlock ? spv_nv2a_draw_frag_size : spv_nv2a_draw_frag_portable_size;
    const bool lean = opt_lean;
    const bool lean0 = lean && !vxf_records && pusher_mode != PusherMode::Gpu;
    if (lean0 && opt_xf_split) {
        // (Per transform class: each compiles its part of the vertex shader.)
        start_pipeline_build("draw (lean, vertex programs)", spv_nv2a_draw_vert_size / 2 + frag_words,
                             &draw_lean_pipeline[2], [this] { return create_draw_pipeline(false, nullptr, true, 1); });
        start_pipeline_build("draw (lean, fixed function)", spv_nv2a_draw_vert_size / 2 + frag_words,
                             &draw_lean_pipeline[3], [this] { return create_draw_pipeline(false, nullptr, true, 2); });
    } else if (lean0) {
        start_pipeline_build("draw (lean)", spv_nv2a_draw_vert_size + frag_words, &draw_lean_pipeline[0],
                             [this] { return create_draw_pipeline(false, nullptr, true); });
    }
    start_pipeline_build(caps.interlock ? "draw" : "draw (portable)", spv_nv2a_draw_vert_size + frag_words,
                         &draw_pipeline, [this] { return create_draw_pipeline(false, nullptr); },
                         !lean || pusher_mode == PusherMode::Gpu, &draw_full_state[0]);
    if (vxf_records) {
        // The pre-transform pass: with the transform split, a pipeline per
        // transform class first (the vertex program interpreter only, the
        // fixed function only) and the one with both parts in the
        // background (see vxf_class_pipeline).
        auto vxf_build = [this](uint32_t parts) {
            return [this, parts] {
                // Specialization constants 3 / 4: nv2a_xform.glsl XF_PROGRAM / XF_FIXED.
                const VkSpecializationMapEntry e[2] = { { 3, 0, sizeof(VkBool32) },
                                                        { 4, sizeof(VkBool32), sizeof(VkBool32) } };
                const VkBool32 d[2] = { (parts & 1u) ? VK_TRUE : VK_FALSE, (parts & 2u) ? VK_TRUE : VK_FALSE };
                const VkSpecializationInfo spec = { 2, e, sizeof d, d };
                return create_compute_pipeline(spv_nv2a_vxf_comp, spv_nv2a_vxf_comp_size, &spec);
            };
        };
        if (opt_xf_split) {
            start_pipeline_build("vertex pre-transform (vertex programs)", spv_nv2a_vxf_comp_size / 2,
                                 &vxf_class_pipeline[0], vxf_build(1));
            start_pipeline_build("vertex pre-transform (fixed function)", spv_nv2a_vxf_comp_size / 2,
                                 &vxf_class_pipeline[1], vxf_build(2));
        }
        start_pipeline_build("vertex pre-transform", spv_nv2a_vxf_comp_size, &vxf_pipeline, vxf_build(3),
                             !opt_xf_split, &vxf_full_state);
        if (lean)
            start_pipeline_build("draw (vxf, lean)", spv_nv2a_draw_vert_vxf_size + frag_words, &draw_lean_pipeline[1],
                                 [this] { return create_draw_pipeline(true, nullptr, true); });
        start_pipeline_build("draw (vxf)", spv_nv2a_draw_vert_vxf_size + frag_words, &draw_vxf_pipeline,
                             [this] { return create_draw_pipeline(true, nullptr); }, !lean, &draw_full_state[1]);
    }
    if (present_pass)
        start_pipeline_build("scanout", spv_scanout_vert_size + spv_scanout_frag_size, &scanout_pipeline,
                             [this, present_pass] {
            return create_graphics_pipeline(spv_scanout_vert, spv_scanout_vert_size,
                                            spv_scanout_frag, spv_scanout_frag_size, present_pass, 1);
        });
    return true;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool Nv2aVkRenderer::init(VkDevice dev, VkPhysicalDevice phys, VkQueue q, uint32_t family,
                          VkRenderPass present_pass, const Capabilities& device_caps) {
    device = dev;
    physical = phys;
    rt_blocks.init(dev, phys);
    queue = q;
    queue_family = family;
    caps = device_caps;
    host_memory_ext = caps.host_memory;

    // llvmpipe (lavapipe) ends all loops of a shader invocation after 65535
    // iterations in total (gallivm's loop limiter), wherever they are: the
    // serial parser must end its dispatches before that, between methods.
    // Its count is an estimate (the larger loops, a fixed charge per
    // method), so the budget leaves a wide reserve: 20000 (golden: the XDK
    // Fog sample's text, cut where a forced exit fell).
    // XERMU_VK_LOOP_BUDGET overrides it (0 = none).
    {
        VkPhysicalDeviceVulkan12Properties p12 = {};
        p12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
        VkPhysicalDeviceProperties2 p2 = {};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &p12;
        vkGetPhysicalDeviceProperties2(physical, &p2);
        parser_loop_budget = p12.driverID == VK_DRIVER_ID_MESA_LLVMPIPE ? 20000u : 0u;
        if (const char* e = getenv("XERMU_VK_LOOP_BUDGET")) parser_loop_budget = uint32_t(strtoul(e, nullptr, 0));
        if (parser_loop_budget)
            xlog::print(xlog::Level::info, "[nv2a_vk] parser dispatches capped at %u loop iterations\n", parser_loop_budget);
        // The parser's workgroup: invocation 0 parses, all of them copy each
        // draw's state (pushbuf_parse.comp.glsl, "Cooperative copies").
        // 128 invocations (the minimum maxComputeWorkGroupInvocations):
        // Gauntlet Dark Legacy in-game on an Intel Xe parsed slower with
        // 8, 16, 32 and 64, about the same with 256.  On llvmpipe one (its
        // invocations are CPU loops; a barrier switches between all of
        // them).
        // XERMU_VK_PARSE_LANES overrides it.
        // Which push buffer parser (see pusher_mode): XERMU_PUSHER=auto|cpu|gpu
        // overrides the caller's choice.
        if (const char* e = getenv("XERMU_PUSHER"); e && *e) {
            if (pusher_mode_from_name(e, pusher_mode)) pusher_mode_env = true;
            else xlog::print(xlog::Level::warning, "[nv2a_vk] XERMU_PUSHER=%s: not auto, cpu or gpu\n", e);
        }
        cpu_pusher = pusher_mode != PusherMode::Gpu;
        xlog::print(xlog::Level::info, "[nv2a_vk] push buffer parser: %s%s\n", pusher_mode_name(pusher_mode),
                    pusher_mode == PusherMode::Auto ? " (measured on the title: CPU or GPU)" : "");
        parser_lanes = p12.driverID == VK_DRIVER_ID_MESA_LLVMPIPE ? 1u : 128u;
        // The draw fragment shader's variants pre-specialised (specialize_spirv()) on Intel's
        // Windows driver, which does not fold specialisation constants far enough itself;
        // XERMU_VK_SPECIALIZE=0 / 1 overrides it.
        fs_pre_specialize = p12.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
        if (const char* e = getenv("XERMU_VK_SPECIALIZE"); e && *e) fs_pre_specialize = *e != '0';
        if (fs_pre_specialize && !spirv_opt_built_in()) {
            fs_pre_specialize = false;
            xlog::print(xlog::Level::info, "[nv2a_vk] draw fragment variants: not pre-specialised (SPIRV-Tools not built in: XERMU_SPIRV_OPT=OFF)\n");
        }
        if (fs_pre_specialize) xlog::print(xlog::Level::info, "[nv2a_vk] draw fragment variants: pre-specialised (SPIRV-Tools)\n");
        pipe_cache_open(p2.properties, std::strstr(p12.driverInfo, "Mesa") != nullptr);
        if (const char* e = getenv("XERMU_VK_PARSE_LANES")) parser_lanes = uint32_t(strtoul(e, nullptr, 0));
        parser_lanes = std::clamp(parser_lanes, 1u, std::min(p2.properties.limits.maxComputeWorkGroupSize[0],
                                                             p2.properties.limits.maxComputeWorkGroupInvocations));
        // Every iteration's raster passes go into the next submission with
        // the CPU-known draw count (an extra fence wait per iteration), on
        // every driver: only then are all submissions bounded in time (see
        // submit_target_ns; the batched submissions draw the GPU's counts).
        // (ANV, Mesa 22.3, also emits every one of maxDrawCount slots of
        // vkCmdDrawIndirectCount as a predicated draw: about 1.2 ms per
        // iteration for MAX_DRAWS slots on an Intel Xe, also with no draws.)
        // XERMU_VK_PIPELINED_RASTER=0 keeps the batched submissions.
        pipelined_raster = true;
        if (const char* e = getenv("XERMU_VK_PIPELINED_RASTER")) pipelined_raster = *e == '1';
        // XERMU_TEX_EXTENT=0: the parser's old texture extent bound (see
        // pushbuf_parse.glsl tex_extent()), both parsers.
        if (const char* e = getenv("XERMU_TEX_EXTENT"); e && *e == '0') {
            cpu_parser.tex_extent_by_format = false;
            xlog::print(xlog::Level::info, "[nv2a_vk] texture extent: the old bound (XERMU_TEX_EXTENT=0)\n");
        }
        // XERMU_PROGRAM_SAME=0: every program upload word ends the batch,
        // also one equal to the stored word (pushbuf_parse.glsl
        // batch_end_reason()), both parsers.
        if (const char* e = getenv("XERMU_PROGRAM_SAME"); e && *e == '0') {
            cpu_parser.program_same = false;
            xlog::print(xlog::Level::info, "[nv2a_vk] program upload: every word ends the batch (XERMU_PROGRAM_SAME=0)\n");
        }
        if (pipelined_raster)
            xlog::print(xlog::Level::info, "[nv2a_vk] raster passes pipelined with CPU-known draw counts\n");
    }

    // XERMU_VK_STATE_SLOTS=1..24 (see state_slots).
    state_slots_max = MAX_STATE_SLOTS;
    // The integer filter on the texels' decoded bytes (default on; 0: on
    // their float values rounded back, as before).
    if (const char* e = getenv("XERMU_VK_ISUM_BYTES")) opt_isum_bytes = *e != '0';
    // The draws' texture records (default on; 0: the parser writes none and
    // the fragment shader works the layout out per fragment, as before).
    if (const char* e = getenv("XERMU_VK_TEXREC")) opt_texrec = *e != '0';
    // The lean draw pipeline for the draws it covers, the full one built in
    // the background for the others (default on; 0: the full pipelines only,
    // all built before the first draw, as before).
    if (const char* e = getenv("XERMU_VK_LEAN")) opt_lean = *e != '0';
    // The transform split: the vertex pre-transform pass (and the full
    // vertex shader's lean pipelines) per transform class first, the
    // shader with both parts in the background (default on; 0: that one
    // only, built before the first draw, as before).
    if (const char* e = getenv("XERMU_VK_XF_SPLIT")) opt_xf_split = *e != '0';
    if (const char* e = getenv("XERMU_VK_STATE_SLOTS"); e && *e)
        state_slots_max = std::clamp(uint32_t(strtoul(e, nullptr, 0)), 1u, MAX_STATE_SLOTS);
    if (!create_state_buffer()) return false;
    if (!create_vxf_buffer()) return false;
    if (!texcache.create(device, physical, 1)) return false;
    {
        // The host images' descriptor array: as many as the limits leave
        // beside the other bindings, at most 1024 (none without the feature).
        // (Update-after-bind, caps.host_images_uab: its limits, 1024 there.)
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(physical, &props);
        const uint32_t lim = caps.host_images_uab ? 1024u + 16u
                                                  : std::min(props.limits.maxPerStageDescriptorSampledImages,
                                                             props.limits.maxDescriptorSetSampledImages);
        const uint32_t n = caps.host_images && lim > 32 ? std::min(lim - 16, 1024u) : 0u;
        if (!texcache.init_host_images(device, physical, queue, queue_family, n)) return false;
    }
    if (!create_descriptors()) return false;
    if (!create_render_target()) return false;
    if (!create_pipelines(present_pass)) return false;
    fs_start();
    if (texcache.enabled) texcache.bc_selftest(device, physical, queue, queue_family, caps.bc_textures);
    if (texcache.enabled) texcache.texbuf_selftest(device, physical, queue, queue_family);
    if (texcache.enabled) texcache.filter_selftest(device, physical, queue, queue_family);
    texcache.host_images = texcache.host_capable && texcache.filter_exact;
    if (texcache.enabled)
        xlog::print(xlog::Level::info, "[texcache] host images: %s\n",
                    texcache.host_images ? "on (the device's filter)"
                    : !caps.host_images ? "off (no non-uniform sampled image array indexing / runtime arrays)"
                    : !texcache.host_capable ? "off (XERMU_TEXCACHE_HOSTIMG=0 or no descriptor room)"
                                             : "off (the filter self-test)");

    VkCommandPoolCreateInfo cpi = {};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = queue_family;
    vk_check(vkCreateCommandPool(device, &cpi, nullptr, &cmd_pool), "command pool");
    VkCommandBufferAllocateInfo cai = {};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = cmd_pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = SUBMIT_SLOTS;
    vk_check(vkAllocateCommandBuffers(device, &cai, cmd_slots), "command buffer");
    vk_check(vkAllocateCommandBuffers(device, &cai, cmd_pre), "command buffer");
    if (gpu_cost) cost_selftest();
    VkFenceCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (VkFence& f : slot_fences) vk_check(vkCreateFence(device, &fci, nullptr, &f), "fence");
    timeline = GpuTimeline{};
    submitted_mt.store(0, std::memory_order_relaxed);
    if (caps.timeline) {
        VkSemaphoreTypeCreateInfo tci = {};
        tci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        tci.initialValue = 0;
        VkSemaphoreCreateInfo sci = {};
        sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        sci.pNext = &tci;
        if (vkCreateSemaphore(device, &sci, nullptr, &timeline.sem) != VK_SUCCESS) timeline.sem = VK_NULL_HANDLE;
    }
    xlog::print(xlog::Level::info, "[nv2a_vk] submission completion: %s\n",
                timeline.sem ? "timeline semaphore" : "fences");
    cmd_render = cmd_slots[0];
    frame_fence = slot_fences[0];
    // XERMU_HOST_PERF=1: the [host-perf] lines at info level (measurements
    // without the rest of the debug log).
    host_perf_info = getenv("XERMU_HOST_PERF") && getenv("XERMU_HOST_PERF")[0] == '1';
    host_perf_on = host_perf_info || xlog::enabled(xlog::Level::debug);
    if (const char* e = getenv("XERMU_VK_SUBMIT_DEPTH"))
        submit_depth = std::clamp(uint32_t(strtoul(e, nullptr, 0)), 1u, SUBMIT_SLOTS);
    profiler.init(device, physical, queue_family, ITERATIONS_PER_SUBMIT);

    // Timestamps for the submission time budget (submit_target_ns); without
    // them the work per submission stays at its starting limits.
    {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(physical, &props);
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &nq, nullptr);
        VkQueueFamilyProperties qf[16];
        nq = std::min(nq, 16u);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &nq, qf);
        const uint32_t bits = queue_family < nq ? qf[queue_family].timestampValidBits : 0;
        if (bits && props.limits.timestampPeriod > 0) {
            VkQueryPoolCreateInfo qi = {};
            qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = TS_PER_SLOT * SUBMIT_SLOTS;
            if (vkCreateQueryPool(device, &qi, nullptr, &submit_ts_pool) != VK_SUCCESS) submit_ts_pool = VK_NULL_HANDLE;
            submit_ns_per_tick = props.limits.timestampPeriod;
            submit_ts_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
        }
        if (!submit_ts_pool)
            xlog::print(xlog::Level::info, "[nv2a_vk] no timestamps: submissions not timed (fixed limits)\n");
        if (const char* e = getenv("XERMU_VK_SUBMIT_MS")) submit_target_ns = std::max(1.0, atof(e)) * 1e6;
        raster_ns_per_vertex = submit_target_ns / RASTER_CHUNK_START;
        if (const char* e = getenv("XERMU_VK_CHUNK_FAST"); e && *e == '0') {
            chunk_fast = false;
            xlog::print(xlog::Level::info, "[nv2a_vk] raster parts: the time per vertex decays 0.9 per part (XERMU_VK_CHUNK_FAST=0)\n");
        }
    }
    return cmd_slots[SUBMIT_SLOTS - 1] && slot_fences[SUBMIT_SLOTS - 1];
}

void Nv2aVkRenderer::stop_threads() {
    for (std::thread& t : pipeline_threads)
        if (t.joinable()) t.join();
    pipeline_threads.clear();
    fs_stop();
}

void Nv2aVkRenderer::destroy() {
    // The builds first: they use the device and write the pipeline handles.
    stop_threads();
    if (!device) return;
    if (pipe_cache) {
        pipe_cache_save(true);
        xlog::print(xlog::Level::info, "[nv2a_vk] pipeline cache: %u pipelines built through it, %.1f MB at open, "
                    "%.1f MB at the last of %u saves\n", pipe_cache_new.load(), pipe_cache_loaded / 1048576.0,
                    pipe_cache_saved / 1048576.0, pipe_cache_saves);
        vkDestroyPipelineCache(device, pipe_cache, nullptr);
        pipe_cache = VK_NULL_HANDLE;
    }
    profiler.destroy();
    if (submit_ts_pool) vkDestroyQueryPool(device, submit_ts_pool, nullptr);
    submit_ts_pool = VK_NULL_HANDLE;
    destroy_ram_buffer();
    for (VkFence& f : slot_fences)
        if (f) { vkDestroyFence(device, f, nullptr); f = VK_NULL_HANDLE; }
    if (timeline.sem) vkDestroySemaphore(device, timeline.sem, nullptr);
    timeline = GpuTimeline{};
    if (getenv("XERMU_VK_SLOT_STATS") && getenv("XERMU_VK_SLOT_STATS")[0] == '1') {
        const SlotStats& t = slot_stats;
        xlog::print(xlog::Level::info, "[nv2a_vk] state slots %u: batches %llu (parsed while the GPU rastered "
                    "the previous one: %llu); waits for the GPU by cause: RAM write %llu, RAM read %llu, zpass %llu, "
                    "host images %llu, slot reuse %llu; texture hashes skipped (queued stores) %llu; synced %llu MB; "
                    "RAM mirror copied %llu MB; stores postponed %llu (merged into the next batch's %llu); owned across a render end %llu (merged then %llu, "
                    "written back on request %llu)\n", state_slots,
                    (unsigned long long)t.batches, (unsigned long long)t.overlapped,
                    (unsigned long long)t.drain_ram_write, (unsigned long long)t.drain_ram_read,
                    (unsigned long long)t.drain_zpass,
                    (unsigned long long)t.drain_texcache_images, (unsigned long long)t.drain_slot_reuse,
                    (unsigned long long)t.texcache_hash_skips, (unsigned long long)(slot_sync.synced_bytes >> 20),
                    (unsigned long long)(mirror_pages_copied >> 8), (unsigned long long)t.stores_postponed,
                    (unsigned long long)t.stores_chained, (unsigned long long)t.stores_owned,
                    (unsigned long long)t.owned_chained, (unsigned long long)t.owned_asked);
        xlog::print(xlog::Level::info, "[nv2a_vk] surface pool: loads %llu, skipped (resident) %llu, %llu of them in entries 1..; "
                    "misses that reused a valid entry %llu\n", (unsigned long long)surf_pool.loaded,
                    (unsigned long long)surf_pool.skipped, (unsigned long long)surf_pool.pool_hits,
                    (unsigned long long)surf_pool.evicted);
        const Nv2aVertexArena::Stats& a = arena_stats;
        xlog::print(xlog::Level::info, "[nv2a_vk] vertex arena%s: batches %llu, array draws %llu, attributes copied %llu "
                    "(left on RAM: no room %llu, GPU writes %llu, other %llu), %llu MB in %llu spans (%llu reused), "
                    "largest batch %u KB; kick snapshots %llu MB (spans left watched %llu, storage peak %llu KB), "
                    "copies from them %llu (partly %llu), covered but left on RAM %llu\n", vertex_arena_on ? "" : " (off)",
                    (unsigned long long)a.batches, (unsigned long long)a.draws, (unsigned long long)a.attrs,
                    (unsigned long long)a.attrs_full, (unsigned long long)a.attrs_hazard, (unsigned long long)a.attrs_odd,
                    (unsigned long long)(a.bytes >> 20), (unsigned long long)a.spans, (unsigned long long)a.reused,
                    a.max_batch_bytes >> 10, (unsigned long long)(a.snap_bytes >> 20), (unsigned long long)a.snap_left,
                    (unsigned long long)(a.snap_peak >> 10), (unsigned long long)a.snap_copies,
                    (unsigned long long)a.snap_partial, (unsigned long long)a.snap_hazard);
        if (group_stats[0])
            xlog::print(xlog::Level::info, "[nv2a_vk] grouped submissions: %llu with %llu batches, %llu closed early\n",
                        (unsigned long long)group_stats[0], (unsigned long long)group_stats[1],
                        (unsigned long long)group_stats[2]);
        if (defer_stats.deferred || defer_stats.drained || defer_stats.refused)
            xlog::print(xlog::Level::info, "[nv2a_vk] deferred render end: renders %llu, left in flight %llu, "
                        "drained (refused %llu) %llu; other threads' GPU waits %llu\n",
                        (unsigned long long)defer_stats.renders, (unsigned long long)defer_stats.deferred,
                        (unsigned long long)defer_stats.refused, (unsigned long long)defer_stats.drained,
                        (unsigned long long)mt_waits.load());
        static const char* const names[SLOT_REGIONS] = { "pgraph", "ctl", "draw_cmd", "draw_state", "vs_program",
                                                         "draw_ext", "immediate", "scratch", "vstate", "texrec" };
        const uint64_t nb = std::max<uint64_t>(t.batches, 1);
        xlog::print(xlog::Level::info, "[nv2a_vk] slot sync: %llu calls, %llu copied, %llu KB per batch (%llu batches); "
                    "by region:\n", (unsigned long long)slot_sync.sync_calls,
                    (unsigned long long)slot_sync.sync_copies,
                    (unsigned long long)(slot_sync.synced_bytes / nb >> 10), (unsigned long long)t.batches);
        for (uint32_t r = 0; r < SLOT_REGIONS; ++r)
            xlog::print(xlog::Level::info, "[nv2a_vk]   %-10s %8llu KB per batch, %llu MB total\n", names[r],
                        (unsigned long long)(slot_sync.synced_region[r] / nb >> 10),
                        (unsigned long long)(slot_sync.synced_region[r] >> 20));
    }
    frame_fence = VK_NULL_HANDLE;
    if (cmd_pool)         vkDestroyCommandPool(device, cmd_pool, nullptr);
    if (pushbuf_pipeline) vkDestroyPipeline(device, pushbuf_pipeline, nullptr);
    if (surface_pipeline) vkDestroyPipeline(device, surface_pipeline, nullptr);
    if (surface_store_pipeline) vkDestroyPipeline(device, surface_store_pipeline, nullptr);
    if (surface_clear_pipeline) vkDestroyPipeline(device, surface_clear_pipeline, nullptr);
    if (draw_cull_pipeline) vkDestroyPipeline(device, draw_cull_pipeline, nullptr);
    if (draw_pipeline)    vkDestroyPipeline(device, draw_pipeline, nullptr);
    for (auto& m : msaa_uber)
        for (VkPipeline& p : m)
            if (p) { vkDestroyPipeline(device, p, nullptr); p = VK_NULL_HANDLE; }
    if (draw_vxf_pipeline) vkDestroyPipeline(device, draw_vxf_pipeline, nullptr);
    for (VkPipeline& p : draw_lean_pipeline)
        if (p) { vkDestroyPipeline(device, p, nullptr); p = VK_NULL_HANDLE; }
    if (vxf_pipeline)     vkDestroyPipeline(device, vxf_pipeline, nullptr);
    for (VkPipeline& p : vxf_class_pipeline)
        if (p) { vkDestroyPipeline(device, p, nullptr); p = VK_NULL_HANDLE; }
    if (vxf_buffer)       vkDestroyBuffer(device, vxf_buffer, nullptr);
    if (vxf_memory)       vkFreeMemory(device, vxf_memory, nullptr);
    if (texcache.decode_pipeline) vkDestroyPipeline(device, texcache.decode_pipeline, nullptr);
    texcache.decode_pipeline = VK_NULL_HANDLE;
    texcache.destroy(device);
    if (scanout_pipeline) vkDestroyPipeline(device, scanout_pipeline, nullptr);
    if (display_ptr)      vkUnmapMemory(device, display_memory);
    if (display_buffer)   vkDestroyBuffer(device, display_buffer, nullptr);
    if (display_memory)   vkFreeMemory(device, display_memory, nullptr);
    display_ptr = nullptr;
    display_buffer = VK_NULL_HANDLE;
    display_memory = VK_NULL_HANDLE;
    display_slot_bytes = 0;
    display_set = VK_NULL_HANDLE;   // (freed with the pool)
    display_latched = false;
    latch_open = false;
    for (uint32_t& h : display_held) h = 0;
    if (rt_framebuffer)   vkDestroyFramebuffer(device, rt_framebuffer, nullptr);
    if (rt_render_pass)   vkDestroyRenderPass(device, rt_render_pass, nullptr);
    if (rt_color_view)    vkDestroyImageView(device, rt_color_view, nullptr);
    if (rt_zeta_view)     vkDestroyImageView(device, rt_zeta_view, nullptr);
    if (rt_lock_view)     vkDestroyImageView(device, rt_lock_view, nullptr);
    if (rt_lock)          vkDestroyImage(device, rt_lock, nullptr);
    rt_blocks.release(rt_lock_mem);
    if (rt_zeta)          vkDestroyImage(device, rt_zeta, nullptr);
    rt_blocks.release(rt_zeta_mem);
    if (rt_color)         vkDestroyImage(device, rt_color, nullptr);
    rt_blocks.release(rt_color_mem);
    for (uint32_t e = 1; e < Nv2aSurfacePool::MAX_ENTRIES; ++e) {
        if (pool_rt[e].sampled) vkDestroyImageView(device, pool_rt[e].sampled, nullptr);
        for (int i = 0; i < 2; ++i) {
            if (pool_rt[e].view[i]) vkDestroyImageView(device, pool_rt[e].view[i], nullptr);
            if (pool_rt[e].img[i])  vkDestroyImage(device, pool_rt[e].img[i], nullptr);
            rt_blocks.release(pool_rt[e].mem[i]);
        }
    }
    for (auto& t : pool_rt) t = PoolTargets{};   // (sets: freed with their pool)
    rt_blocks.destroy();
    surf_pool = Nv2aSurfacePool{};
    if (rt_set_pool)      vkDestroyDescriptorPool(device, rt_set_pool, nullptr);
    if (rt_dsl)           vkDestroyDescriptorSetLayout(device, rt_dsl, nullptr);
    rt_set_pool = VK_NULL_HANDLE;
    rt_dsl = VK_NULL_HANDLE;
    if (layout)           vkDestroyPipelineLayout(device, layout, nullptr);
    if (stage_pool)       vkDestroyDescriptorPool(device, stage_pool, nullptr);
    if (stage_dsl)        vkDestroyDescriptorSetLayout(device, stage_dsl, nullptr);
    if (desc_pool)        vkDestroyDescriptorPool(device, desc_pool, nullptr);
    if (desc_pool2)       vkDestroyDescriptorPool(device, desc_pool2, nullptr);
    desc_pool2 = VK_NULL_HANDLE;
    if (dsl)              vkDestroyDescriptorSetLayout(device, dsl, nullptr);
    if (state_ptr)        vkUnmapMemory(device, state_memory);
    state_ptr = nullptr;
    state_base = nullptr;
    if (state_buffer)     vkDestroyBuffer(device, state_buffer, nullptr);
    if (state_memory)     vkFreeMemory(device, state_memory, nullptr);
    if (state_base2)      vkUnmapMemory(device, state_memory2);
    if (state_buffer2)    vkDestroyBuffer(device, state_buffer2, nullptr);
    if (state_memory2)    vkFreeMemory(device, state_memory2, nullptr);
    state_base2 = nullptr; state_buffer2 = VK_NULL_HANDLE; state_memory2 = VK_NULL_HANDLE;
    zq_ring = nullptr;
    for (ArenaData& a : arena_data) arena_free(a);
    for (ArenaData& a : arena_retired) arena_free(a);
    arena_retired.clear();
    arena_free(arena_dummy);
    arena_free(const_tables);
    device = VK_NULL_HANDLE;
}

// ---------------------------------------------------------------------------
// Per-frame
// ---------------------------------------------------------------------------

void Nv2aVkRenderer::set_display(uint32_t start, uint32_t width, uint32_t height,
                                 uint32_t pitch, DisplayFormat format, uint32_t line_shift, bool blank) {
    if (!state_ptr) return;
    display_line_shift = line_shift;
    display_blank = blank;
    PfifoControlBlock* c = ctl();
    ctl_update(c->pcrtc_start, ram_bytes ? (start & (ram_bytes - 1)) : start);
    ctl_update(c->display_width, width);
    ctl_update(c->display_height, height);
    ctl_update(c->display_pitch, pitch);
    ctl_update(c->display_bpp, format == DisplayFormat::X8R8G8B8 ? 4u : 2u);
    ctl_update(c->display_format, uint32_t(format));
}

// A control block field set to `v`: written to every slot (ctl_written, which
// waits for the GPU to go idle) only when it changes.  Every slot holds the
// same value (each change goes to all of them), so an unchanged one needs
// nothing: the display state latched each frame mostly stays the same, and a
// wait for an idle GPU at every latch held the emulation thread (and the
// pipelining of the guest's GPU work) up once per host frame.
void Nv2aVkRenderer::ctl_update(uint32_t& field, uint32_t v) {
    if (field == v) return;
    field = v;
    ctl_written(&field, sizeof field);
}

void Nv2aVkRenderer::set_gamma(const uint8_t* palette, bool enabled) {
    if (!state_ptr) return;
    PfifoControlBlock* c = ctl();
    ctl_update(c->gamma_enable, enabled ? 1u : 0u);
    if (!enabled) return;
    uint32_t g[256];
    for (int i = 0; i < 256; ++i)
        g[i] = (uint32_t(palette[i * 3]) << 16) | (uint32_t(palette[i * 3 + 1]) << 8) | uint32_t(palette[i * 3 + 2]);
    if (std::memcmp(c->gamma, g, sizeof g) == 0) return;   // (as ctl_update)
    std::memcpy(c->gamma, g, sizeof g);
    ctl_written(c->gamma, sizeof c->gamma);
}

void Nv2aVkRenderer::set_overlay(const Overlay& o) {
    if (!state_ptr) return;
    uint32_t v[std::size(PfifoControlBlock{}.overlay)];
    const uint32_t mask = ram_bytes ? ram_bytes - 1 : 0xFFFFFFFFu;
    v[0] = (o.enabled ? 1u : 0u) | (o.color_key ? 2u : 0u) | (o.yuy2 ? 4u : 0u);
    v[1] = o.address & mask;
    v[2] = o.pitch;
    v[3] = o.in_width | (o.in_height << 16);
    v[4] = o.point_in;
    v[5] = o.out_x | (o.out_y << 16);
    v[6] = o.out_width | (o.out_height << 16);
    v[7] = o.ds_dx;
    v[8] = o.dt_dy;
    v[9] = o.key & 0xFFFFFFu;
    v[10] = o.limit & mask;
    v[11] = 0;
    uint32_t* c = ctl()->overlay;
    if (std::memcmp(c, v, sizeof v) == 0) return;   // (as ctl_update)
    std::memcpy(c, v, sizeof v);
    ctl_written(c, sizeof v);
}

// Copy mode: the pages written since the last sync (Executor::ram_copy_changed),
// or all of RAM without an executor's watch.
void Nv2aVkRenderer::sync_ram_to_gpu() {
    if (!ram_mirror || !guest_ram) return;
    const auto& w = texcache.ram_watch;
    if (mirror_ref.size() != ram_bytes) mirror_ref.assign(ram_bytes, 0);
    if (!w.copy_changed) {
        memcpy(mirror_ref.data(), guest_ram, ram_bytes);   // (once: both the same bytes)
        memcpy(ram_mirror, mirror_ref.data(), ram_bytes);
        return;
    }
    const bool all = mirror_gen.size() != ram_bytes >> 12;
    if (all) mirror_gen.assign(ram_bytes >> 12, 0);
    w.copy_changed(w.user, mirror_gen.data(), uint32_t(mirror_gen.size()), all, [](void* u, uint32_t first, uint32_t count) {
        auto* r = static_cast<Nv2aVkRenderer*>(u);
        const size_t at = size_t(first) << 12, n = size_t(count) << 12;
        memcpy(r->mirror_ref.data() + at, r->guest_ram + at, n);   // (once: both the same bytes)
        memcpy(r->ram_mirror + at, r->mirror_ref.data() + at, n);
        r->mirror_pages_copied += count;
    }, this);
}

// The vertex pre-transform pass: each stream vertex of the range's draws
// transformed once into a record, which the draws' vertex shader reads.
// The pre-transform pipeline specialised to draw slot `draw`'s vertex
// program, if built (null: the interpreter's); queues its build at first
// use.  The program: its version's words from its start to its final slot.
VkPipeline Nv2aVkRenderer::vxf_variant_for(const uint8_t* base, uint32_t draw, uint32_t vertices) {
    if (!fs_on || fs_sync || fs_workers.empty()) return VK_NULL_HANDLE;
    const auto* ext = reinterpret_cast<const uint32_t*>(base + GpuBufferLayout::DRAW_EXT_OFFSET) +
                      size_t(draw) * GpuBufferLayout::DRAW_EXT_DWORDS;
    const uint32_t start = std::min(ext[nv2a_rec::EXT_PROGRAM_START], 135u), version = ext[nv2a_rec::EXT_VPROG];
    const uint64_t memo = uint64_t(version) << 8 | start;
    VxfVariant* v = vxf_memo;
    if (memo != vxf_memo_key) {
        // (nv2a_common.glsl vprog_base(): VPROG_DW = VS_PROGRAM_DW + 0x800, 136 slots of 4 words each)
        const auto* w = reinterpret_cast<const uint32_t*>(base + GpuBufferLayout::VS_PROGRAM_OFFSET) + 0x800u +
                        size_t(version) * 136u * 4u;
        uint64_t h = 1469598103934665603ull;
        uint32_t len = 0;
        for (uint32_t slot = start; slot < 136u; ++slot) {
            for (uint32_t j = 1; j < 4u; ++j) h = (h ^ w[slot * 4u + j]) * 1099511628211ull;
            ++len;
            if (NV_GET(w[slot * 4u + 3u], NV_VSH_W3_FINAL) != 0u) break;
        }
        auto it = vxf_variants.find(h);
        if (it == vxf_variants.end()) {
            if (vxf_variants.size() >= VXF_VARIANT_MAX) { ++xf_stats.interp_draws; ++xf_stats.cap_draws; return VK_NULL_HANDLE; }
            it = vxf_variants.emplace(h, std::make_unique<VxfVariant>()).first;
            VxfVariant& n = *it->second;
            n.state.store(0, std::memory_order_relaxed);
            // Specialisation: XF_PROGRAM, XF_FIXED (nv2a_xform.glsl), XF_SPEC_LEN, then slot k's words at ids 200 / 400 / 600 + k.
            std::vector<uint32_t> d = { VK_TRUE, VK_FALSE, len };
            std::vector<VkSpecializationMapEntry> e = { { 3, 0, 4 }, { 4, 4, 4 }, { 21, 8, 4 } };
            for (uint32_t k = 0; k < len; ++k)
                for (uint32_t j = 1; j < 4u; ++j) {
                    e.push_back({ j * 200u + k, uint32_t(d.size() * 4u), 4 });
                    d.push_back(w[(start + k) * 4u + j]);
                }
            const uint32_t* spv = len <= 8u ? spv_nv2a_vxf_comp_s8 : len <= 16u ? spv_nv2a_vxf_comp_s16
                                : len <= 32u ? spv_nv2a_vxf_comp_s32 : len <= 64u ? spv_nv2a_vxf_comp_s64 : spv_nv2a_vxf_comp_s136;
            const size_t words = len <= 8u ? spv_nv2a_vxf_comp_s8_size : len <= 16u ? spv_nv2a_vxf_comp_s16_size
                               : len <= 32u ? spv_nv2a_vxf_comp_s32_size : len <= 64u ? spv_nv2a_vxf_comp_s64_size
                               : spv_nv2a_vxf_comp_s136_size;
            {
                std::lock_guard<std::mutex> lk(fs_mu);
                if (fs_queue.empty() && !fs_building) fs_busy_since = std::chrono::steady_clock::now();
                fs_queue.push_back({[this, spv, words, d = std::move(d), e = std::move(e)] {
                                        const VkSpecializationInfo spec = { uint32_t(e.size()), e.data(), d.size() * 4u, d.data() };
                                        return create_compute_pipeline(spv, words, &spec);
                                    }, &n.pipe, &n.state, &n.waiting, true});
            }
            fs_cv.notify_one();
        }
        v = it->second.get();
        vxf_memo_key = memo;
        vxf_memo = v;
    }
    if (v->state.load(std::memory_order_acquire) == 1) { ++xf_stats.variant_draws; return v->pipe.load(std::memory_order_relaxed); }
    if (v->state.load(std::memory_order_relaxed) == 0) { v->waiting.fetch_add(vertices, std::memory_order_relaxed); ++xf_stats.building_draws; }
    ++xf_stats.interp_draws;
    return VK_NULL_HANDLE;
}

bool Nv2aVkRenderer::record_vxf(VkCommandBuffer cmd, const DrawRange& range) {
    if (!vxf_records) return false;
    // (The NV2A_VXF draw pipelines: the lean one, or the full one's build
    // going on or done.)
    if (!draw_lean_pipeline[1] && draw_full_state[1].load(std::memory_order_acquire) == 2) return false;
    const auto* base = read_state();
    const auto* cmds = reinterpret_cast<const GpuDrawCommand*>(base + GpuBufferLayout::DRAW_CMD_OFFSET);
    const auto* snaps = reinterpret_cast<const uint32_t*>(base + GpuBufferLayout::DRAW_STATE_OFFSET);   // (the draws' records)
    const uint32_t end = range.first + range.count;
    // A long draw is drawn in several parts: its stream vertices are
    // transformed in its first part only, and the later parts read the same
    // records (the records stay in place for the whole batch).
    // (This slot's record numbers start at its header region's end.)
    const uint64_t rec0 = uint64_t(state_slot + 1) * VXF_HEADER_DWORDS, rec_end = uint64_t(VXF_HEADERS) * VXF_HEADER_DWORDS + uint64_t(vxf_records) * VXF_RECORD_DWORDS;
    const uint32_t vxf_limit = uint32_t((rec_end - rec0) / VXF_RECORD_DWORDS);
    if (range.first == 0 && range.head == 0) {
        const uint64_t from_dw = std::max<uint64_t>(vxf_keep ? vxf_next : 0, uint64_t(VXF_HEADERS) * VXF_HEADER_DWORDS);
        vxf_used = uint32_t((from_dw - rec0 + VXF_RECORD_DWORDS - 1) / VXF_RECORD_DWORDS);
        vxf_wg_used = 0;
        vxf_open_ok = false;
    }
    const bool continued = range.head != 0;
    if (continued && !vxf_open_ok) return false;
    const uint32_t from = range.first + (continued ? 1u : 0u);
    if (from >= end) return true;   // only the continued draw: its records are ready
    // Each draw's records: one per stream vertex; or, for an indexed draw
    // whose index range is at least an eighth smaller than its index count,
    // one per vertex of that range (nv2a_vxf.glsl: VXF_BY_INDEX).  Not with
    // outputs carried over from earlier vertices: those go by the stream
    // position.
    const auto* state = reinterpret_cast<const uint32_t*>(base);
    const uint32_t* carry = state + GpuBufferLayout::DRAW_CMD_OFFSET / 4 + GpuBufferLayout::MAX_DRAWS * 4;
    vxf_draws.resize(end - from);
    uint64_t total = 0;
    for (uint32_t i = from; i < end; ++i) {
        VxfDraw& d = vxf_draws[i - from];
        d = {};
        if (!cmds[i].instance_count) continue;
        const uint32_t draw = cmds[i].first_instance;
        const uint32_t* ds = snaps + size_t(draw) * nv2a_rec::DRAW_STATE_DWORDS;
        d.count = ds[nv2a_rec::DS_STREAM_COUNT];
        xf_stats.stream_vertices += d.count;
        uint32_t lo, hi;
        if (ds[nv2a_rec::DS_DRAW_KIND] == 1u && (carry[draw] >> 16) == 0u &&
            Nv2aVertexArena::vertex_range(state, ds, lo, hi) &&
            uint64_t(hi - lo + 1u) * 8u <= uint64_t(d.count) * 7u)
            d = { hi - lo + 1u, lo, true, 0u };
        xf_stats.vertices += d.count;
        total += d.count;
    }
    if (vxf_used + total > vxf_limit) { vxf_open_ok = false; return false; }
    // Each draw's pass pipeline: its transform class's, or the one with
    // both parts (a lit vertex program; every draw without the split),
    // which is waited for while it builds.
    vxf_draw_pipes.resize(end - from);
    vxf_memo_key = ~uint64_t(0);   // (the program versions are this batch's)
    bool need_full = false;
    for (uint32_t i = from; i < end; ++i) {
        VkPipeline q = VK_NULL_HANDLE;
        if (cmds[i].instance_count) {
            const uint32_t cls = opt_xf_split ? nv2a_xf_class(reinterpret_cast<const uint32_t*>(base),
                                                               cmds[i].first_instance) : 3u;
            ++xf_stats.class_draws[cls - 1u];
            xf_stats.class_vertices[cls - 1u] += vxf_draws[i - from].count;
            if (cls != 3u) q = vxf_class_pipeline[cls - 1u];
            else need_full = true;
            if (cls == 1u) {
                if (VkPipeline p = vxf_variant_for(base, cmds[i].first_instance, vxf_draws[i - from].count)) q = p;
            }
        }
        vxf_draw_pipes[i - from] = q;
    }
    if (need_full) {
        int st = vxf_full_state.load(std::memory_order_acquire);
        if (st == 0) {
            const auto t0 = std::chrono::steady_clock::now();
            do {
                vxf_full_state.wait(0, std::memory_order_acquire);
                st = vxf_full_state.load(std::memory_order_acquire);
            } while (st == 0);
            ++xf_stats.waits;
            xf_stats.wait_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        }
        if (st != 1) { vxf_open_ok = false; return false; }   // (its build failed: the full vertex shader draws)
    }
    // One dispatch per draw (its stream vertices, or its index range's),
    // records in draw order; invocation 0 writes the draw's header.  None
    // reads another's records or header, so they go by pipeline: one bind
    // per pipeline the draws use.
    auto pipe = [&](uint32_t k) { return vxf_draw_pipes[k] ? vxf_draw_pipes[k] : vxf_pipeline; };
    uint32_t first = vxf_used;
    vxf_order.clear();
    for (uint32_t i = from; i < end; ++i) {
        if (!cmds[i].instance_count) continue;
        VxfDraw& d = vxf_draws[i - from];
        constexpr uint32_t BY_INDEX = 0x80000000u;   // (nv2a_vxf.glsl VXF_BY_INDEX)
        d.header = d.by_index ? (first - d.index_base) | BY_INDEX : first;
        first += d.count;
        if (!vxf_order.empty() && pipe(vxf_order.back()) != pipe(i - from)) ++xf_stats.binds_in_order;
        vxf_order.push_back(i - from);
    }
    std::stable_sort(vxf_order.begin(), vxf_order.end(),
                     [&](uint32_t a, uint32_t b) { return std::less<VkPipeline>{}(pipe(a), pipe(b)); });
    // One dispatch per pipeline: its draws' workgroups through the slot's
    // table (nv2a_vxf_table.hpp).  A draw the table has no room for gets a
    // dispatch of its own.  In a group (cmd_vxf) they wait for its end
    // (record_vxf_pending()), where they go by pipeline.
    uint32_t* table = vxf_table_of(state_slot);
    VkPipeline q = VK_NULL_HANDLE;
    auto dispatch = [&](const PushConstants& vpc, uint32_t groups) {
        ++xf_stats.dispatches;
        if (cmd == cmd_vxf) {
            vxf_pending.push_back({ q, desc_set, pool_rt[surf_cur].set, { vpc.a, vpc.b, vpc.c, vpc.d }, groups });
            return;
        }
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof vpc, &vpc);
        vkCmdDispatch(cmd, groups, 1, 1);
    };
    for (size_t j = 0; j < vxf_order.size();) {
        q = pipe(vxf_order[j]);
        if (cmd != cmd_vxf) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, q);
            ++xf_stats.binds;
        }
        const uint32_t wg0 = vxf_wg_used;
        for (; j < vxf_order.size() && pipe(vxf_order[j]) == q; ++j) {
            const uint32_t k = vxf_order[j], draw = cmds[from + k].first_instance;
            const VxfDraw& d = vxf_draws[k];
            if (!nv2a_vxf::table_add(table, vxf_wg_used, draw, d.header, d.count, d.index_base))
                dispatch({ draw, d.header, d.count, d.index_base }, nv2a_vxf::vxf_workgroups(d.count));
        }
        if (vxf_wg_used != wg0) dispatch({ nv2a_vxf::VXF_MERGED, wg0, 0, 0 }, vxf_wg_used - wg0);
    }
    if (!vxf_order.empty()) ++xf_stats.binds_in_order;   // (the first)
    vxf_used = first;
    vxf_next = rec0 + uint64_t(vxf_used) * VXF_RECORD_DWORDS;
    vxf_open_ok = true;
    // (A group's blocks, see cmd_pre: none reads another's records; one barrier after the last.)
    if (cmd != cmd_vxf) barrier_all(cmd);
    return true;
}

// A group's pre-transform dispatches, ahead of the submission's other
// passes, by pipeline (each with its batch's bindings): none reads
// another's records or header (one barrier after them all).
void Nv2aVkRenderer::record_vxf_pending(VkCommandBuffer cmd) {
    std::stable_sort(vxf_pending.begin(), vxf_pending.end(),
                     [](const VxfDispatch& a, const VxfDispatch& b) { return std::less<VkPipeline>{}(a.pipe, b.pipe); });
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE, surface_set = VK_NULL_HANDLE;
    for (const VxfDispatch& d : vxf_pending) {
        if (d.pipe != pipe) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe = d.pipe);
            ++xf_stats.binds;
        }
        if (d.set != set) {
            set = d.set;
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        }
        if (d.surface_set != surface_set) {
            surface_set = d.surface_set;
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 2, 1, &surface_set, 0, nullptr);
        }
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof d.pc, d.pc);
        vkCmdDispatch(cmd, d.groups, 1, 1);
    }
    vxf_pending.clear();
}

void Nv2aVkRenderer::surface_key(const PfifoControlBlock* c, uint32_t key[Nv2aSurfacePool::KEY_DW], uint32_t lo[2],
                                 uint32_t hi[2]) const {
    // The load's extent: from offset 0 to the clip rectangle's end; its
    // RAM (Nv2aSurfacePool::surface_end()).
    const uint32_t* bs = c->batch_surface;
    const uint32_t* bz = c->batch_zeta;
    const uint32_t x1 = bs[3] + bs[5], y1 = bs[4] + bs[6];
    const uint32_t bpp = nv2a_color_bpp(bs[2]);
    const uint32_t k[Nv2aSurfacePool::KEY_DW] = { bs[0], bs[1], bs[2], 0, 0, x1, y1, bz[0], bz[1], bz[2], bz[3] };
    std::memcpy(key, k, sizeof k);
    lo[0] = hi[0] = bs[0];
    lo[1] = hi[1] = bz[0];
    if (x1 && y1) {
        hi[0] = Nv2aSurfacePool::surface_end(bs[0], bs[1], bs[2], x1, y1, bpp);
        if (bz[3]) hi[1] = Nv2aSurfacePool::surface_end(bz[0], bz[1], bs[2], x1, y1, nv2a_zeta_bpp(bz[2]));
    }
    if (bz[3]) return;
    uint32_t z[Nv2aSurfacePool::KEY_DW];
    std::memcpy(z, key, sizeof z);
    z[10] = 1;
    const int i = surf_pool.find(z);
    // (Not with the zeta on the colour's RAM: the colour store changes both.)
    // (Its colour held: the batch reads no zeta, which stays as it is.)
    if (i < 0 || !surf_pool.e[i].part[0] || !surf_pool.holds(i, z) || !pool_pages_unchanged(surf_pool.e[i], 0) ||
        (surf_pool.e[i].lo[1] < hi[0] && lo[0] < surf_pool.e[i].hi[1]))
        return;
    std::memcpy(key, z, sizeof z);
    lo[1] = surf_pool.e[i].lo[1];
    hi[1] = surf_pool.e[i].hi[1];
}

// Whether the RAM write [a, a + size) is one of batch c's clears (the
// parser's clear(): a colour or zeta clear's rows, a swizzled surface's
// whole RAM).  The clear is drawn into the batch's target, whose store
// writes that RAM: for the batch's own entry it counts as the store.
static bool batch_clear_write(const PfifoControlBlock* c, uint32_t a, uint32_t size) {
    const uint32_t n = std::min(c->clear[0], PfifoControlBlock::CLEAR_SLOTS);
    for (uint32_t k = 0; k < n; ++k) {
        // (Slot: 4 offset, 5 pitch, 6 format, 7-10 x0 y0 x1 y1, 12 flags, 13 zeta offset, 14 zeta pitch | kind << 16.)
        const uint32_t* s = k == 0 ? c->clear : c->clear_list[k - 1];
        const bool swz = Nv2aSurfacePool::swizzled(s[6]);
        const auto rows = [&](uint32_t base, uint32_t pitch, uint32_t bpp) {
            return a == base + (swz ? 0u : s[8] * pitch) && (swz || size == (s[10] - s[8] - 1u) * pitch + s[9] * bpp);
        };
        if (NV_GET(s[12], NV097_CLEAR_SURFACE_COLOR) && rows(s[4], s[5], nv2a_color_bpp(s[6]))) return true;
        if (NV_GET(s[12], NV097_CLEAR_SURFACE_ZETA) && rows(s[13], s[14] & 0xFFFFu, nv2a_zeta_bpp(s[14] >> 16))) return true;
    }
    return false;
}

void Nv2aVkRenderer::surface_resident_writes(const PfifoControlBlock* c, uint32_t from, bool own_stores) {
    const uint32_t n = c->dirty_count;
    from = std::min(from, n);
    if (!surf_pool.any_valid()) return;
    if (n > PfifoControlBlock::MAX_DIRTY) { surf_pool.invalidate_all(); return; }
    // (The batch's own surface stores: the list's last entries; they and
    // its clears keep the entry of the batch's own key, the one it draws
    // into.)
    const uint32_t own = own_stores && c->dispatch[0] && c->dispatch[1] ? std::min(n - from, c->batch_zeta[3] ? 2u : 1u) : 0u;
    uint32_t key[Nv2aSurfacePool::KEY_DW], lo[2], hi[2];
    surface_key(c, key, lo, hi);
    for (uint32_t i = from; i < n; ++i) {
        const uint64_t a = c->dirty[i * 2], b = a + c->dirty[i * 2 + 1];
        const bool mine = own && (i >= n - own || batch_clear_write(c, c->dirty[i * 2], c->dirty[i * 2 + 1]));
        surf_pool.written(a, b, mine ? key : nullptr);
    }
}

// Whether the batch's store may write its colour surface, so that a CPU
// store there must wait for it (watch_sources).  Not when no draw writes
// colour (SET_COLOR_MASK 0 in every draw's snapshot, dword 19) and no
// clear does, on a format whose store writes only the pixels draws marked
// (surface.comp.glsl color_store_value: all but A8R8G8B8, which compares
// with the RAM instead): the store then writes nothing.  (A depth-only
// pass with its colour offset at 0 otherwise watches low RAM, the
// kernel's data, for every batch.)
bool Nv2aVkRenderer::batch_may_write_color(const PfifoControlBlock* c, const uint32_t* state, uint32_t draws,
                                           uint32_t cf) {
    using namespace nv2a_rec;
    constexpr uint32_t DRAW_STATE_DW = GpuBufferLayout::DRAW_STATE_OFFSET / 4;
    if (cf == 8u) return true;
    const uint32_t clears = std::min(c->clear[0], PfifoControlBlock::CLEAR_SLOTS);
    for (uint32_t n = 0; n < clears; ++n)
        if ((n == 0 ? c->clear : c->clear_list[n - 1])[12] & 0xF0u) return true;
    for (uint32_t d = 0; d < std::min(draws, Nv2aTexCache::MAX_DRAWS); ++d)
        if (state[DRAW_STATE_DW + d * DRAW_STATE_DWORDS + DS_COLOR_MASK] & 0x01010101u) return true;
    return false;
}

// Whether batch c's store writes nothing to its colour surface and nothing
// of the batch reads that surface's pixels: no draw or clear writes colour
// (batch_may_write_color), so no pixel is marked drawn, and no draw reads the
// target (the blender reads it only for a colour write, nv2a_draw.frag.glsl).
// Then the target's colour only has to be unmarked, as a load or a store's
// read-back leaves it (scale 1), not equal to RAM.  Not with the zeta on the
// colour's RAM, whose store changes both.
bool Nv2aVkRenderer::batch_color_untouched(const PfifoControlBlock* c, const uint32_t* state, uint32_t draws) const {
    const uint32_t* bs = c->batch_surface;
    const uint32_t cf = bs[2] & 0xFu;
    if (!bs[5] || !bs[6] || !bs[1] || cf < 1u || cf > 0xAu || batch_may_write_color(c, state, draws, cf)) return false;
    if (!c->batch_zeta[3]) return true;
    uint32_t key[Nv2aSurfacePool::KEY_DW], lo[2], hi[2];
    surface_key(c, key, lo, hi);
    return !(lo[1] < hi[0] && lo[0] < hi[1]);
}

bool Nv2aVkRenderer::pool_pages_unchanged(const Nv2aSurfacePool::Entry& x, int part) const {
    const auto& w = texcache.ram_watch;
    size_t g = 0;
    for (int s = 0; s < 2; ++s)
        for (uint32_t p = x.lo[s] & ~0xFFFu; p < x.hi[s]; p += 0x1000u, ++g)
            if ((part < 0 || part == s) && (g >= x.gens.size() || w.gen(w.user, p) != x.gens[g])) return false;
    return true;
}

// (nv2a_surface_word.glsl surface_color_exact)
bool Nv2aVkRenderer::surface_color_exact(uint32_t fmt) {
    return fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5 || fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8 ||
           fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_B8 || fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_G8B8;
}

VkDescriptorSet Nv2aVkRenderer::surface_source(void* user, uint32_t lo, uint32_t hi, uint32_t* j) {
    const auto& r = *static_cast<const Nv2aVkRenderer*>(user);
    int s = 0;
    const int i = r.surf_pool.part_holding(lo, hi, &s);
    if (i < 0) return VK_NULL_HANDLE;
    const auto& x = r.surf_pool.e[i];
    // (Key: colour offset, pitch, format, clip x, y, w, h; zeta offset, pitch, kind, enable.)
    const uint32_t fmt = NV_GET(x.key[2], NV097_SET_SURFACE_FORMAT_COLOR), pitch = x.key[s == 0 ? 1 : 8];
    // (Read pitch-linear: not a swizzled entry.)
    if (!(s == 1 || surface_color_exact(fmt)) || ((x.lo[s] | pitch) & 3u) || Nv2aSurfacePool::swizzled(x.key[2]) ||
        !r.pool_pages_unchanged(x, s))
        return VK_NULL_HANDLE;
    j[12] = uint32_t(i); j[13] = x.lo[s]; j[14] = x.hi[s] - x.lo[s]; j[15] = pitch;
    j[16] = s == 0 ? fmt : 0x10u | (x.key[9] == 1u ? 2u : 4u);
    j[17] = x.key[3] + x.key[5]; j[18] = x.key[4] + x.key[6];
    return r.pool_rt[i].set;
}

uint32_t Nv2aVkRenderer::surface_image(void* user, uint32_t fmt, uint32_t offset, uint32_t pitch, uint32_t rect) {
    auto& r = *static_cast<Nv2aVkRenderer*>(user);
    // A swizzled texture on a swizzled surface of the same log2 sizes: both
    // interleave the low bits of x and y, then the longer axis's rest
    // (nv_swizzle_offset(), surface.comp.glsl pixel_address()), so texel
    // (u, v) is the target's pixel (u, v).  Not a bordered texture, whose
    // texels sit elsewhere.
    const uint32_t cf = NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_COLOR);
    const bool swz = cf == NV097_SET_TEXTURE_FORMAT_COLOR_SZ_A8R8G8B8;
    const uint32_t lu = NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_U), lv = NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_V);
    const uint32_t w = swz ? 1u << std::min(lu, 12u) : NV_GET(rect, NV097_SET_TEXTURE_IMAGE_RECT_WIDTH);
    const uint32_t h = swz ? 1u << std::min(lv, 12u) : NV_GET(rect, NV097_SET_TEXTURE_IMAGE_RECT_HEIGHT);
    if ((cf != NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_A8R8G8B8 && !(swz && NV_TEST(fmt, NV097_SET_TEXTURE_FORMAT_BORDER_SOURCE))) ||
        NV_TEST(fmt, NV097_SET_TEXTURE_FORMAT_CUBEMAP_ENABLE) || NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_DIMENSIONALITY) != 2u ||
        NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_MIPMAP_LEVELS) > 1u || r.render_scale > 1)
        return Nv2aTexCache::NONE;
    // (A size not a power of two: the draw shader reads the image by texelFetch()
    // within the texture's size only, sample_host_level(); a larger image serves.)
    const bool npot = (w & (w - 1u)) || (h & (h - 1u));
    for (uint32_t i = 1; i < r.surf_pool.count; ++i) {
        const auto& x = r.surf_pool.e[i];
        // (Key: colour offset, pitch, format, clip x, y, w, h; the load's extent from 0 to the clip's end.)
        if (!x.part[0] || x.lo[0] != offset || Nv2aSurfacePool::swizzled(x.key[2]) != swz ||
            (swz ? NV_GET(x.key[2], NV097_SET_SURFACE_FORMAT_WIDTH) != lu || NV_GET(x.key[2], NV097_SET_SURFACE_FORMAT_HEIGHT) != lv
                 : x.key[1] != pitch) ||
            (!npot && (x.width != w || x.height != h)) || int(i) == r.surf_target ||
            NV_GET(x.key[2], NV097_SET_SURFACE_FORMAT_COLOR) != NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8 ||
            NV_GET(x.key[2], NV097_SET_SURFACE_FORMAT_ANTI_ALIASING) != 0u || x.key[3] + x.key[5] < w ||
            x.key[4] + x.key[6] < h || !r.pool_rt[i].sampled || !r.pool_pages_unchanged(x, 0))
            continue;
        r.surf_sampled |= uint64_t(1) << i;   // (no load into it in this batch: surface_resident())
        return Nv2aTexCache::POOL_SLOT + i;
    }
    return Nv2aTexCache::NONE;
}

bool Nv2aVkRenderer::surface_resident(const PfifoControlBlock* c) {
    // (XERMU_CLIP_SCISSOR=0: draws may change the targets outside the clip
    // rectangle, where the store writes nothing back.)
    static const bool on = [] { const char* s = getenv("XERMU_CLIP_SCISSOR"); return !(s && s[0] == '0'); }();
    uint32_t key[Nv2aSurfacePool::KEY_DW], lo[2], hi[2];
    surface_key(c, key, lo, hi);
    const uint32_t x1 = c->batch_surface[3] + c->batch_surface[5], y1 = c->batch_surface[4] + c->batch_surface[6];
    const auto& w = texcache.ram_watch;
    const bool usable = on && render_scale <= 1 && texcache.use_watch && w.watched && w.gen && c->dispatch[0] && c->dispatch[1] &&
                        hi[0] <= ram_bytes && hi[1] <= ram_bytes && x1 <= rt_width && y1 <= rt_height;
    int i = surf_pool.find(key);
    load_skip = 0;
    color_stale = false;
    if (!usable) {
        // The full-size target; no entry keeps this key.
        if (i >= 0) surf_pool.e[i].set_valid(false);
        surf_pool.e[0].set_valid(false);
        surf_cur = 0;
        ++surf_pool.loaded;
        return false;
    }
    // (The surface's entry too small for this extent: given up.)
    if (i >= 0 && (surf_pool.e[i].width < x1 || surf_pool.e[i].height < y1)) { surf_pool.drop(i); i = -1; }
    // The parts the batch needs that its entry does not hold (the zeta
    // only when its draws use it): the load reads only those.
    const bool kept = i >= 0 && surf_pool.holds(i, key);
    bool need[2];
    // (An untouched colour: a kept entry's target is unmarked, whatever RAM
    // holds, once its last store ran, see color_stale.)
    for (int s = 0; s < 2; ++s)
        need[s] = (s == 0 ? !(kept && color_untouched) : c->batch_zeta[3] != 0u) &&
                  !(kept && surf_pool.e[i].part[s] && pool_pages_unchanged(surf_pool.e[i], s));
    color_stale = kept && color_untouched && !(surf_pool.e[i].part[0] && pool_pages_unchanged(surf_pool.e[i], 0));
    const bool resident = kept && !need[0] && !need[1];
    load_skip = kept ? (need[0] ? 0u : 1u) | (need[1] ? 0u : 2u) : 0u;
    // (A zeta neither loaded nor held stays as it was: a batch without one
    // on an entry with one, surface_key().)
    const bool zeta = !kept || c->batch_zeta[3] || surf_pool.e[i].part[1];
    if (resident) {
        ++surf_pool.skipped;
        if (i > 0) ++surf_pool.pool_hits;
        // (A larger extent the entry holds stays.)
        for (int s = 0; s < 2; ++s) { lo[s] = surf_pool.e[i].lo[s]; hi[s] = surf_pool.e[i].hi[s]; }
    } else {
        ++surf_pool.loaded;
        if (i < 0) {
            i = surf_pool.victim(x1, y1, surf_sampled);
            if (i < 0) i = make_pool_entry(x1, y1) ? surf_pool.added(x1, y1) : 0;
        }
        surf_pool.assign(i, key);
    }
    surf_cur = uint32_t(i);
    surf_pool.touch(i);
    // From here: what this batch's load (or the resident target) holds,
    // while a store to their RAM bumps its pages' generations: every page
    // watched now (the batch's surfaces are, watch_sources), else none.
    auto& x = surf_pool.e[i];
    x.set_valid(true);
    x.part[1] = zeta;
    x.gens.clear();
    for (int s = 0; s < 2; ++s) {
        x.lo[s] = lo[s];
        x.hi[s] = hi[s];
        for (uint32_t p = lo[s] & ~0xFFFu; p < hi[s]; p += 0x1000u) {
            if (!w.watched(w.user, p)) {
                // (An untouched colour, not watched: the zeta stays held.)
                if (s > 0 || !color_untouched) { x.set_valid(false); return resident; }
                x.part[0] = false;
            }
            x.gens.push_back(w.gen(w.user, p));
        }
    }
    if (color_stale) x.part[0] = false;
    return resident;
}

// One pusher iteration, all GPU-driven: parse until the end of a batch,
// then load the batch's surface, draw, store the surface.  When the parser
// found nothing to draw it zeroes the dispatch and draw counts.
void Nv2aVkRenderer::record_iteration(VkCommandBuffer cmd, uint32_t iteration, bool parse, bool raster_passes,
                                      const DrawRange* range, bool surface_load, bool surface_store) {
    // (The current state slot's copy of the state buffer.)
    const VkBuffer sbuf = slot_buffer(state_slot);
    const VkDeviceSize slot_off = slot_offset();
    const VkDeviceSize ctl_off = slot_off + GpuBufferLayout::CTL_OFFSET;
    PushConstants pc = { frame_id, 0, 0, 0 };
    using P = Nv2aVkProfiler;
    if (raster_passes && !range) {   // (the GPU's counts: its batches unknown here; the full-size target)
        surf_pool.invalidate_all();
        surf_cur = 0;
    }
    if (surf_fresh) {   // (new pool targets: GENERAL for their whole life)
        VkImageMemoryBarrier ib[2 * Nv2aSurfacePool::MAX_ENTRIES] = {};
        uint32_t n = 0;
        for (uint32_t e = 0; e < Nv2aSurfacePool::MAX_ENTRIES; ++e)
            if (surf_fresh >> e & 1u)
                for (VkImage img : pool_rt[e].img) {
                    ib[n].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                    ib[n].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                    ib[n].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                    ib[n].newLayout = VK_IMAGE_LAYOUT_GENERAL;
                    ib[n].srcQueueFamilyIndex = ib[n].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    ib[n].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                    ib[n++].image = img;
                }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, n, ib);
        surf_fresh = 0;
    }

    profiler.mark(cmd, iteration, 0);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &desc_set, 0, nullptr);
    bind_surface_set(cmd);
    if (parse) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pushbuf_pipeline);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof pc, &pc);
        vkCmdDispatch(cmd, 1, 1, 1);   // one workgroup: invocation 0 walks the push buffer
        barrier_all(cmd);
    }
    profiler.mark(cmd, iteration, P::PARSE + 1);

    if (!raster || !raster_passes) {
        // Parser only (see `raster`).  The profiler's queries are still
        // written: the remaining phases time as zero.
        for (uint32_t p = P::CLEAR; p <= P::STORE; ++p) {
            if (p == P::DRAW) {
                profiler.begin_draw_stats(cmd, iteration);
                profiler.end_draw_stats(cmd, iteration);
            }
            profiler.mark(cmd, iteration, p + 1);
        }
        return;
    }

    if (!caps.full() && !range) {
        // A fixed MAX_DRAWS slots are drawn: zero the unused ones' instance
        // count (the parser writes whole commands for the slots it uses).
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, draw_cull_pipeline);
        PushConstants cpc = { SURFACE_CULL, render_scale, 0, 0 };
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof cpc, &cpc);
        vkCmdDispatch(cmd, (GpuBufferLayout::MAX_DRAWS + 63) / 64, 1, 1);
        barrier_all(cmd);
    }

    // Surface passes: a = mode, b = internal render scale (1 = native).
    // (A later part of a batch's draws continues on the render targets.)
    if (surface_load) {
        // (Targets that keep a part, which the load below skips: the
        // clears also go into them.)
        const uint32_t targets = range && load_skip ? 1u : 0u;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, surface_clear_pipeline);
        pc = { SURFACE_CLEAR, render_scale, 0, targets };
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof pc, &pc);
        vkCmdDispatchIndirect(cmd, sbuf, ctl_off + offsetof(PfifoControlBlock, clear) + 4);
        barrier_all(cmd);
        // The batch's further clears (CPU-known count: the range paths, see
        // clear_slots), in order.
        const uint32_t clears = range ? std::min(ctl()->clear[0], PfifoControlBlock::CLEAR_SLOTS) : 1;
        for (uint32_t n = 1; n < clears; ++n) {
            pc = { SURFACE_CLEAR, render_scale, n, targets };
            vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof pc, &pc);
            vkCmdDispatchIndirect(cmd, sbuf,
                                  ctl_off + offsetof(PfifoControlBlock, clear_list) + VkDeviceSize(n - 1) * 64 + 4);
            barrier_all(cmd);
        }
    }
    profiler.mark(cmd, iteration, P::CLEAR + 1);

    if (surface_load && range && load_resident) {
        // Resident (surface_resident): only the drawn rows start empty, as
        // the load would leave them (ROWS_DRAWN_DW, surface.comp.glsl); or
        // as a postponed store's batch left them (PendingStore).
        constexpr VkDeviceSize ROWS_OFF = GpuBufferLayout::ROWS_DRAWN_OFFSET, ROWS_BYTES = GpuBufferLayout::ROWS_DRAWN_SIZE;
        if (rows_from_slot != ~0u) {
            const VkBufferCopy rc = { slot_buf_offset(rows_from_slot) + ROWS_OFF, slot_off + ROWS_OFF, ROWS_BYTES };
            vkCmdCopyBuffer(cmd, slot_buffer(rows_from_slot), sbuf, 1, &rc);
        } else {
            vkCmdFillBuffer(cmd, sbuf, slot_off + ROWS_OFF, ROWS_BYTES, 0);
        }
        barrier_all(cmd);
    } else if (surface_load) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, surface_pipeline);
        pc = { SURFACE_LOAD, render_scale, 0, range ? load_skip : 0u };
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof pc, &pc);
        vkCmdDispatchIndirect(cmd, sbuf, ctl_off + offsetof(PfifoControlBlock, dispatch));
        barrier_all(cmd);
    }
    profiler.mark(cmd, iteration, P::LOAD + 1);
    // The batch's texture decodes (CPU-known draws), after the clear and
    // load passes as the draws see RAM, before the draws.
    if (range && surface_load && texcache.record_decodes(cmd, layout)) bind_surface_set(cmd);
    profiler.mark(cmd, iteration, P::DECODE + 1);
    if (draw_stamp_query != ~0u) {   // (see draw_stamp_query)
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, submit_ts_pool, draw_stamp_query);
        draw_stamp_query = ~0u;
        draw_stamped = true;
    }

    VkRenderPassBeginInfo rp = {};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = rt_render_pass;
    rp.framebuffer = rt_framebuffer;
    rp.renderArea.extent = { rt_width, rt_height };
    // CPU-known draws: their stream vertices transformed once, before the
    // render pass (see record_vxf); the draws then read them.
    const bool vxf = range && record_vxf(cmd_vxf ? cmd_vxf : cmd, *range);
    profiler.mark(cmd, iteration, P::VXF + 1);
    profiler.begin_draw_stats(cmd, iteration);
    vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    // (The draws' pipelines are bound below: per draw on the range path,
    // else the full uber pipeline.)
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &desc_set, 0, nullptr);
    // (Set 1, the stages' host images: the placeholders until a draw brings its own.)
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &stage_default, 0, nullptr);
    // Render target size, internal render scale, depth unclipped.
    PushConstants dpc = { rt_width, rt_height, render_scale, caps.depth_clamp ? 1u : 0u };
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof dpc, &dpc);
    VkViewport viewport = { 0, 0, float(rt_width), float(rt_height), 0, 1 };
    VkRect2D scissor = { {0, 0}, { rt_width, rt_height } };
    // The batch's surface clip rectangle (surface samples, CPU-known on the
    // range paths) bounds rasterisation: the store writes nothing outside
    // it, and geometry beyond the screen would otherwise be shaded over the
    // whole render target (Gauntlet Dark Legacy in-game: 90 % of all
    // fragments).  The GPU parser's batched iterations, without a CPU-known
    // range, keep the whole target.  XERMU_CLIP_SCISSOR=0 turns it off
    // (debugging).
    static const bool clip_scissor = [] { const char* e = getenv("XERMU_CLIP_SCISSOR"); return !(e && e[0] == '0'); }();
    fs_scissor = nullptr;
    // The batch's raster mode (CPU-known draws; nv2a_common.glsl MSAA_*):
    // on the pixel grid, the top left 1 / 2 x 1 or 2 x 2 of the target.
    const uint32_t msaa = range ? msaa_shader_mode(ctl()->raster_mode) : 0u;
    if (range && clip_scissor) {
        const PfifoControlBlock* cb = ctl();
        fs_scissor = cb->batch_surface + 3;   // (the draws' keys: nv2a_raster_key())
        const uint32_t s = std::max(render_scale, 1u);
        const uint32_t ax = msaa ? 2u : 1u, ay = msaa == Nv2aCpuPusher::MSAA_SO4 ? 2u : 1u;
        const uint32_t x0 = std::min(cb->batch_surface[3] * s / ax, rt_width);
        const uint32_t y0 = std::min(cb->batch_surface[4] * s / ay, rt_height);
        const uint32_t x1 = std::min(((cb->batch_surface[3] + cb->batch_surface[5]) * s + ax - 1) / ax, rt_width);
        const uint32_t y1 = std::min(((cb->batch_surface[4] + cb->batch_surface[6]) * s + ay - 1) / ay, rt_height);
        scissor = { { int32_t(x0), int32_t(y0) }, { std::max(x1, x0) - x0, std::max(y1, y0) - y0 } };
    }
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    // The draws of an iteration without a CPU-known range: one pipeline for
    // all, the full uber one (waited for while it builds).
    const VkPipeline full = range ? VK_NULL_HANDLE : uber_pipeline(false, false);
    if (full) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, full);
    if (range) {
        // The CPU knows the draws: exactly those, without the indirect
        // count (drivers may emit every one of maxDrawCount draws,
        // predicated).  A draw drawn in part is a direct draw of its list
        // vertices [head, tail_end) (gl_VertexIndex as in the whole draw).
        // Without the interlock a barrier between the draws, as below.
        const GpuDrawCommand* cmds = reinterpret_cast<const GpuDrawCommand*>(
            read_state() + GpuBufferLayout::DRAW_CMD_OFFSET);
        VkMemoryBarrier mb = {};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        const uint32_t end = range->first + range->count;
        const bool tail_part = range->tail_end != ~0u;
        // Each draw's pipeline: its fragment shader variant when ready
        // (fs_pipeline_for), else the uber pipeline (the lean or the full
        // one, uber_pipeline()).  An empty slot keeps the pipeline bound.
        // Without a pipeline for some draw (a failed build) none is drawn.
        // Each draw's host image set (stage_set_for): a draw without host
        // images keeps the set bound.
        fs_draw_pipes.resize(range->count);
        fs_draw_sets.resize(range->count);
        // (zmono: no depth rose in the render pass so far, nv2a_early_depth_ok().)
        bool have_pipes = true, zmono = true;
        const auto* draw_ds = reinterpret_cast<const uint32_t*>(read_state() + GpuBufferLayout::DRAW_STATE_OFFSET);
        const auto* draw_ext = reinterpret_cast<const uint32_t*>(read_state() + GpuBufferLayout::DRAW_EXT_OFFSET);
        for (uint32_t i = range->first; i < end; ++i) {
            const size_t d = cmds[i].first_instance;
            VkPipeline q = cmds[i].instance_count ? fs_pipeline_for(uint32_t(d), vxf, cmds[i].vertex_count, zmono, msaa) : VK_NULL_HANDLE;
            if (cmds[i].instance_count)
                zmono = zmono && nv2a_depth_never_rises(draw_ds + d * nv2a_rec::DRAW_STATE_DWORDS, draw_ext + d * GpuBufferLayout::DRAW_EXT_DWORDS);
            if (cmds[i].instance_count && !q) have_pipes = false;
            fs_draw_pipes[i - range->first] = q;
            fs_draw_sets[i - range->first] = cmds[i].instance_count ? stage_set_for(cmds[i].first_instance) : VK_NULL_HANDLE;
        }
        VkPipeline bound = VK_NULL_HANDLE;
        VkDescriptorSet bound_set = stage_default;
        auto pipe_of = [&](uint32_t i) { VkPipeline q = fs_draw_pipes[i - range->first]; return q ? q : bound; };
        auto set_of = [&](uint32_t i) { VkDescriptorSet s = fs_draw_sets[i - range->first]; return s ? s : bound_set; };
        for (uint32_t i = have_pipes ? range->first : end; i < end;) {
            if (VkPipeline q = pipe_of(i); q != bound) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, q);
                bound = q;
            }
            if (!bound) { ++i; continue; }   // (empty slots before the first draw)
            if (VkDescriptorSet s = set_of(i); s != bound_set) {
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &s, 0, nullptr);
                bound_set = s;
                ++fs_stats.stage_set_binds;
            }
            if (i != range->first && !caps.interlock)
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                     VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, nullptr, 0, nullptr);
            const GpuDrawCommand& d = cmds[i];
            const uint32_t from = i == range->first ? range->head : 0;
            const uint32_t to = i + 1 == end && tail_part ? range->tail_end : d.vertex_count;
            if (from != 0 || to != d.vertex_count) {
                if (to > from) vkCmdDraw(cmd, to - from, d.instance_count, d.first_vertex + from, d.first_instance);
                ++i;
                continue;
            }
            // Whole draws: as many as one call may take.
            uint32_t n = 1;
            if (caps.interlock && caps.multi_draw_indirect)
                while (i + n < end && !(i + n + 1 == end && tail_part) && pipe_of(i + n) == bound &&
                       set_of(i + n) == bound_set) ++n;
            vkCmdDrawIndirect(cmd, sbuf,
                              slot_off + GpuBufferLayout::DRAW_CMD_OFFSET + VkDeviceSize(i) * sizeof(GpuDrawCommand), n,
                              sizeof(GpuDrawCommand));
            i += n;
        }
    } else if (!full) {
        // (The full pipeline's build failed: nothing is drawn.)
    } else if (caps.full() && caps.msaa_modes) {
        // The batch's raster mode is the GPU's: each mode's draws, with the
        // mode's count (the batch's in its mode's slot, 0 in the others).
        // A render pass per mode unless the device takes any sample count
        // in one (variableMultisampleRate).
        for (uint32_t m = 0; m < 3; ++m) {
            if (m && !(caps.msaa_modes >> m & 1u)) continue;
            const VkPipeline q = m ? msaa_uber_pipeline(msaa_shader_mode(m), false) : full;
            if (!q) continue;
            if (m && !caps.variable_ms_rate) {
                vkCmdEndRenderPass(cmd);
                vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
            }
            if (m) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, q);
            vkCmdDrawIndirectCount(cmd, sbuf, slot_off + GpuBufferLayout::DRAW_CMD_OFFSET,
                                   sbuf, ctl_off + offsetof(PfifoControlBlock, draw_count_mode) + m * sizeof(uint32_t),
                                   GpuBufferLayout::MAX_DRAWS, sizeof(GpuDrawCommand));
        }
    } else if (caps.full()) {
        vkCmdDrawIndirectCount(cmd, sbuf, slot_off + GpuBufferLayout::DRAW_CMD_OFFSET,
                               sbuf, ctl_off + offsetof(PfifoControlBlock, draw_count),
                               GpuBufferLayout::MAX_DRAWS, sizeof(GpuDrawCommand));
    } else if (caps.interlock && caps.multi_draw_indirect) {
        vkCmdDrawIndirect(cmd, sbuf, slot_off + GpuBufferLayout::DRAW_CMD_OFFSET,
                          GpuBufferLayout::MAX_DRAWS, sizeof(GpuDrawCommand));
    } else {
        // One call per slot.  Without the interlock, a barrier after each:
        // draw i's raster operations are complete before draw i + 1 reads
        // the targets (primitive order between draws; the pixel spinlock
        // keeps the overlapping fragments of one draw atomic).  Barriers
        // after the culled, empty slots cost next to nothing (measured on
        // ANV and lavapipe).
        VkMemoryBarrier mb = {};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        for (uint32_t i = 0; i < GpuBufferLayout::MAX_DRAWS; ++i) {
            vkCmdDrawIndirect(cmd, sbuf,
                              slot_off + GpuBufferLayout::DRAW_CMD_OFFSET + i * sizeof(GpuDrawCommand), 1,
                              sizeof(GpuDrawCommand));
            if (!caps.interlock && i + 1 < GpuBufferLayout::MAX_DRAWS)
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                     VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, nullptr, 0, nullptr);
        }
    }
    vkCmdEndRenderPass(cmd);
    profiler.end_draw_stats(cmd, iteration);
    barrier_all(cmd);
    profiler.mark(cmd, iteration, P::DRAW + 1);

    if (surface_store && range) {
        // CPU-known batch: by rows (the rows no fragment reached cost one
        // check each; the batch's often few drawn rows do the work).
        const PfifoControlBlock* cb = ctl();
        record_store_rows(cmd, desc_set, cb->dispatch[0] && cb->dispatch[1] ? cb->batch_surface[4] + cb->batch_surface[6] : 0);
    } else if (surface_store) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, surface_store_pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &desc_set, 0, nullptr);
        pc = { SURFACE_STORE, render_scale, 0, 0 };
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof pc, &pc);
        vkCmdDispatchIndirect(cmd, sbuf, ctl_off + offsetof(PfifoControlBlock, dispatch));
        barrier_all(cmd);
    }
    profiler.mark(cmd, iteration, P::STORE + 1);
}

void Nv2aVkRenderer::record_store_rows(VkCommandBuffer cmd, VkDescriptorSet set, uint32_t rows) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, surface_store_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    const PushConstants pc = { SURFACE_STORE_ROWS, render_scale, 0, 0 };
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof pc, &pc);
    vkCmdDispatch(cmd, 1, rows, 1);
    barrier_all(cmd);
}

// The batch's surface records and drawn rows into save_slot, for its
// postponed store (PendingStore), with a chained store's larger clip.
void Nv2aVkRenderer::record_save(VkCommandBuffer cmd, const uint32_t* clip) {
    constexpr VkDeviceSize ctl = GpuBufferLayout::CTL_OFFSET, rows = GpuBufferLayout::ROWS_DRAWN_OFFSET;
    const VkDeviceSize from = slot_buf_offset(state_slot), to = slot_buf_offset(save_slot);
    const VkBufferCopy bc[3] = {
        { from + ctl + offsetof(PfifoControlBlock, batch_surface), to + ctl + offsetof(PfifoControlBlock, batch_surface),
          sizeof(PfifoControlBlock::batch_surface) },
        { from + ctl + offsetof(PfifoControlBlock, batch_zeta), to + ctl + offsetof(PfifoControlBlock, batch_zeta),
          sizeof(PfifoControlBlock::batch_zeta) },
        { from + rows, to + rows, GpuBufferLayout::ROWS_DRAWN_SIZE } };
    barrier_all(cmd);
    vkCmdCopyBuffer(cmd, slot_buffer(state_slot), slot_buffer(save_slot), 3, bc);
    if (clip) {
        barrier_all(cmd);
        vkCmdUpdateBuffer(cmd, slot_buffer(save_slot), to + ctl + offsetof(PfifoControlBlock, batch_surface) + 3 * sizeof(uint32_t),
                          4 * sizeof(uint32_t), clip);
    }
    barrier_all(cmd);
}

// The postponed store (PendingStore) into its entry's targets, with the
// records save_slot holds; the caller rebinds sets 0 and 2 before further passes.
void Nv2aVkRenderer::record_pending_store(VkCommandBuffer cmd) {
    const PendingStore p = pend_store;
    pend_store.active = false;
    const VkDescriptorSet set = pool_rt[p.entry].set;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 2, 1, &set, 0, nullptr);
    record_store_rows(cmd, desc_sets[p.slot], p.rows);
}

// own_bits: the pending entry's colour and zeta pages.
void Nv2aVkRenderer::own_mark() {
    const uint32_t pages = ram_bytes >> 12;
    own_bits.assign((pages + 7) / 8, 0);
    own_lo = pages; own_hi = 0;
    const Nv2aSurfacePool::Entry& x = surf_pool.e[pend_store.entry];
    for (int k = 0; k < 2; ++k)
        for (uint32_t p = x.lo[k] >> 12; x.hi[k] > x.lo[k] && p < pages && p <= (x.hi[k] - 1) >> 12; ++p) {
            own_bits[p >> 3] |= uint8_t(1u << (p & 7));
            own_lo = std::min(own_lo, p); own_hi = std::max(own_hi, p + 1);
        }
    if (own_lo > own_hi) own_lo = own_hi;
}

bool Nv2aVkRenderer::own_take() {
    if (!owned) {
        own_mark();
        if (!guard_writes(guard_user, own_bits.data(), own_hi, GUARD_OWNED, own_lo)) return false;
        owned = true;
        owned_mt.store(true, std::memory_order_release);
    }
    ++slot_stats.stores_owned;
    return true;
}

void Nv2aVkRenderer::own_release(uint64_t serial) {
    if (!owned) return;
    owned = false;
    guard_writes(guard_user, own_bits.data(), own_hi, serial, own_lo);
    owned_mt.store(false, std::memory_order_release);
}

// A submission's commands closed and queued (render(); an open group's,
// see cmd_pre, from wherever it has to go first).
bool Nv2aVkRenderer::submit_slot_(uint32_t s, uint32_t kind) {
    if (gpu_fault::device_lost()) return false;
    const uint64_t serial = timeline.submitted + 1;
    VkTimelineSemaphoreSubmitInfo ti = {};
    ti.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    ti.signalSemaphoreValueCount = 1;
    ti.pSignalSemaphoreValues = &serial;
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    const VkCommandBuffer cbs[2] = { cmd_pre[s], cmd_slots[s] };
    si.commandBufferCount = group_pre ? 2 : 1;
    si.pCommandBuffers = group_pre ? cbs : &cmd_slots[s];
    if (timeline.sem) {
        si.pNext = &ti;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &timeline.sem;
    }
    vkResetFences(device, 1, &slot_fences[s]);
    s0_submits.add();
    s0_submit_kind[kind].add();
    VkResult sr;
    {
        std::lock_guard<std::mutex> q(queue_m);   // (shared with the frontend's presenter)
        sr = vkQueueSubmit(queue, 1, &si, slot_fences[s]);
    }
    if (sr == VK_ERROR_DEVICE_LOST) { gpu_fault::report_device_lost("the NV2A renderer's vkQueueSubmit"); return false; }
    vk_check(sr, "submit");
    if (sr != VK_SUCCESS) return false;
    timeline.submitted = serial;
    submitted_mt.store(serial, std::memory_order_release);
    sub_serial_[s] = serial;
    if (zq_rec_end != zq_pub_end) {   // (the report list draws it copies)
        {
            std::lock_guard<std::mutex> g(zq_m);
            zq_pub.emplace_back(zq_rec_end, serial);
        }
        zq_pub_end = zq_rec_end;
        zq_cv.notify_all();
    }
    return true;
}

void Nv2aVkRenderer::end_submission(uint32_t s, uint32_t kind, uint32_t taken, const DrawRange* range) {
    const bool grouped = group_n != 0 || group_pre;
    if (grouped) {
        group_stats[0] += 1;
        group_stats[1] += group_n + 1;
        profiler.set_iters(s, group_iters);
        if (group_n) taken = 0;   // (several batches: no time per vertex of one)
    }
    if (group_pre) {
        record_vxf_pending(cmd_pre[s]);
        barrier_all(cmd_pre[s]);
        profiler.mark_pre(cmd_pre[s], 1);
        vkEndCommandBuffer(cmd_pre[s]);
    }
    profiler.end_commands(cmd_render);
    const bool split = raster_marked_;
    if (submit_ts_pool)
        vkCmdWriteTimestamp(cmd_render, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, submit_ts_pool, ts_base_ + 2);
    vkEndCommandBuffer(cmd_render);
    auto t_submit = profiler.now();
    if (submit_slot_(s, kind)) {
        flights_[s].busy = true;
        flights_[s].kind = kind;
        flights_[s].split = split;
        flights_[s].draw_stamped = draw_stamped;
        flights_[s].pre = group_pre;
        flights_[s].taken = taken;
        if (range) flights_[s].range = *range;
    }
    group_n = 0;
    group_pre = false;
    profiler.add_cpu(Nv2aVkProfiler::SUBMIT_WAIT, t_submit);
    next_slot_ = (s + 1) % SUBMIT_SLOTS;
}

void Nv2aVkRenderer::close_group() {
    if (!group_n) return;
    --group_n;   // (end_submission: the batches before the last)
    group_stats[2] += 1;
    end_submission(next_slot_, NS_BATCH_LAST, 0, nullptr);
}

// Between renders (the render thread, the renderer lock held): a render
// with nothing to parse, whose end records the owned entry's store.
void Nv2aVkRenderer::write_back_owned() {
    wb_wanted.store(false, std::memory_order_relaxed);
    if (owned) {
        ++slot_stats.owned_asked;
        const PfifoControlBlock* c = ctl();   // (the inputs render() writes back as they are)
        PusherRegs p;
        p.dma_put = c->dma_put; p.dma_get = c->dma_get; p.dma_base = c->dma_base; p.subroutine = c->subroutine;
        p.ramht = c->ramht; p.pramin_base = c->pramin_base; p.dma_limit = c->dma_limit;
        p.pgraph_surface = c->pgraph_surface; p.pgraph_debug7 = c->pgraph_debug7; p.ptimer_lo = c->ptimer_lo; p.ptimer_hi = c->ptimer_hi;
        for (int i = 0; i < 16; ++i) p.tiles[i] = c->pfb_tiles[i];
        wb_only = true;
        render(p);
        wb_only = false;
        own_release(timeline.submitted);   // (a lost device: nothing recorded it)
    }
    if (wb_served) wb_served(wb_user);
}

// Copy mode: the GPU's writes to RAM.  Through our own view of RAM when
// there is one: no write watch or code page protection meets them, as on
// imported RAM, and the mirror's copies stay current (sync_ram_to_gpu).
void Nv2aVkRenderer::write_back_dirty() {
    if (!ram_mirror || !guest_ram) return;
    const PfifoControlBlock* c = ctl();
    nv2a_write_back_dirty(import_view ? static_cast<uint8_t*>(import_view) : guest_ram, mirror_ref.data(), ram_mirror,
                          ram_bytes, c->dirty, c->dirty_count, PfifoControlBlock::MAX_DIRTY);
}

namespace glsl {
struct Cost {   // (nv2a_cost.glsl as C++)
#pragma push_macro("CONST")
#undef CONST
#define CONST static constexpr
#include "gpu/shaders/nv2a_cost.glsl"
#pragma pop_macro("CONST")
};
} // namespace glsl

// A batch drawn, its GPU work done (GPU_COST_COUNTS): each draw's pixels
// the fragment shader counted, at the rates the parse wrote in its
// extension record (nv2a_cost.glsl), as the batch's pixel time before each
// draw.  Texturing is priced on the pixels past the depth test or killed by
// the alpha test: those a failed depth test rejects are taken as culled
// before they are textured (gl_depth_culling on a console: 75 ms back to
// front, 6.3 front to back; not modelled per tile).
void Nv2aVkRenderer::cost_price(Nv2aCostBatch& b) {
    using namespace nv2a_rec;
    const uint32_t* ext = reinterpret_cast<const uint32_t*>(slot_base(b.slot) + GpuBufferLayout::DRAW_EXT_OFFSET);
    b.prefix.resize(size_t(b.draws) + 1);
    glsl::Cost model;
    uint64_t sum = 0;
    for (uint32_t d = 0; d < b.draws; ++d, ext += GpuBufferLayout::DRAW_EXT_DWORDS) {
        b.prefix[d] = sum;
        sum += model.nv_cost_ns(ext[EXT_COST_KILLED] + ext[EXT_COST_PASSED], ext[EXT_COST_TEX]) +
               model.nv_cost_ns(ext[EXT_COST_PASSED], ext[EXT_COST_ROP]);
    }
    b.prefix[b.draws] = sum;
    b.done = true;
}

// (cost_m held) The records whose GPU work is done, in order: priced.  Called before a slot is
// reused (its records' work is done then).
void Nv2aVkRenderer::cost_harvest_locked() {
    for (Nv2aCostBatch& b : cost_batches) {
        if (b.done) continue;
        if (!gpu_done_now_mt(b.serial)) break;
        cost_price(b);
    }
}

bool Nv2aVkRenderer::cost_done(uint64_t end) {
    std::lock_guard<std::mutex> g(cost_m);
    cost_harvest_locked();
    // (Priced in order: the last one tells.)
    return end <= cost_id0 || cost_batches.empty() || cost_batches[std::min<size_t>(end - cost_id0, cost_batches.size()) - 1].done;
}

uint64_t Nv2aVkRenderer::cost_apply(uint64_t b0, uint64_t b1, std::vector<Nv2aFenceWrite>& log) {
    uint64_t serial = 0;
    {
        std::lock_guard<std::mutex> g(cost_m);
        b1 = std::min<uint64_t>(b1, cost_id0 + cost_batches.size());
        if (b1 > cost_id0) serial = cost_batches[b1 - cost_id0 - 1].serial;
    }
    wait_gpu_mt(serial);
    std::lock_guard<std::mutex> g(cost_m);
    if (b1 <= cost_id0) return 0;   // (none left: a reset)
    b0 = std::max(b0, cost_id0);
    const auto first = cost_batches.begin() + ptrdiff_t(b0 - cost_id0), last = cost_batches.begin() + ptrdiff_t(b1 - cost_id0);
    for (auto it = first; it != last; ++it)
        if (!it->done) cost_price(*it);   // (a lost device: whatever the counts hold)
    const uint64_t sum = nv2a_cost_apply(first, last, log);
    cost_batches.erase(cost_batches.begin(), last);
    cost_id0 = b1;
    return sum;
}

// A Vulkan info struct of type `t`, zeroed.
template <class T> static T vk_info(VkStructureType t) {
    T x = {};
    x.sType = t;
    return x;
}

// The counts the model prices (GPU_COST_COUNTS) come from fragment-shader
// counting under Vulkan's rasterization rules, the same on every conformant
// driver (not checked across vendors): this draws known triangles
// (costselftest.*.glsl) and takes the counts only if they come out exact.
void Nv2aVkRenderer::cost_selftest() {
    constexpr uint32_t WANT = 32 * 32 + 171;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkShaderModule mods[2] = {};
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    uint32_t* count = nullptr;
    const bool ran = [&] {
        auto bi = vk_info<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        bi.size = 4;
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (vkCreateBuffer(device, &bi, nullptr, &buf) != VK_SUCCESS) return false;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device, buf, &req);
        auto ai = vk_info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        void* p = nullptr;
        if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &mem) != VK_SUCCESS ||
            vkBindBufferMemory(device, buf, mem, 0) != VK_SUCCESS || vkMapMemory(device, mem, 0, 4, 0, &p) != VK_SUCCESS)
            return false;
        count = static_cast<uint32_t*>(p);
        *count = 0;
        const uint32_t* code[2] = {spv_costselftest_vert, spv_costselftest_frag};
        const size_t words[2] = {spv_costselftest_vert_size, spv_costselftest_frag_size};
        for (int i = 0; i < 2; ++i) {
            auto mi = vk_info<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
            mi.codeSize = words[i] * sizeof(uint32_t);
            mi.pCode = code[i];
            if (vkCreateShaderModule(device, &mi, nullptr, &mods[i]) != VK_SUCCESS) return false;
        }
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        auto di = vk_info<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        di.bindingCount = 1;
        di.pBindings = &b;
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
        auto pi = vk_info<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pi.maxSets = 1;
        pi.poolSizeCount = 1;
        pi.pPoolSizes = &ps;
        auto li = vk_info<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        li.setLayoutCount = 1;
        li.pSetLayouts = &dsl;
        VkSubpassDescription sub = {};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        auto ri = vk_info<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
        ri.subpassCount = 1;
        ri.pSubpasses = &sub;
        if (vkCreateDescriptorSetLayout(device, &di, nullptr, &dsl) != VK_SUCCESS ||
            vkCreateDescriptorPool(device, &pi, nullptr, &pool) != VK_SUCCESS ||
            vkCreatePipelineLayout(device, &li, nullptr, &pl) != VK_SUCCESS ||
            vkCreateRenderPass(device, &ri, nullptr, &rp) != VK_SUCCESS)
            return false;
        auto fi = vk_info<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);   // (no attachments)
        fi.renderPass = rp;
        fi.width = fi.height = 64;
        fi.layers = 1;
        if (vkCreateFramebuffer(device, &fi, nullptr, &fb) != VK_SUCCESS) return false;
        VkPipelineShaderStageCreateInfo st[2] = {vk_info<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO),
                                                 vk_info<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO)};
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        for (int i = 0; i < 2; ++i) { st[i].module = mods[i]; st[i].pName = "main"; }
        auto vi = vk_info<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        auto ia = vk_info<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const VkViewport vp = {0, 0, 64, 64, 0, 1};
        const VkRect2D sc = {{0, 0}, {64, 64}};
        auto vs = vk_info<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        vs.viewportCount = vs.scissorCount = 1;
        vs.pViewports = &vp;
        vs.pScissors = &sc;
        auto rs = vk_info<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1;
        auto ms = vk_info<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        auto gi = vk_info<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        gi.stageCount = 2;
        gi.pStages = st;
        gi.pVertexInputState = &vi;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vs;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.layout = pl;
        gi.renderPass = rp;
        if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gi, nullptr, &pipe) != VK_SUCCESS) return false;
        auto dai = vk_info<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        dai.descriptorPool = pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &dsl;
        VkDescriptorSet set;
        if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return false;
        const VkDescriptorBufferInfo dbi = {buf, 0, 4};
        auto w = vk_info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &dbi;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        auto cai = vk_info<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        cai.commandPool = cmd_pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        auto fci = vk_info<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        if (vkAllocateCommandBuffers(device, &cai, &cmd) != VK_SUCCESS || vkCreateFence(device, &fci, nullptr, &fence) != VK_SUCCESS)
            return false;
        auto cbi = vk_info<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &cbi);
        auto rbi = vk_info<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        rbi.renderPass = rp;
        rbi.framebuffer = fb;
        rbi.renderArea = sc;
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 0, nullptr);
        vkCmdDraw(cmd, 9, 1, 0, 0);
        vkCmdEndRenderPass(cmd);
        auto hb = vk_info<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        hb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, nullptr, 0, nullptr);
        auto si = vk_info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        return vkEndCommandBuffer(cmd) == VK_SUCCESS && vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS &&
               vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000ull) == VK_SUCCESS;
    }();
    const uint32_t got = ran && count ? *count : 0;
    cost_counts_ok = ran && got == WANT;
    if (fence) vkDestroyFence(device, fence, nullptr);
    if (cmd) vkFreeCommandBuffers(device, cmd_pool, 1, &cmd);
    if (pipe) vkDestroyPipeline(device, pipe, nullptr);
    if (fb) vkDestroyFramebuffer(device, fb, nullptr);
    if (rp) vkDestroyRenderPass(device, rp, nullptr);
    if (pl) vkDestroyPipelineLayout(device, pl, nullptr);
    if (pool) vkDestroyDescriptorPool(device, pool, nullptr);
    if (dsl) vkDestroyDescriptorSetLayout(device, dsl, nullptr);
    for (VkShaderModule m : mods) if (m) vkDestroyShaderModule(device, m, nullptr);
    if (buf) vkDestroyBuffer(device, buf, nullptr);
    if (mem) vkFreeMemory(device, mem, nullptr);
    if (cost_counts_ok)
        xlog::print(xlog::Level::info, "[nv2a_vk] GPU time model: pixel counts exact (%u): draws priced by their counted pixels\n", got);
    else
        xlog::print(xlog::Level::warning, "[nv2a_vk] GPU time model: pixel count self-test %s (%u, want %u): draws priced by the surface clip\n",
                    ran ? "failed" : "could not run", got, WANT);
}

void Nv2aVkRenderer::render(PusherRegs& regs) {
    if (!device || !guest_ram || gpu_fault::device_lost()) return;
    // (The frontend starts a title once the pipelines are ready; headless
    // tools wait here.)
    if (!pipelines_ready() && !wait_pipelines()) {
        static bool told = false;
        if (!told) xlog::print(xlog::Level::error, "[nv2a_vk] a pipeline failed to build: nothing is rendered\n");
        told = true;
        return;
    }
    if (pipeline_build_failed.load(std::memory_order_relaxed)) return;
    s0_renders.add();
    // A deferred render end left another state slot current (defer_drain);
    // a render that does not keep that up: slot 0 again, the GPU idle.
    if (state_slot != 0 && (!defer_drain || !cpu_pusher)) {
        close_group();
        wait_gpu_idle_mt();
        cost_harvest();   // (before the slots are written)
        if (cpu_parser.host_state()) {
            slot_sync.sync(0, cpu_parser.host_state());
            slot_sync.copy_ranges(state_slot, 0, cpu_parser.refresh, cpu_parser.refresh_n);
        }
        use_state_slot(0);
    }
    PfifoControlBlock* c = ctl();
    c->dma_put     = regs.dma_put;
    c->dma_get     = regs.dma_get;
    c->dma_base    = regs.dma_base & (ram_bytes - 1);
    c->subroutine  = regs.subroutine;
    c->ramht       = regs.ramht;
    c->pramin_base = regs.pramin_base;
    c->ram_size    = ram_bytes;
    if (!cpu_pusher) surface_resident_writes(c, surf_dirty_seen, false);   // (GPU parses the last render drew nothing for)
    c->dirty_count = surf_dirty_seen = 0;
    c->pgraph_surface = regs.pgraph_surface;
    c->pgraph_debug7 = regs.pgraph_debug7;
    for (int i = 0; i < 16; ++i) c->pfb_tiles[i] = regs.tiles[i];
    c->dma_limit   = regs.dma_limit;
    if (!gpu_cost || (uint64_t(c->ptimer_hi) << 32 | c->ptimer_lo) < (uint64_t(regs.ptimer_hi) << 32 | regs.ptimer_lo)) {
        c->ptimer_lo = regs.ptimer_lo;
        c->ptimer_hi = regs.ptimer_hi;
    }
    // (The pixels counted, each batch priced once its GPU work is done: cost_batches.)
    const bool cost_counts = gpu_cost && cost_counts_ok && cpu_pusher && raster;
    c->gpu_cost    = cost_counts ? PfifoControlBlock::GPU_COST_COUNTS : gpu_cost ? PfifoControlBlock::GPU_COST_ESTIMATE : 0u;
    // The parser's loop budget: the time-adapted one, and no more than a
    // driver's own limit (llvmpipe).
    auto loop_budget = [&] { return parser_loop_budget ? std::min(parser_loop_budget, parse_budget) : parse_budget; };
    c->loop_budget = loop_budget();
    c->opt_off = opt_texrec ? 0u : 1u;
    c->msaa_modes = caps.msaa_modes;
    // A run of clears is one batch where its raster passes are recorded
    // with the CPU-known clear count (all paths but the GPU parser's
    // batched iterations, below).
    c->clear_slots = PfifoControlBlock::CLEAR_SLOTS;
    c->trap_pending = 0;
    c->status      = !wb_only && (regs.dma_put != regs.dma_get || c->cache1_count != 0) ? 1 : 0;
    // (Nothing to parse, an open group: as a write-back render, whose end closes it when no job follows.)
    if (!c->status && !wb_only) { close_group(); host_perf_tick(); return; }
    s0_renders_work.add();
    const auto t_render = host_perf_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    // (A write-back only (write_back_owned): the parser the owned entry's
    // store needs, and no render for the parser and the texture cache.)
    if (!wb_only) { choose_pusher(); ++defer_stats.renders; }
    // Deferred GPU work (defer_drain) while this render is not one that
    // keeps it in flight: done first (the arena masks below, the GPU
    // parser's state).  (Its flights complete at the drain further down.)
    const bool defer = defer_drain && cpu_pusher && timeline.sem && state_slots >= 3 && !ram_mirror &&
                       submit_depth >= 2 && raster && guard_writes;
    if (!defer || wb_only) close_group();   // (an open group, see cmd_pre: only a deferring parse adds to it)
    if (!defer) wait_gpu_idle_mt();
    if (!defer) { for (ArenaData& a : arena_retired) arena_free(a); arena_retired.clear(); }   // (the device idle)
    // The GPU parser's batches take no vertex arena: none of a CPU parser
    // batch's masks may stay.  (The device is idle between renders.)
    if (!cpu_pusher && arena_masks_set) {
        for (uint32_t s = 0; s < state_slots; ++s) Nv2aVertexArena::clear_masks(arena_of(s));
        arena_masks_set = false;
    }
    // The CPU pusher chosen for good: the state slots (see state_slots).
    if (!state_slots_tried && cpu_pusher && state_slots_max > 1 && !ram_mirror && submit_depth >= 2 &&
        (pusher_mode == PusherMode::Cpu || choice.phase == PusherChoice::Decided))
        arm_state_slots();
    // Copied pages (Nv2aPageCopies), once every batch can read them through
    // snapshots for good: the CPU parser for good, its state slots armed,
    // each with arena data that holds the reserve.
    if (!texcache.cow.ok.load(std::memory_order_relaxed) && !wb_only && cow_ready())
        texcache.cow.ok.store(true, std::memory_order_release);
    const bool measure_cpu = cpu_pusher && (choice.phase == PusherChoice::Cpu1 || choice.phase == PusherChoice::Cpu2);
    const bool measure_gpu = !cpu_pusher && choice.phase == PusherChoice::Gpu;

    profiler.begin_render();
    if (!wb_only) texcache.begin_render();
    const uint32_t methods_before = c->stat_methods;
    auto t_sync = profiler.now();
    sync_ram_to_gpu();
    profiler.add_cpu(Nv2aVkProfiler::RAM_SYNC, t_sync);
    frame_id += !wb_only;
    static const bool trace = [] { const char* e = getenv("XERMU_GPU_PUSHER_TRACE"); return e && *e >= '1' && *e <= '9'; }();

    // A lost device (gpu_fault.hpp) ends all submits; the wait runs in 2 s
    // slices, logging the first overrun, until the work finishes or the
    // device is lost.  Each submission signals its serial on the timeline
    // semaphore (when there is one) and its slot's fence (GpuTimeline).
    uint64_t (&sub_serial)[SUBMIT_SLOTS] = sub_serial_;   // the submission slots' serials
    // The S0 split (nv2a_wait_stats.hpp): what the next submission carries,
    // and why the next wait is needed.  Counters only.
    uint32_t s0_kind = NS_RT_INIT, s0_cause = NW_RT_INIT;
    auto s0_waited = [&](std::chrono::steady_clock::time_point t0) {
        s0_wait_ns[s0_cause].add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - t0).count()));
    };
    auto s0_parsed = [&](bool raster_work) {
        const uint32_t e = nv2a_batch_end_of(ctl()->status, ctl()->stat_s0[7]);
        s0_batch_end[e].add();
        if (raster_work) s0_batch_end_raster[e].add();
    };
    auto submit_slot = [&](uint32_t s) { return submit_slot_(s, s0_kind); };
    // XERMU_VK_SPIN_US=N (default 100; 0 turns it off): poll the fence for
    // up to N us before the blocking wait, which saves the driver's
    // sleep/wake latency on short submissions.  Measured on an Intel Xe at a
    // pinned 1000 MHz: Zapper +11 / +21 % guest time per wall second, Gauntlet
    // unchanged.  A fence still unsignalled, or a lost device, goes on to the
    // wait below.  (The same with the timeline semaphore's counter.)
    // S0's fence waits count the waits for a submission not yet done when
    // the wait starts (a finished one costs no wait).
    static const int64_t spin_ns = [] {
        const char* e = getenv("XERMU_VK_SPIN_US");
        return (e ? std::max<int64_t>(0, int64_t(strtoll(e, nullptr, 10))) : int64_t(100)) * 1000;
    }();
    constexpr uint64_t kSliceNs = 2'000'000'000ull;
    auto wait_timeline = [&](uint64_t serial) {
        if (timeline.completed >= serial) return;
        uint64_t v = 0;
        VkResult r = vkGetSemaphoreCounterValue(device, timeline.sem, &v);
        if (r == VK_SUCCESS && v >= serial) { timeline.completed = v; return; }
        s0_fence_waits.add();
        s0_waits[s0_cause].add();
        const auto t_s0 = std::chrono::steady_clock::now();
        if (r == VK_SUCCESS && spin_ns > 0) {
            const auto t0 = std::chrono::steady_clock::now();
            for (;;) {
                r = vkGetSemaphoreCounterValue(device, timeline.sem, &v);
                if (r != VK_SUCCESS) break;
                if (v >= serial) { timeline.completed = v; s0_waited(t_s0); return; }
                if (std::chrono::steady_clock::now() - t0 >= std::chrono::nanoseconds(spin_ns)) break;
            }
        }
        VkSemaphoreWaitInfo wi = {};
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.semaphoreCount = 1;
        wi.pSemaphores = &timeline.sem;
        wi.pValues = &serial;
        for (uint32_t slice = 1;; ++slice) {
            const VkResult wr = vkWaitSemaphores(device, &wi, kSliceNs);
            if (wr == VK_TIMEOUT) {
                gpu_fault::report_fence_timeout("NV2A renderer timeline semaphore", 2.0 * slice);
                if (gpu_fault::fence_wait_gives_up("the NV2A renderer's vkWaitSemaphores", 2.0 * slice)) break;
                continue;
            }
            if (wr == VK_ERROR_DEVICE_LOST) gpu_fault::report_device_lost("the NV2A renderer's vkWaitSemaphores");
            else vk_check(wr, "timeline wait");
            if (wr == VK_SUCCESS) timeline.completed = std::max(timeline.completed, serial);
            break;
        }
        s0_waited(t_s0);
    };
    auto wait_slot = [&](uint32_t s) {
        if (timeline.sem) { wait_timeline(sub_serial[s]); return; }
        const VkResult f0 = vkGetFenceStatus(device, slot_fences[s]);
        if (f0 == VK_SUCCESS) return;
        s0_fence_waits.add();
        s0_waits[s0_cause].add();
        const auto t_s0 = std::chrono::steady_clock::now();
        if (spin_ns > 0 && f0 == VK_NOT_READY) {
            const auto t0 = std::chrono::steady_clock::now();
            for (;;) {
                const VkResult fr = vkGetFenceStatus(device, slot_fences[s]);
                if (fr == VK_SUCCESS) { s0_waited(t_s0); return; }
                if (fr != VK_NOT_READY) break;
                if (std::chrono::steady_clock::now() - t0 >= std::chrono::nanoseconds(spin_ns)) break;
            }
        }
        for (uint32_t slice = 1;; ++slice) {
            const VkResult wr = vkWaitForFences(device, 1, &slot_fences[s], VK_TRUE, kSliceNs);
            if (wr == VK_TIMEOUT) {
                gpu_fault::report_fence_timeout("NV2A renderer fence", 2.0 * slice);
                if (gpu_fault::fence_wait_gives_up("the NV2A renderer's vkWaitForFences", 2.0 * slice)) break;
                continue;
            }
            if (wr == VK_ERROR_DEVICE_LOST) gpu_fault::report_device_lost("the NV2A renderer's vkWaitForFences");
            else vk_check(wr, "fence wait");
            break;
        }
        s0_waited(t_s0);
    };
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    if (!rt_initialized) {
        // GENERAL layout for the render target's whole life.  (No
        // submission is in flight between renders: slot 0.)
        cmd_render = cmd_slots[0];
        vkResetCommandBuffer(cmd_render, 0);
        vkBeginCommandBuffer(cmd_render, &bi);
        VkImageMemoryBarrier ib = {};
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageMemoryBarrier ibs[3] = { ib, ib, ib };
        ibs[0].image = rt_color;
        ibs[1].image = rt_zeta;
        ibs[2].image = rt_lock;
        vkCmdPipelineBarrier(cmd_render, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                             rt_lock ? 3 : 2, ibs);
        if (rt_lock) {   // all pixel locks free
            VkClearColorValue zero = {};
            vkCmdClearColorImage(cmd_render, rt_lock, VK_IMAGE_LAYOUT_GENERAL, &zero, 1,
                                 &ib.subresourceRange);
            barrier_all(cmd_render);
        }
        vkEndCommandBuffer(cmd_render);
        if (submit_slot(0)) wait_slot(0);
        fs_collect();
        rt_initialized = true;
    }

    // One submission: record(cmd) between the profiler's marks, submit it,
    // and (wait) wait for it and every earlier one.  With timestamps (see
    // submit_target_ns): 0 at the start, 1 between its raster part and its
    // parse (raster_done()), 2 at the end, per slot; when a submission
    // completes, the GPU time of each part (< 0: not measured).
    //
    // Pipelining (submit_depth 2): only the earlier raster parts of a batch
    // (raster_parts) go without waiting.  They read the batch's state that
    // the CPU wrote before the first part and change nothing the CPU reads,
    // and the queue runs them in order behind full barriers: the GPU does
    // the same work in the same order, without idling while the CPU waits
    // and records the next part.  The batch's last part waits for all, so
    // the next parse, the RAM write-back and the guest see finished work as
    // before.
    // State slots (see state_slots): the CPU pusher's next parse goes into
    // another slot while the GPU rasters the batch just parsed; a batch's
    // last raster part no longer waits.  Waits remain where the next parse
    // or the CPU needs the GPU's results: a slot's reuse, the parser's RAM
    // writes and its reads of RAM the queued passes write (hz.pages), the
    // occlusion count, the texture cache's host image changes (its hash of
    // RAM a queued batch stores is skipped: the entry decodes after it);
    // and render()'s end, which also brings slot 0 up to date.
    // (Counted pixels: a slot's records are priced once its serial is done, known only with the timeline.)
    const bool slotted = cpu_pusher && state_slots > 1 && !ram_mirror && submit_depth >= 2 && raster && !(cost_counts && !timeline.sem);
    group_max = defer && !wb_only && vxf_records > 1 ? std::min(state_slots - 2, group_wide ? GROUP_BATCHES_WIDE : GROUP_BATCHES) : 0;
    bool& zpass_pending = zpass_pending_;   // a queued batch counts ZPASS pixels
    auto hz_clear = [&] { cpu_parser.hazard.active = false; hz.clear(); };
    auto hz_mark = [&](uint32_t pa, uint64_t bytes, bool write = true) { hz.mark(pa, bytes, ram_bytes, write); };
    auto hz_overlaps = [&](uint32_t lo, uint32_t hi) { return hz.overlaps(lo, hi, ram_bytes); };
    // The RAM the batch just parsed writes on the GPU: its clears and its
    // surface stores (colour and zeta), each as every byte of rows [0, y1)
    // and columns [0, x1) at the surface's bytes per pixel, or the whole
    // swizzled surface: an upper bound of what surface.comp.glsl writes (and its
    // load reads).  And the RAM its draws read (textures, palettes, vertex
    // arrays: Nv2aTexCache::watch_sources, collected in hz_reads).  The
    // colour surface as written only when the batch's store may write it
    // (batch_may_write_color, as watch_draw_reads watches it): a depth-only
    // pass with its colour offset at 0 otherwise guards low RAM, which the
    // CPU then waits on for the whole render.  Or when the batch continued
    // a postponed store (PendingStore): its store then writes that batch's
    // pixels, up to extent (x1, y1), whose marks a completion in between
    // may have cleared.  As read when its load reads the colour from RAM.
    auto hz_mark_batch = [&](const uint32_t* host_state, uint32_t draws, bool color_read, uint32_t x1, uint32_t y1) {
        for (size_t i = 0; i + 1 < hz_reads.size(); i += 2) hz_mark(hz_reads[i], hz_reads[i + 1], false);
        hz_reads.clear();
        const PfifoControlBlock* hc = reinterpret_cast<const PfifoControlBlock*>(read_state() + GpuBufferLayout::CTL_OFFSET);
        // (Not 4 bytes per pixel for all: a 16-bit surface's bound ran into
        // the page after it, which every access then waited for.)
        auto surface = [&](uint32_t base, uint32_t pitch, uint32_t format, uint32_t bpp, uint32_t x1, uint32_t y1,
                           bool write = true) {
            uint64_t bytes;
            if (((format >> 8) & 0xFu) == 2u)
                bytes = uint64_t(bpp) << std::min(((format >> 16) & 0xFFu) + ((format >> 24) & 0xFFu), 40u);
            else
                bytes = (y1 ? uint64_t(y1 - 1) * pitch : 0) + uint64_t(x1) * bpp;
            hz_mark(base, bytes, write);
        };
        const uint32_t clears = std::min(hc->clear[0], PfifoControlBlock::CLEAR_SLOTS);
        for (uint32_t n = 0; n < clears; ++n) {
            const uint32_t* e = n == 0 ? hc->clear : hc->clear_list[n - 1];
            if (e[12] & 0xF0u) surface(e[4], e[5], e[6], nv2a_color_bpp(e[6]), e[9], e[10]);
            if (e[12] & 0x03u) surface(e[13], e[14] & 0xFFFFu, e[6], nv2a_zeta_bpp(e[14] >> 16), e[9], e[10]);
        }
        if (hc->dispatch[0] && hc->dispatch[1]) {
            const uint32_t* bs = hc->batch_surface;
            const bool chained = x1 != 0;
            x1 = std::max(x1, bs[3] + bs[5]);
            y1 = std::max(y1, bs[4] + bs[6]);
            const auto use = Nv2aHazardPages::color_use(batch_may_write_color(hc, host_state, draws, bs[2] & 0xFu), chained, color_read);
            if (use != Nv2aHazardPages::COLOR_NONE)
                surface(bs[0], bs[1], bs[2], nv2a_color_bpp(bs[2]), x1, y1, use == Nv2aHazardPages::COLOR_WRITE);
            if (hc->batch_zeta[3])
                surface(hc->batch_zeta[0], hc->batch_zeta[1], bs[2], nv2a_zeta_bpp(hc->batch_zeta[2]), x1, y1);
        }
    };
    // Whether a draw of the batch just parsed counts ZPASS pixels (the draw
    // fragment shader's atomic on the slot's CTL zpass_count).
    auto batch_counts_zpass = [&](uint32_t draws) {
        using nv2a_rec::EXT_TWO_SIDE_LIGHT;   // [1] SET_ZPASS_PIXEL_COUNT_ENABLE
        const uint8_t* rs = read_state();
        const GpuDrawCommand* cmds = reinterpret_cast<const GpuDrawCommand*>(rs + GpuBufferLayout::DRAW_CMD_OFFSET);
        const uint32_t* ext = reinterpret_cast<const uint32_t*>(rs + GpuBufferLayout::DRAW_EXT_OFFSET);
        for (uint32_t d = 0; d < draws; ++d) {
            if (!cmds[d].instance_count) continue;
            const uint32_t di = cmds[d].first_instance;
            // ([2]: the report list's, counted in the draw's own record)
            if (di >= GpuBufferLayout::MAX_DRAWS ||
                (ext[size_t(di) * GpuBufferLayout::DRAW_EXT_DWORDS + EXT_TWO_SIDE_LIGHT] & 6u) == 2u)
                return true;
        }
        return false;
    };

    double raster_ns = -1, parse_ns = -1, total_ns = -1;
    bool& raster_marked = raster_marked_;
    uint32_t& ts_base = ts_base_;   // the recording slot's first timestamp
    using Flight = RenderFlight;
    Flight (&flight)[SUBMIT_SLOTS] = flights_;
    uint32_t& next_slot = next_slot_;
    // (Nothing left in flight by the last render: as from a fresh start.)
    const bool leftover = [&] { for (const Flight& o : flight) if (o.busy) return true; return group_n != 0; }();
    if (!leftover) {
        next_slot = 0;
        for (uint64_t& v : slot_serial_) v = 0;
    }
    auto raster_done = [&] {
        if (!submit_ts_pool) return;
        vkCmdWriteTimestamp(cmd_render, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, submit_ts_pool, ts_base + 1);
        raster_marked = true;
    };
    // Slot s's submission finished: fold in its measurements.
    auto complete = [&](uint32_t s) {
        Flight& f = flight[s];
        if (!f.busy) return;
        // (A wait with a group open, see cmd_pre: its submission goes first, so the GPU has it meanwhile.)
        if (group_n && timeline.completed < sub_serial[s]) {
            uint64_t v = 0;
            if (vkGetSemaphoreCounterValue(device, timeline.sem, &v) == VK_SUCCESS && v >= sub_serial[s]) timeline.completed = v;
            else close_group();
        }
        f.busy = false;
        auto t_wait = profiler.now();
        const auto t_wait_host = host_perf_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        wait_slot(s);
        {
            bool any = false;
            for (const Flight& o : flight) any = any || o.busy;
            if (!any && !pend_store.active && !group_n) hz_clear();
        }
        if (host_perf_on)
            host_perf.add_wait(std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t_wait_host).count());
        profiler.add_cpu(Nv2aVkProfiler::SUBMIT_WAIT, t_wait);
        profiler.end_submit(s);
        raster_ns = parse_ns = total_ns = -1;
        double draw_ns = -1;   // (the raster part from its draws' start, see draw_stamp_query)
        uint64_t ts[3];
        const uint32_t b = s * TS_PER_SLOT;
        // (No WAIT_BIT: after the fence the results are there; after a
        // failed submit they never come, and the read returns VK_NOT_READY.)
        const VkQueryResultFlags qf = VK_QUERY_RESULT_64_BIT;
        if (submit_ts_pool &&
            vkGetQueryPoolResults(device, submit_ts_pool, b + 0, 1, 8, &ts[0], 8, qf) == VK_SUCCESS &&
            vkGetQueryPoolResults(device, submit_ts_pool, b + 2, 1, 8, &ts[2], 8, qf) == VK_SUCCESS) {
            total_ns = double((ts[2] - ts[0]) & submit_ts_mask) * submit_ns_per_tick;
            // (The statistics: from a group's cmd_pre, its pre-transforms included.)
            uint64_t tp = ts[0];
            if (f.pre) vkGetQueryPoolResults(device, submit_ts_pool, b + TS_PRE, 1, 8, &tp, 8, qf);
            const double span_ns = double((ts[2] - tp) & submit_ts_mask) * submit_ns_per_tick;
            host_perf.add_gpu(span_ns);
            s0_submit_gpu_ns[f.kind].add(uint64_t(span_ns));
            parse_ns = total_ns;   // (without a raster part: all of it)
            if (f.split && vkGetQueryPoolResults(device, submit_ts_pool, b + 1, 1, 8, &ts[1], 8, qf) == VK_SUCCESS) {
                raster_ns = double((ts[1] - ts[0]) & submit_ts_mask) * submit_ns_per_tick;
                parse_ns  = double((ts[2] - ts[1]) & submit_ts_mask) * submit_ns_per_tick;
                uint64_t t3;
                draw_ns = f.draw_stamped &&
                          vkGetQueryPoolResults(device, submit_ts_pool, b + 3, 1, 8, &t3, 8, qf) == VK_SUCCESS
                        ? double((ts[1] - t3) & submit_ts_mask) * submit_ns_per_tick : raster_ns;
            }
        }
        if (!f.taken) return;
        const DrawRange& r = f.range;
        if (trace && raster_ns > 2 * submit_target_ns)
            xlog::print(xlog::Level::trace, "[nv2a_vk]   raster part %.1f ms: draws %u+%u, list vertices %u (from %u, to %d), surface %ux%u\n",
                        raster_ns * 1e-6, r.first, r.count, f.taken, r.head, int(r.tail_end),
                        c->batch_surface[5], c->batch_surface[6]);
        // The time per list vertex: the highest seen, decaying slowly
        // (titles mix cheap batches with a few that cover the screen
        // many times over: Halo - Combat Evolved's first 5000 steps
        // have parts of ~60 list vertices that take 100 ms on an Intel
        // Xe).  (Pipelined: the next part is sized before this one's
        // measurement.)
        // XERMU_VK_CHUNK_FAST (default on): a batch's first part is timed
        // from its draws' start (timestamp 3, after the clear, load and
        // texture decode passes: a cost per batch, not per vertex), and a
        // part under an eighth of the target lets the estimate fall faster
        // (the chunk at most doubles per such part).  Before, the first
        // part's passes counted as its draws' cost: with a small chunk the
        // first part holds one short draw, so its time per vertex came out
        // high and kept the chunk small (Zapper in-game: batches of ~3 ms
        // GPU in ~4.5 submissions of ~0.5 ms, against a 50 ms target).  Only
        // a part of an eighth of the target or more raises the estimate, at
        // once (raster_cost_after).
        // XERMU_VK_CHUNK_FAST=0: the whole part's time, the 0.9 decay.
        if (raster_ns >= 0) {
            const double part_ns = chunk_fast && draw_ns >= 0 ? draw_ns : raster_ns;
            raster_ns_per_vertex = raster_cost_after(raster_ns_per_vertex, part_ns, f.taken, submit_target_ns, chunk_fast);
            raster_chunk = uint32_t(std::clamp(submit_target_ns / raster_ns_per_vertex, 6.0, double(RASTER_CHUNK_MAX)));
        }
    };
    // Every submission in flight, oldest first; then nothing on the GPU
    // uses the retired pipelines.  A postponed store first (PendingStore).
    std::function<void()> flush_store, group_close;
    // (An open group, see cmd_pre: whether more follows, from this render's
    // next parse (job_more) or another job, and the serial its submission will get.)
    bool job_more = false;
    auto group_more = [&] {
        return !gpu_fault::device_lost() && (job_more || (more_hook && more_hook(parsed_user))) &&
               mt_waits.load(std::memory_order_relaxed) == group_waits;
    };
    auto cur_serial = [&] { return timeline.submitted + (group_n ? 1u : 0u); };
    // (And a run that stopped at a trap (`status` 2), which resumes once the
    // CPU takes it: while the GPU still runs earlier submissions, its last
    // batches stay open for the next job's, if its end defers.  The RAM it
    // guards waits on the group's serial, and a wait from another thread
    // has the group submitted first: close_hook.)
    auto trap_hold = [&](uint32_t status) {
        if (!defer || status != 2 || !close_hook || mt_waits.load(std::memory_order_relaxed) != group_waits) return false;
        uint64_t v = 0;
        return vkGetSemaphoreCounterValue(device, timeline.sem, &v) == VK_SUCCESS && v < timeline.submitted;
    };
    auto drain = [&] {
        if (pend_store.active) flush_store();
        group_close();
        for (uint32_t k = 0; k < SUBMIT_SLOTS; ++k) complete((next_slot + k) % SUBMIT_SLOTS);
        fs_collect();
    };
    auto any_busy = [&] {
        for (const Flight& o : flight) if (o.busy) return true;
        return group_n != 0;
    };
    // Every submission up to `serial` (a state slot's last), oldest first.
    auto complete_to = [&](uint64_t serial) {
        if (group_n && serial > timeline.submitted) group_close();
        bool waited = false;
        const uint32_t first = next_slot;   // (complete() may close a group, which moves next_slot)
        for (uint32_t k = 0; k < SUBMIT_SLOTS; ++k) {
            const uint32_t s = (first + k) % SUBMIT_SLOTS;
            if (flight[s].busy && sub_serial[s] <= serial) { complete(s); waited = true; }
        }
        return waited;
    };
    // The end of a submission: its commands closed and queued.
    auto finish = [&](uint32_t s, uint32_t slots, bool wait, uint32_t taken, const DrawRange* range) {
        const auto t_measure = measure_gpu ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const bool split = raster_marked;
        end_submission(s, s0_kind, taken, range);
        // (Auto's GPU measurement times whole submissions: unpipelined.)
        if (wait || submit_depth < 2 || measure_gpu) {
            // (A GPU parse in it: the CPU reads its result.)
            const bool parsed = !cpu_pusher && (s0_kind == NS_GPU_PARSE || s0_kind == NS_GPU_BATCHED ||
                                                (s0_kind == NS_BATCH_LAST && slots > 1));
            s0_cause = measure_gpu ? NW_AUTO_MEASURE : parsed ? NW_GPU_PARSE : NW_BATCH_END;
            drain();
        } else {
            raster_ns = parse_ns = total_ns = -1;
            return;
        }
        const double wall_ns = measure_gpu ? std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t_measure).count() : 0.0;
        // Auto's GPU parse cost (see pusher_mode): the parse part of a
        // submission with raster passes, a parse-only submission whole
        // (without timestamps: the whole submission either way).
        if (measure_gpu) gpu_parse_cost_ns += split && parse_ns >= 0 ? parse_ns : wall_ns;
    };
    // (`member`: a batch in one part whose pre-transform may run ahead of
    // the passes before it; its submission stays open while more follows.)
    auto submission = [&](uint32_t slots, auto&& record, bool wait = true, uint32_t taken = 0,
                          const DrawRange* range = nullptr, bool member = false) {
        const uint32_t s = next_slot;
        const bool append = group_n != 0;
        if (!append) group_waits = mt_waits.load(std::memory_order_relaxed);
        const bool stay = member && !wait && group_n + 1 < group_max && (group_more() || trap_hold(c->status));
        if (!append) {
            s0_cause = NW_CMD_SLOT;
            complete(s);   // the slot's previous submission (the oldest)
            cmd_render = cmd_slots[s];
            frame_fence = slot_fences[s];
            ts_base = s * TS_PER_SLOT;
            vkResetCommandBuffer(cmd_render, 0);
            vkBeginCommandBuffer(cmd_render, &bi);
            group_pre = stay;
            group_iters = 0;
            vxf_pending.clear();
            if (group_pre) {
                vkResetCommandBuffer(cmd_pre[s], 0);
                vkBeginCommandBuffer(cmd_pre[s], &bi);
                if (submit_ts_pool) {
                    vkCmdResetQueryPool(cmd_pre[s], submit_ts_pool, ts_base + TS_PRE, 1);
                    vkCmdWriteTimestamp(cmd_pre[s], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, submit_ts_pool, ts_base + TS_PRE);
                }
            }
            if (submit_ts_pool) {
                vkCmdResetQueryPool(cmd_render, submit_ts_pool, ts_base, TS_PRE);
                vkCmdWriteTimestamp(cmd_render, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, submit_ts_pool, ts_base + 0);
            }
            raster_marked = false;
            draw_stamped = false;
            c->loop_budget = loop_budget();
            profiler.begin_submit(group_pre ? cmd_pre[s] : cmd_render, group_pre ? ITERATIONS_PER_SUBMIT : slots, s);
            if (group_pre) {
                barrier_all(cmd_pre[s]);   // host writes → GPU
                profiler.mark_pre(cmd_pre[s], 0);
            }
        }
        barrier_all(cmd_render);   // host writes → GPU
        rec_iter = group_n;
        cmd_vxf = group_pre && member ? cmd_pre[s] : VK_NULL_HANDLE;
        vxf_keep = append;
        record();
        cmd_vxf = VK_NULL_HANDLE;
        vxf_keep = false;
        if (stay) { ++group_n; return; }
        finish(s, slots, wait, taken, range);
    };
    group_close = [&] { close_group(); };
    // The postponed store in a submission of its own.
    flush_store = [&] {
        s0_kind = NS_BATCH_LAST;
        submission(0, [&] { profiler.span(cmd_render, Nv2aVkProfiler::STORE, [&] { record_pending_store(cmd_render); }); }, false);
        own_release(timeline.submitted);
    };
    // After a submission whose parse took parse_ns: the next dispatches'
    // loop budget (halved while a dispatch runs over the target, doubled
    // again up to the maximum while they stay well under it).
    auto adapt_parse = [&] {
        if (parse_ns < 0) return;
        if (parse_ns > submit_target_ns) parse_budget = std::max(parse_budget / 2, PARSE_BUDGET_MIN);
        else if (parse_ns < submit_target_ns / 4) parse_budget = std::min(parse_budget * 2, PARSE_BUDGET_MAX);
    };
    // The vertex arena of the batch just parsed (CPU parser, nv2a_vertex_arena.hpp),
    // in the current slot: its draws' vertex arrays copied from guest RAM now,
    // except where GPU passes queued (hz.pages) or of this batch (its clears,
    // its surfaces) may write them.  Returns whether the batch has an arena
    // (arena_masks: its masks); else its masks are all 0.
    // (Whether GPU passes queued, or the batch's own clears and surfaces,
    // may write guest RAM [lo, hi): arena_fill's marks.)
    bool arena_own = false;
    uint32_t arena_refused = 0;   // (ranges left on guest RAM: GPU passes may write them)
    auto arena_writes = [&](uint32_t lo, uint32_t hi) {
        if (hz_overlaps(lo, hi)) { ++arena_refused; return true; }
        if (!arena_own || hi <= lo) return false;
        const uint32_t pages = ram_bytes >> 12;
        for (uint32_t p = lo >> 12; p <= (hi - 1) >> 12 && p < pages; ++p)
            if ((arena_wr_pages[p >> 3] >> (p & 7)) & 1u) { ++arena_refused; return true; }
        return false;
    };
    auto arena_fill = [&](const uint32_t* host_state, uint32_t draws) -> bool {
        uint32_t* arena = arena_of(state_slot);
        arena_want = std::min(arena_want, std::max(ram_bytes / 4, Nv2aVertexArena::MIN_DATA_DWORDS));
        if (!vertex_arena_on || ram_mirror || !guest_ram || !ram_bytes || !arena_ensure(state_slot)) {
            if (arena_masks_set) Nv2aVertexArena::clear_masks(arena);
            return false;
        }
        const PfifoControlBlock* hc = reinterpret_cast<const PfifoControlBlock*>(read_state() + GpuBufferLayout::CTL_OFFSET);
        const uint32_t pages = ram_bytes >> 12;
        if (arena_wr_pages.size() != size_t(pages) / 8 + 1) arena_wr_pages.assign(size_t(pages) / 8 + 1, 0);
        else std::fill(arena_wr_pages.begin(), arena_wr_pages.end(), uint8_t(0));
        bool& own = arena_own;
        own = false;
        // (As hz_mark_batch: the batch's clears and surfaces, upper bounds.)
        auto mark = [&](uint32_t pa, uint64_t bytes) {
            if (!bytes) return;
            const uint64_t n = std::min<uint64_t>(((pa & 0xFFFu) + bytes + 0xFFFu) >> 12, pages);
            uint32_t p = (pa & (ram_bytes - 1)) >> 12;
            for (uint64_t i = 0; i < n; ++i, p = (p + 1) & (pages - 1)) arena_wr_pages[p >> 3] |= uint8_t(1u << (p & 7));
            own = true;
        };
        auto surface = [&](uint32_t base, uint32_t pitch, uint32_t format, uint32_t x1, uint32_t y1) {
            uint64_t bytes;
            if (((format >> 8) & 0xFu) == 2u)
                bytes = 4ull << std::min(((format >> 16) & 0xFFu) + ((format >> 24) & 0xFFu), 40u);
            else
                bytes = (y1 ? uint64_t(y1 - 1) * pitch : 0) + uint64_t(x1) * 4;
            mark(base, bytes);
        };
        const uint32_t clears = std::min(hc->clear[0], PfifoControlBlock::CLEAR_SLOTS);
        for (uint32_t n = 0; n < clears; ++n) {
            const uint32_t* e = n == 0 ? hc->clear : hc->clear_list[n - 1];
            if (e[12] & 0xF0u) surface(e[4], e[5], e[6], e[9], e[10]);
            if (e[12] & 0x03u) surface(e[13], e[14] & 0xFFFFu, e[6], e[9], e[10]);
        }
        if (hc->dispatch[0] && hc->dispatch[1]) {
            const uint32_t* bs = hc->batch_surface;
            surface(bs[0], bs[1], bs[2], bs[3] + bs[5], bs[4] + bs[6]);
            if (hc->batch_zeta[3]) surface(hc->batch_zeta[0], hc->batch_zeta[1], bs[2], bs[3] + bs[5], bs[4] + bs[6]);
        }
        const ArenaData& data = arena_data[state_slot];
        // (The copied pages' snapshot reserve left at the end: Nv2aTexCache::cow.)
        const uint32_t keep = texcache.cow.ok.load(std::memory_order_relaxed) ? Nv2aTexCache::RESERVE_SNAP_DW : 0u;
        // A batch whose copies do not fit gets a larger arena at once and
        // is filled again.  What a fill leaves on guest RAM for want of
        // room is read when the GPU runs the draw, and the kick's snapshot
        // left those pages unwatched: a store after the kick would be drawn
        // (High_vertex_count LongPrimitives-inlineelements on a Windows
        // host: the strip drawn from the vertices of the fan after it).
        uint32_t used;
        for (;;) {
            const Nv2aVertexArena::Stats before = arena_stats;
            const uint32_t refused = arena_refused, had = data.dwords;
            used = Nv2aVertexArena::fill(arena, data.ptr, data.dwords - keep, host_state, draws, guest_ram, ram_bytes,
                                         arena_writes, arena_stats, arena_masks, arena_snap);
            if (arena_stats.attrs_full == before.attrs_full || arena_grow_failed || arena_want >= ram_bytes / 4) break;
            arena_want *= 2;
            if (!arena_ensure(state_slot) || data.dwords == had) break;
            arena_stats = before;   // (the fill again counts the batch once)
            arena_refused = refused;
        }
        arena_masks_set = true;
        // The texture decodes' source snapshots after the vertex data.
        if (snapshots_on) {
            texcache.snap.data = data.ptr;
            texcache.snap.used = used;
            texcache.snap.cap = data.dwords;
            texcache.snap.user = &arena_writes;
            texcache.snap.gpu_writes = [](void* u, uint32_t lo, uint32_t hi) {
                return (*static_cast<decltype(arena_writes)*>(u))(lo, hi);
            };
        }
        return true;
    };
    // The raster passes of the batch just parsed (`draws` draws, CPU-known),
    // in submissions of about raster_chunk list vertices, adapted to the
    // measured time per vertex; a draw of more than RASTER_SPLIT times that
    // is drawn in parts of a multiple of six list vertices (whole
    // triangles, line and point quads).  `last(slot)` records more into the last submission (the next
    // parse, when pipelined) and returns its slot count (slot ~0u: only the
    // count).
    auto raster_parts = [&](uint32_t draws, auto&& last) {
        const uint8_t* rs = read_state();
        const GpuDrawCommand* cmds = reinterpret_cast<const GpuDrawCommand*>(rs + GpuBufferLayout::DRAW_CMD_OFFSET);
        uint32_t d = 0, v = 0;   // where the next part starts: draw, list vertex
        if (!cpu_pusher) {   // (the GPU parse's RAM writes, read back)
            texcache.consume_dirty(c->dirty, c->dirty_count, PfifoControlBlock::MAX_DIRTY, false);
            surface_resident_writes(c, surf_dirty_seen);
            surf_dirty_seen = c->dirty_count;
        }
        const uint32_t* host_state = reinterpret_cast<const uint32_t*>(rs);
        texcache.snap = {};   // (arena_fill() sets it)
        const uint64_t full0 = arena_stats.attrs_full, snap_full0 = texcache.stats.snapshot_full;
        arena_refused = 0;
        const bool arena = cpu_pusher && arena_fill(host_state, draws);
        // Whether the batch's pre-transform may run ahead of the passes
        // recorded before it (see cmd_pre): it reads no guest RAM those
        // may write, the batch's own clears and loads included.
        const bool ahead_ok = group_max && arena && arena_refused == 0;
        if (group_n && (!ahead_ok || mt_waits.load(std::memory_order_relaxed) != group_waits || vxf_next > uint64_t(VXF_HEADERS) * VXF_HEADER_DWORDS + uint64_t(vxf_records) * VXF_RECORD_DWORDS / 8))
            group_close();
        if (!arena && arena_snap && !arena_snap->spans.empty()) ++arena_stats.snap_hazard;   // (all on RAM)
        const uint32_t* masks = arena ? arena_masks : nullptr;
        texcache.surf = { &Nv2aVkRenderer::surface_source, &Nv2aVkRenderer::surface_image, this };
        {
            uint32_t key[Nv2aSurfacePool::KEY_DW], lo[2], hi[2];
            surface_key(c, key, lo, hi);
            surf_target = surf_pool.find(key);
            surf_sampled = 0;
        }
        texcache.prepare_batch(host_state, draws, guest_ram, ram_bytes);
        texcache.snap = {};
        // Copies that did not fit: the next batches get twice the arena.
        if (arena && (arena_stats.attrs_full != full0 || texcache.stats.snapshot_full != snap_full0)) {
            ++arena_full_batches;
            if (arena_data[state_slot].dwords == arena_want && arena_want < ram_bytes / 4) arena_want *= 2;
        }
        stage_sets_trim();
        hz_reads.clear();
        size_t own_reads = 0;   // (hz_reads: the batch's own surfaces first, when watched)
        if (slotted && !watch_draw_reads)   // (the read ranges only: hooks.gpu_read)
            texcache.watch_sources(host_state, draws, ram_bytes, 0, 0, 0, 0, false, masks);
        if (watch_draw_reads) {
            // The surfaces the batch loads / stores (the parse's batch_surface
            // and batch_zeta records): a CPU store there while the batch is
            // queued runs it first (watch_sources).
            const uint32_t sfmt = c->batch_surface[2], cf = sfmt & 0xFu;
            const uint32_t sw = c->batch_surface[5], sh = c->batch_surface[6];
            const uint32_t spitch = c->batch_surface[1];
            uint32_t color_pa = 0, color_bytes = 0, zeta_pa = 0, zeta_bytes = 0;
            if (sw && sh && spitch && cf >= 1u && cf <= 0xAu && batch_may_write_color(c, host_state, draws, cf)) {
                const uint32_t bpp = nv2a_color_bpp(cf);
                color_pa = c->batch_surface[0];
                color_bytes = ((sfmt >> 8) & 0xFu) == 2u ? sw * sh * bpp : (sh - 1u) * spitch + sw * bpp;
            }
            if (c->batch_zeta[3]) {
                const uint32_t bpp = nv2a_zeta_bpp(c->batch_zeta[2]);
                zeta_pa = c->batch_zeta[0];
                zeta_bytes = ((sfmt >> 8) & 0xFu) == 2u ? sw * sh * bpp : (sh - 1u) * c->batch_zeta[1] + sw * bpp;
            }
            texcache.vtx_snap = arena_snap;
            texcache.watch_sources(host_state, draws, ram_bytes,
                                   color_pa, color_bytes, zeta_pa, zeta_bytes, true, masks);
            texcache.vtx_snap = nullptr;
            own_reads = (color_bytes ? 2 : 0) + (zeta_bytes ? 2 : 0);
        }
        // Whether the batch's draws read RAM of pool entry k (its textures,
        // palettes, vertex arrays left on RAM).
        auto reads_entry = [&](uint32_t k) {
            const auto& x = surf_pool.e[k];
            for (size_t i = own_reads; i + 1 < hz_reads.size(); i += 2) {
                const uint64_t lo = hz_reads[i], hi = lo + hz_reads[i + 1];
                for (int part = 0; part < 2; ++part)
                    if (lo < x.hi[part] && x.lo[part] < hi) return true;
            }
            return false;
        };
        color_untouched = batch_color_untouched(c, host_state, draws);
        bool color_read = false;              // (the load reads the colour from RAM)
        uint32_t chain_x1 = 0, chain_y1 = 0;  // (a continued store's extent)
        do {
            DrawRange r;
            r.first = d;
            r.head = v;
            uint32_t left = raster_chunk, taken = 0;
            while (d < draws) {
                const uint32_t rest = cmds[d].vertex_count - std::min(v, cmds[d].vertex_count);
                if (rest <= left) { left -= rest; taken += rest; ++d; v = 0; if (!left) break; continue; }
                // A draw that does not fit starts the next part, and is
                // drawn in parts only when it would take more than
                // RASTER_SPLIT times the target: on an Intel Xe each raster
                // part costs extra GPU time (Halo - Combat Evolved with every
                // long draw split: 36 -> 46 ns per fragment).
                if (taken) break;
                if (rest <= raster_chunk * RASTER_SPLIT) { taken = rest; ++d; v = 0; break; }
                const uint32_t take = std::max(6u, raster_chunk / 6 * 6);
                taken = take;
                v += take;
                r.tail_end = v;
                break;
            }
            r.count = d - r.first + (r.tail_end != ~0u ? 1 : 0);
            const bool load = r.first == 0 && r.head == 0, store = d >= draws;
            load_resident = load && surface_resident(c);
            color_read = color_read || (load && !load_resident && !(load_skip & 1u));
            if (load && !load_resident) texcache.surface_reloaded(surf_cur);
            // A postponed store (PendingStore): this batch continues it on
            // its resident entry when it clears nothing and reads none of
            // the entry's RAM; else it is recorded before this batch.  This
            // batch's store is postponed in turn on an exact format.
            const PendingStore pend = pend_store;
            // (Both with zeta or both without: a batch without shares its entry, surface_key().)
            // (One clip rectangle holds the other: the store writes the larger,
            // a larger earlier one when this batch's store is postponed too.)
            const bool postpone = store && slotted && render_scale <= 1 && surf_pool.e[surf_cur].valid() &&
                                  surface_color_exact(NV_GET(c->batch_surface[2], NV097_SET_SURFACE_FORMAT_COLOR));
            const uint32_t* clip = Nv2aSurfacePool::chain_clip(pend.clip, c->batch_surface + 3, postpone);
            const bool chain = load && pend.active && load_resident && !color_stale && surf_cur == pend.entry && c->clear[0] == 0 &&
                               pend.zeta == c->batch_zeta[3] && clip && !reads_entry(pend.entry);
            if (!chain) clip = c->batch_surface + 3;
            const bool flush = load && pend.active && !chain;
            if (chain) {
                pend_store.active = false;
                chain_x1 = std::max(chain_x1, clip[0] + clip[2]);
                chain_y1 = std::max(chain_y1, clip[1] + clip[3]);
            }
            // The last part waits for all of the batch's parts (see
            // submission); with state slots it does not (see slotted).
            s0_kind = store ? NS_BATCH_LAST : NS_RASTER_PART;
            submission(store ? 1 + last(~0u) : 1, [&] {
                draw_stamp_query = chunk_fast && load && submit_ts_pool && rec_iter == 0 ? ts_base + 3 : ~0u;
                if (flush) profiler.span(cmd_render, Nv2aVkProfiler::STORE, [&] { record_pending_store(cmd_render); });
                rows_from_slot = chain ? pend.slot : ~0u;
                record_iteration(cmd_render, rec_iter, false, true, &r, load, store && !postpone);
                if (store) record_zpass_copies(cmd_render, draws);
                group_iters = rec_iter + 1;
                rows_from_slot = ~0u;
                if (postpone) profiler.span(cmd_render, Nv2aVkProfiler::SAVE, [&] { record_save(cmd_render, clip == pend.clip ? clip : nullptr); });
                raster_done();
                if (store) last(1u);
            }, store && !slotted, taken, &r, ahead_ok && load && store);
            if (flush) own_release(cur_serial());
            slot_stats.stores_chained += chain;
            slot_stats.owned_chained += chain && owned;
            if (postpone) {
                pend_store = { true, save_slot, surf_cur, clip[1] + clip[3], c->batch_zeta[3], { clip[0], clip[1], clip[2], clip[3] } };
                ++slot_stats.stores_postponed;
            }
            if (store && !pend_store.active) own_release(cur_serial());   // (chained, then stored)
            if (store && last(~0u)) adapt_parse();   // (when it parsed)
        } while (d < draws && !gpu_fault::device_lost());
        if (gpu_fault::device_lost()) { surf_pool.invalidate_all(); pend_store.active = false; own_release(timeline.submitted); }
        if (!slotted || gpu_fault::device_lost()) {
            s0_cause = NW_BATCH_END;
            drain();   // (a lost device ends the loop early)
        } else if (any_busy() || pend_store.active) {
            // Queued: what later parses and texture hashes must wait for.
            hz_mark_batch(host_state, draws, color_read, chain_x1, chain_y1);
            if (batch_counts_zpass(draws)) zpass_pending = true;
            cpu_parser.hazard.active = true;
        }
        texcache.end_batch();
    };
    // After a parse: the batch's draw count if its raster passes have
    // anything to do (a clear, surface passes, draws), else ~0u.
    auto raster_work = [&]() -> uint32_t {
        if (!raster || (c->clear[0] == 0 && !(c->dispatch[0] && c->dispatch[1]) && c->draw_count == 0))
            return ~0u;
        return std::min(c->draw_count, GpuBufferLayout::MAX_DRAWS);
    };
    auto trace_submit = [&](uint32_t submit) {
        if (trace)
            xlog::print(xlog::Level::trace, "[nv2a_vk]   submit %u: get=0x%08X partial=%08X/%u status=%u draws=%u methods=%u batch=%u\n",
                        submit, c->dma_get, c->partial_method, c->partial_count, c->status,
                        c->stat_draws, c->stat_methods, c->stat_batches);
    };

    // (What the last render left in flight, when this one does not keep it
    // so: its bookkeeping; the GPU is done with it, see wait_gpu_idle_mt.)
    if ((leftover || pend_store.active) && !(slotted && defer)) { s0_cause = NW_RENDER_END; drain(); }
    // The report list (Nv2aCpuPusher::ZpassList), once the CPU parser is
    // chosen, with state slots and the lag model's fence log; it stays on.
    if (slotted && cpu_parser.fence_log && zq_ring && timeline.sem &&
        (pusher_mode == PusherMode::Cpu || choice.phase == PusherChoice::Decided))
        cpu_parser.zq.on = true;
    if (cpu_pusher) {
        // The CPU parses one batch (one dispatch's worth: the loop budget
        // is off), then the GPU runs its raster passes, if any.  With one
        // state slot the CPU waits for them before it parses on (the passes
        // read the state buffer areas the next parse writes); with more the
        // next parse goes into the next slot meanwhile (see slotted).
        uint32_t parses = 0;
        // State slots: the host copy invalid (power-on, the GPU parser ran):
        // the first dispatch takes slot 0 whole, so is every block of the
        // others stale.  (Between renders slot 0 is the current one.)
        if (state_slots > 1 && !cpu_parser.host_state()) slot_sync.all_stale(state_slot);
        uint64_t (&slot_serial)[MAX_STATE_SLOTS] = slot_serial_;   // each state slot's last submission
        // The waits the parse and the texture cache may need (see slotted).
        auto parser_drain = [&](bool write) {
            ++(write ? slot_stats.drain_ram_write : slot_stats.drain_ram_read);
            s0_cause = write ? NW_HZ_RAM_WRITE : NW_HZ_RAM_READ;
            drain();
        };
        auto tc_ram = [&](uint32_t lo, uint32_t hi) {
            const bool stored = cpu_parser.hazard.active && hz_overlaps(lo, hi);
            if (stored) ++slot_stats.texcache_hash_skips;
            return stored;
        };
        auto tc_images = [&] {
            if (any_busy()) { ++slot_stats.drain_texcache_images; s0_cause = NW_TEX_IMAGES; drain(); }
        };
        auto tc_read = [&](uint32_t pa, uint32_t size) { hz_reads.push_back(pa); hz_reads.push_back(size); };
        struct HookCtx {
            decltype(tc_ram)* ram; decltype(tc_images)* images; decltype(tc_read)* read;
        } hook_ctx{ &tc_ram, &tc_images, &tc_read };
        using Ctx = HookCtx;
        if (slotted) {
            cpu_parser.hazard = {};
            cpu_parser.hazard.pages = hz.pages.data();
            cpu_parser.hazard.read_pages = hz.read_pages.data();
            cpu_parser.hazard.user = &parser_drain;
            cpu_parser.hazard.drain = [](void* u, bool write) { (*static_cast<decltype(parser_drain)*>(u))(write); };
            texcache.hooks.user = &hook_ctx;
            texcache.hooks.ram_written = [](void* u, uint32_t lo, uint32_t hi) { return (*static_cast<Ctx*>(u)->ram)(lo, hi); };
            texcache.hooks.images = [](void* u) { (*static_cast<Ctx*>(u)->images)(); };
            texcache.hooks.gpu_read = [](void* u, uint32_t pa, uint32_t size) { (*static_cast<Ctx*>(u)->read)(pa, size); };
            texcache.slots_active = true;
            // (Batches a deferred render end left queued: what they write.)
            cpu_parser.hazard.active = hz.marked && (any_busy() || pend_store.active);
        }
        // The next state slot: its last batch done, its stale blocks from
        // the host copy, the control fields others write from the current
        // slot (after the GPU's zpass count, when a queued batch counts).
        auto switch_slot = [&](uint32_t b) {
            if (zpass_pending) { ++slot_stats.drain_zpass; s0_cause = NW_ZPASS; drain(); zpass_pending = false; }
            s0_cause = NW_STATE_SLOT;
            if (complete_to(slot_serial[b])) ++slot_stats.drain_slot_reuse;
            if (cost_counts) cost_harvest();   // (its records, before the slot is written)
            slot_sync.sync(b, cpu_parser.host_state());
            slot_sync.copy_ranges(state_slot, b, cpu_parser.refresh, cpu_parser.refresh_n);
            use_state_slot(b);
            c = ctl();
        };
        while (c->status == 1 && parses < MAX_ITERATIONS && !gpu_fault::device_lost()) {
            if (wb_wanted.load(std::memory_order_relaxed) && wb_wanted.exchange(false, std::memory_order_relaxed)) {   // (another thread waits for it)
                if (owned) { ++slot_stats.owned_asked; flush_store(); }
                if (wb_served) wb_served(wb_user);
            }
            if (slotted && parses > 0 && cpu_parser.host_state()) {
                switch_slot((state_slot + 1) % state_slots);
                ++slot_stats.batches;
                if (any_busy()) ++slot_stats.overlapped;
            }
            c->loop_budget = 0;
            if (cost_counts) cost_harvest();   // (one slot: the batch before is done)
            auto t_parse = profiler.now();
            const auto t_measure = measure_cpu ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const size_t fence0 = cpu_parser.fence_log ? cpu_parser.fence_log->size() : 0;
            // Copy mode: the parser reads the mirror, as the GPU passes do
            // (it holds what they wrote this render), and its RAM writes go
            // to the mirror and to guest RAM.
            cpu_parser.vertex_snap = arena_snap;
            if (ram_mirror)
                cpu_parser.dispatch(static_cast<uint32_t*>(state_ptr), ram_mirror, ram_bytes, frame_id, guest_ram);
            else
                cpu_parser.dispatch(static_cast<uint32_t*>(state_ptr), guest_ram, ram_bytes, frame_id);
            surface_resident_writes(ctl(), 0);
            profiler.add_cpu(Nv2aVkProfiler::CPU_PARSE, t_parse);
            if (state_slots > 1) slot_sync.wrote(state_slot, cpu_parser.written);
            if (measure_cpu)
                choice.cost_ns[0] += std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t_measure).count();
            // The RAM it wrote, for the texture cache.  (Imported RAM: no
            // copy-back needs the list, which then restarts per parse.)
            if (texcache.enabled) {
                texcache.consume_dirty(c->dirty, c->dirty_count, PfifoControlBlock::MAX_DIRTY, !ram_mirror);
                if (!ram_mirror) c->dirty_count = 0;
            }
            ++parses;
            const uint32_t draws = raster_work();
            s0_parsed(draws != ~0u);
            if (draws != ~0u) {
                job_more = c->status == 1 && parses < MAX_ITERATIONS;
                raster_parts(draws, [](uint32_t) { return 0u; });
                job_more = false;
                if (cost_counts && cpu_parser.fence_log && draws) {
                    std::lock_guard<std::mutex> g(cost_m);
                    Nv2aCostBatch& b = cost_batches.emplace_back();
                    b.serial = cur_serial(); b.slot = state_slot; b.draws = draws;
                    b.fence0 = fence0; b.fence1 = cpu_parser.fence_log->size();
                }
            }
            if (slotted) slot_serial[state_slot] = cur_serial();
            trace_submit(parses - 1);
        }
        const uint32_t end_status = c->status;   // (the run's end: 2 a trap)
        // (The render thread: the run's batches are parsed and their vertex
        // arrays copied; what follows waits for the GPU.)
        if (parsed_hook && c->status != 1 && !wb_only)
            parsed_hook(parsed_user, cpu_parser.host_state() && !draw_open(cpu_parser.host_state()));
        // (The run's last render: its results, for the render thread.)
        auto ready = [&] {
            if (!ready_hook || c->status == 1 || wb_only) return;
            regs_from_ctl(regs, c);
            ready_hook(parsed_user, regs);
        };
        if (slotted) {
            // All done; slot 0 the current one again, up to date.  Deferred
            // (defer): the queued work stays in flight, the RAM it writes
            // guarded (unless refused), and the next state slot becomes the
            // current one, as between two batches of a render: switch_slot
            // waits for that slot's last batch (and a pending occlusion
            // count), so the current slot is never in flight between renders.
            // The pending store stays pending across the deferred end, its
            // entry owned (own_take), unless a thread asked for it, the render
            // ends at a flip, or the next
            // scanout reads it.  The owned pages first, then the others
            // with the serial (a window between would let an access wait
            // for the serial and read RAM without the store).
            bool deferred = false;
            const bool asked = wb_wanted.load(std::memory_order_relaxed) && wb_wanted.exchange(false, std::memory_order_relaxed);
            const bool can_defer = defer && !gpu_fault::device_lost() && cpu_parser.host_state();
            const bool own = can_defer && pend_store.active && !wb_only && !asked &&
                             nv2a_batch_end_of(c->status, c->stat_s0[7]) != NB_FLIP_STALL &&
                             !scanout_overlaps(pend_store.entry) && own_take();
            if (pend_store.active && !own) flush_store();
            if (asked && wb_served) wb_served(wb_user);
            if (can_defer && (any_busy() || own)) {
                const bool guarded = hz.guard_fresh(own ? own_bits.data() : nullptr, own_lo, own_hi,
                    [&](const uint8_t* bits, uint32_t pages, uint32_t first) { return guard_writes(guard_user, bits, pages, cur_serial(), first); });
                if (guarded) {
                    if (hz.marked && note_reads)
                        note_reads(guard_user, hz.read_pages.data(), hz.hi, cur_serial(), hz.lo);
                    gpu_deferred_serial.store(cur_serial(), std::memory_order_release);
                    deferred = true;
                    ++defer_stats.deferred;
                    ready();
                    switch_slot((state_slot + 1) % state_slots);
                } else {
                    ++defer_stats.refused;
                }
            }
            if (!deferred) {
                s0_cause = NW_RENDER_END;
                drain();
                if (cost_counts) cost_harvest();   // (before slot 0 is written)
                zpass_pending = false;
                if (defer) ++defer_stats.drained;
            }
            if (!deferred) {
                if (cpu_parser.host_state()) {
                    slot_sync.sync(0, cpu_parser.host_state());
                    slot_sync.copy_ranges(state_slot, 0, cpu_parser.refresh, cpu_parser.refresh_n);
                }
                use_state_slot(0);
                c = ctl();
                ready();
            }
            cpu_parser.hazard = {};
            texcache.hooks = {};
            texcache.slots_active = false;
            if (!deferred) hz_clear();
            // (No batch follows the open group's: its submission goes now,
            // but at a deferred end at a trap, see trap_hold.)
            if (group_n && (zq_rec_end != zq_pub_end || (!group_more() && !(deferred && trap_hold(end_status))))) group_close();
        }
    } else if (pipelined_raster && raster) {
        // Every iteration with the CPU-known draw count (see
        // pipelined_raster): submission k records the raster passes of the
        // batch parsed by submission k-1, with the draw count read back
        // after its fence, then the next parse.  The GPU runs the passes in
        // the same order as below; a render ends with a raster-only
        // submission when its last batch has anything to draw.  As many
        // parses per render as the batched path below.
        uint32_t pending = ~0u, parses = 0, submit = 0;
        while (((c->status == 1 && parses < MAX_ITERATIONS) || pending != ~0u) && !gpu_fault::device_lost()) {
            const bool parse = c->status == 1 && parses < MAX_ITERATIONS;
            const uint32_t draws = pending;
            // The next parse goes into the submission of the last part.
            auto next_parse = [&](uint32_t slot) -> uint32_t {
                if (parse && slot != ~0u) record_iteration(cmd_render, slot, true, false);
                return parse ? 1u : 0u;
            };
            if (draws != ~0u) {
                raster_parts(draws, next_parse);
            } else {
                s0_kind = NS_GPU_PARSE;
                submission(1, [&] { next_parse(0); });
                adapt_parse();
            }
            parses += parse;
            pending = parse ? raster_work() : ~0u;
            if (parse) s0_parsed(pending != ~0u);
            trace_submit(submit++);
        }
    } else {
        // Iterations per submission: 1, 2, 4, then ITERATIONS_PER_SUBMIT,
        // while the submissions stay well within the time budget.  Most
        // renders need one (a title polling DMA_GET while the pusher
        // waits in a flip stall, or with a few methods pending), and an
        // iteration with nothing to do still costs its passes (about 1.5 ms
        // on an Intel Xe).
        //
        // A single iteration parses only.  The CPU then reads what the
        // batch needs and records the raster passes in further submissions
        // only if there is anything to do, with the draw count it read
        // (split over submissions, see raster_parts).  A render with
        // nothing to draw (a title polling the GPU, fences) then costs one
        // parse pass.  Several iterations in one submission draw the GPU's
        // counts: those are not split, so a submission over the target
        // goes back to one iteration.
        uint32_t iterations = 1, parses = 0;
        for (uint32_t submit = 0; parses < MAX_ITERATIONS && c->status == 1 && !gpu_fault::device_lost(); ++submit) {
            const bool split = iterations == 1;
            c->clear_slots = split ? PfifoControlBlock::CLEAR_SLOTS : 1;
            const uint32_t n = std::min(iterations, MAX_ITERATIONS - parses);
            s0_kind = split ? NS_GPU_PARSE : NS_GPU_BATCHED;
            submission(n, [&] {
                for (uint32_t i = 0; i < n; ++i)
                    record_iteration(cmd_render, i, true, !split);
            });
            parses += n;
            double longest = total_ns;
            if (!split) s0_parsed(true);   // (the last of the n)
            if (split) {
                adapt_parse();
                s0_parsed(raster_work() != ~0u);
                if (const uint32_t draws = raster_work(); draws != ~0u) {
                    raster_parts(draws, [](uint32_t) { return 0u; });
                    longest = std::max(longest, total_ns);
                }
            }
            if (longest > submit_target_ns) iterations = 1;
            else if (longest < submit_target_ns / 2) iterations = std::min(iterations * 2, ITERATIONS_PER_SUBMIT);
            trace_submit(submit);
        }
        // The last batch's report list (pushbuf_parse.glsl zpass_resolve):
        // its values in RAM before the render ends.
        if (c->zq_count != 0 && !gpu_fault::device_lost()) {
            c->zq_resolve = 1;
            s0_kind = NS_GPU_PARSE;
            submission(1, [&] { record_iteration(cmd_render, 0, true, false); });
            c->zq_resolve = 0;
        }
    }

    auto t_wb = profiler.now();
    write_back_dirty();
    profiler.add_cpu(Nv2aVkProfiler::WRITE_BACK, t_wb);
    profiler.end_render(c->stat_methods - methods_before);
    regs_from_ctl(regs, c);
    if (host_perf_on)
        host_perf.add_render(std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t_render).count());
    host_perf_tick();
}

// Each render's end: a host_perf window closed sets the group limit from
// the smoothed GPU share (with hysteresis), then the debug log's line.
void Nv2aVkRenderer::host_perf_tick() {
    if (!host_perf.tick()) return;
    const double gpu = host_perf.smoothed().gpu;
    group_wide = gpu >= GROUP_WIDE_ON || (group_wide && gpu >= GROUP_WIDE_OFF);
    if (host_perf_on) host_perf_window();
}

// A host_perf window closed: the debug log's line (production logging is
// off by default; see the logging policy).
void Nv2aVkRenderer::host_perf_window() {
    const HostPerfMeter::Shares& a = host_perf.smoothed();
    const HostPerfMeter::Shares& l = host_perf.last();
    // Fragment shader variants (totals so far, so a window's are the
    // difference): draws with their variant and with the uber pipeline
    // while it builds, and the variants queued or building now.
    size_t fs_pending = 0;
    if (!fs_workers.empty()) {
        std::lock_guard<std::mutex> lk(fs_mu);
        fs_pending = fs_queue.size() + fs_building;
    }
    xlog::print(host_perf_info ? xlog::Level::info : xlog::Level::debug,
                "[host-perf] window %llu: gpu %.0f%% wait %.0f%% render %.0f%% other %.0f%% fps %.1f "
                "(smoothed gpu %.0f%% wait %.0f%% render %.0f%% other %.0f%% fps %.1f; waiting with the GPU idle "
                "about %.0f%%) depth %u submit %.0f ms group %u; fs draws variant %llu uber-building %llu, building %zu\n",
                (unsigned long long)host_perf.windows(), l.gpu * 100, l.wait * 100, l.render * 100, l.other * 100, l.fps,
                a.gpu * 100, a.wait * 100, a.render * 100, a.other * 100, a.fps, a.idle_wait() * 100, submit_depth,
                submit_target_ns * 1e-6, group_wide ? GROUP_BATCHES_WIDE : GROUP_BATCHES, (unsigned long long)fs_stats.variant_draws,
                (unsigned long long)fs_stats.fallback_draws, fs_pending);
    if (s0_window) s0_window(s0_window_user);
}

// The display slots, at least `slot_bytes` each.  Growing waits for the
// device: a scanout in flight may read the old buffer; and for a scanout
// being recorded on another thread (display_use_m).
bool Nv2aVkRenderer::ensure_display_buffer(VkDeviceSize slot_bytes) {
    if (display_buffer && slot_bytes <= display_slot_bytes) return true;
    if (!desc_pool) return false;
    std::lock_guard<std::mutex> use(display_use_m);
    if (display_buffer) {
        {
            std::lock_guard<std::mutex> q(queue_m);   // (the queue's external synchronisation)
            vkDeviceWaitIdle(device);
        }
        vkUnmapMemory(device, display_memory);
        vkDestroyBuffer(device, display_buffer, nullptr);
        vkFreeMemory(device, display_memory, nullptr);
        display_ptr = nullptr;
        display_buffer = VK_NULL_HANDLE;
        display_memory = VK_NULL_HANDLE;
        display_slot_bytes = 0;
        display_latched = false;
    }
    const VkDeviceSize grain = 1u << 20;   // whole MB: a mode change rarely grows it again
    const VkDeviceSize slot = (slot_bytes + grain - 1) / grain * grain;
    VkBufferCreateInfo bci = {};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = slot * DISPLAY_SLOTS;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (vkCreateBuffer(device, &bci, nullptr, &display_buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, display_buffer, &req);
    const uint32_t mt = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    void* p = nullptr;
    if (mt == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &display_memory) != VK_SUCCESS ||
        vkBindBufferMemory(device, display_buffer, display_memory, 0) != VK_SUCCESS ||
        vkMapMemory(device, display_memory, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) {
        xlog::print(xlog::Level::error, "[nv2a_vk] display buffer (%llu MB): allocation failed\n",
                    (unsigned long long)(bci.size >> 20));
        vkDestroyBuffer(device, display_buffer, nullptr);
        if (display_memory) vkFreeMemory(device, display_memory, nullptr);
        display_buffer = VK_NULL_HANDLE;
        display_memory = VK_NULL_HANDLE;
        return false;
    }
    display_ptr = static_cast<uint8_t*>(p);
    display_slot_bytes = slot;
    if (!display_set) {
        VkDescriptorSetAllocateInfo dai = {};
        dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dai.descriptorPool = desc_pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &dsl;
        if (vkAllocateDescriptorSets(device, &dai, &display_set) != VK_SUCCESS) {
            xlog::print(xlog::Level::error, "[nv2a_vk] the scanout's descriptor set: allocation failed\n");
            display_set = VK_NULL_HANDLE;
            return false;
        }
    }
    // The scanout's set: binding 0 the state buffer, binding 1 (the RAM
    // binding of the other passes) the display slots.
    // (Binding 9: the arena placeholder; 12: the constant tables.)
    VkDescriptorBufferInfo bi[4] = { { state_buffer, 0, VK_WHOLE_SIZE }, { display_buffer, 0, VK_WHOLE_SIZE },
                                     { arena_dummy.buf, 0, VkDeviceSize(arena_dummy.dwords) * 4 },
                                     { const_tables.buf, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet wr[4] = {};
    const uint32_t display_bindings[4] = { 0, 1, 9, 12 };
    for (uint32_t i = 0; i < 4; ++i) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = display_set;
        wr[i].dstBinding = display_bindings[i];
        wr[i].descriptorCount = 1;
        wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wr[i].pBufferInfo = &bi[i];
    }
    // The other bindings, unused by the scanout, as in desc_set (2 .. 8:
    // the render targets, made once, and the vertex and texture cache
    // buffers) and 10 / 11 with the placeholder and the samplers: every
    // binding of a bound set written (lavapipe (Mesa 22.3) crashed on null
    // samplers; other drivers may object to other null descriptors).
    VkCopyDescriptorSet cp[7] = {};
    for (uint32_t i = 0; i < 7; ++i) {
        cp[i].sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
        cp[i].srcSet = desc_set;
        cp[i].srcBinding = cp[i].dstBinding = 2 + i;
        cp[i].dstSet = display_set;
        cp[i].descriptorCount = 1;
    }
    vkUpdateDescriptorSets(device, 4, wr, 7, cp);
    texcache.fill_host_bindings(display_set);
    return true;
}

// Bytes the scanout reads: the framebuffer (at pcrtc_start), and the
// overlay's input lines (at overlay[1]; scanout.frag.glsl
// composite_overlay).  RAM addresses wrap.
void Nv2aVkRenderer::scanout_extent(uint32_t& fb_bytes, uint32_t& ov_bytes) {
    const PfifoControlBlock* c = ctl();
    // The display mode with the scanout's defaults.
    const uint32_t width  = c->display_width ? c->display_width : 640;
    const uint32_t height = c->display_height ? c->display_height : 480;
    const uint32_t bpp    = c->display_bpp ? c->display_bpp : 4;
    const uint32_t pitch  = c->display_pitch ? c->display_pitch : width * bpp;
    const uint32_t* ov = c->overlay;
    auto bytes = [&](uint64_t n) { return uint32_t(std::min<uint64_t>((n + 3) & ~uint64_t(3), ram_bytes)); };
    const uint32_t shift = display_line_shift;
    fb_bytes = bytes(uint64_t(pitch) * ((height + (1u << shift) - 1) >> shift));
    ov_bytes = (ov[0] & 1u) ? bytes(uint64_t(ov[2]) * (ov[3] >> 16)) : 0;
}

bool Nv2aVkRenderer::scanout_overlaps(uint32_t k) {
    uint32_t fb_bytes, ov_bytes;
    scanout_extent(fb_bytes, ov_bytes);
    const PfifoControlBlock* c = ctl();
    const Nv2aSurfacePool::Entry& x = surf_pool.e[k];
    auto hits = [&](uint32_t addr, uint32_t n) {   // (a wrapping range: two pieces)
        addr &= ram_bytes - 1;
        const uint64_t lo[2] = { addr, 0 }, hi[2] = { uint64_t(addr) + n, uint64_t(addr) + n > ram_bytes ? uint64_t(addr) + n - ram_bytes : 0 };
        for (int i = 0; i < 2; ++i)
            for (int part = 0; part < 2; ++part)
                if (lo[i] < x.hi[part] && x.lo[part] < hi[i]) return true;
        return false;
    };
    return (!display_blank && hits(c->pcrtc_start, fb_bytes)) || (ov_bytes && hits(c->overlay[1], ov_bytes));
}

bool Nv2aVkRenderer::latch_display(bool copy_ram) {
    if (!device || !state_ptr || !guest_ram || !ram_bytes) return false;
    host_perf.add_frame();
    s0_frames.add();
    // (The renderer lock held: the render thread is between jobs.  The
    // owned entry holding scanned-out RAM is written back now, as the
    // copies below may not wait for that thread.)
    if (owned && scanout_overlaps(pend_store.entry)) write_back_owned();
    const PfifoControlBlock* c = ctl();
    const uint32_t width  = c->display_width ? c->display_width : 640;
    const uint32_t height = c->display_height ? c->display_height : 480;
    const uint32_t bpp    = c->display_bpp ? c->display_bpp : 4;
    const uint32_t pitch  = c->display_pitch ? c->display_pitch : width * bpp;
    const uint32_t* ov = c->overlay;
    const uint32_t shift = display_line_shift;
    uint32_t fb_bytes, ov_bytes;
    scanout_extent(fb_bytes, ov_bytes);
    if (!ensure_display_buffer(VkDeviceSize(DISPLAY_HEADER_BYTES) + fb_bytes + ov_bytes)) return false;
    {
        // The slot after the published one that no scanout in flight reads
        // (at most DISPLAY_SLOTS - 2 are held: one is always free then).
        std::lock_guard<std::mutex> g(display_pub_m);
        uint32_t s = display_slot, i = 0;
        do s = (s + 1) % DISPLAY_SLOTS; while ((display_held[s] || (display_latched && s == display_slot)) && ++i < DISPLAY_SLOTS);
        if (i == DISPLAY_SLOTS) return false;
        latch_slot = s;
    }
    const uint32_t base = uint32_t(latch_slot * display_slot_bytes);
    uint8_t* slot = display_ptr + base;
    const uint32_t fb_at = base + DISPLAY_HEADER_BYTES, ov_at = fb_at + fb_bytes;
    if (display_blank) std::memset(display_ptr + fb_at, 0, fb_bytes);
    latch_copies[0] = {fb_at, c->pcrtc_start, display_blank ? 0 : fb_bytes};
    latch_copies[1] = {ov_at, ov[1], ov_bytes};
    // The header (DISPLAY_HDR_* in scanout.frag.glsl): the overlay's
    // address and the framebuffer's are offsets in the display buffer.
    uint32_t h[19 + 256 + 1];
    h[0] = fb_at;
    h[1] = width;
    h[2] = height;
    h[3] = pitch;
    h[4] = bpp;
    h[5] = c->display_format;
    for (int i = 0; i < 12; ++i) h[6 + i] = ov[i];
    h[7] = ov_at;
    h[18] = c->gamma_enable;
    std::memcpy(h + 19, c->gamma, sizeof c->gamma);
    h[275] = shift;
    static_assert(sizeof h <= DISPLAY_HEADER_BYTES, "display header");
    std::memcpy(slot, h, sizeof h);
    latch_width = width;
    latch_height = height;
    latch_open = true;
    if (copy_ram) copy_latched_ram();
    return true;
}

void Nv2aVkRenderer::copy_latched_ram() {
    if (!latch_open) return;
    for (LatchCopy& l : latch_copies) {
        if (!l.bytes) continue;
        uint8_t* const dst = display_ptr + l.dst;
        const uint32_t addr = l.src & (ram_bytes - 1);
        const uint32_t first = std::min(l.bytes, ram_bytes - addr);
        std::memcpy(dst, guest_ram + addr, first);
        if (first < l.bytes) std::memcpy(dst + first, guest_ram, l.bytes - first);
        l.bytes = 0;
    }
    latch_open = false;
    std::lock_guard<std::mutex> g(display_pub_m);   // (the scanout shows it from now on)
    display_slot = latch_slot;
    latched_width = latch_width;
    latched_height = latch_height;
    display_latched = true;
}

void Nv2aVkRenderer::display_release(int slot) {
    if (slot < 0 || slot >= int(DISPLAY_SLOTS)) return;
    std::lock_guard<std::mutex> g(display_pub_m);
    if (display_held[slot]) --display_held[slot];
}

int Nv2aVkRenderer::scanout(VkCommandBuffer cmd, VkExtent2D extent, bool hold) {
    if (!pipelines_ready() || !scanout_pipeline || !display_set) return -1;
    uint32_t shown, width, height;
    {
        std::lock_guard<std::mutex> g(display_pub_m);
        if (!display_latched) return -1;
        shown = display_slot;
        width = latched_width;
        height = latched_height;
        if (hold) ++display_held[shown];
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scanout_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &display_set, 0, nullptr);
    const PresentRect r = present_rect(present_params_, width, height,
                                       extent.width, extent.height, present_widescreen_);
    if (r.w == 0 || r.h == 0) return hold ? int(shown) : -1;
    if (r.w != extent.width || r.h != extent.height) {   // black around the picture
        VkClearAttachment att = {};
        att.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        att.colorAttachment = 0;
        att.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkClearRect all = { { {0, 0}, extent }, 0, 1 };
        vkCmdClearAttachments(cmd, 1, &att, 1, &all);
    }
    VkViewport viewport = { (float)r.x, (float)r.y, (float)r.w, (float)r.h, 0, 1 };
    VkRect2D scissor = { {r.x, r.y}, {r.w, r.h} };
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    // Push constants (scanout.frag): the filter (0 nearest, 1 sharp
    // bilinear, 2 smooth) and the overscan crop per edge.
    const uint32_t filter = present_params_.scaling == ScaleFilter::Integer ? 0u
                          : present_params_.scaling == ScaleFilter::SharpBilinear ? 1u : 2u;
    uint32_t crop_bits;
    std::memcpy(&crop_bits, &r.crop, sizeof crop_bits);
    PushConstants pc = { filter, crop_bits, uint32_t(shown * display_slot_bytes), 0 };
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof pc, &pc);
    vkCmdDraw(cmd, 3, 1, 0, 0);   // fullscreen triangle
    return int(shown);
}

} // namespace systems::xbox
