// The renderer's pipelines, kept between runs and made ahead (pipelines.hpp).
#include "pipelines.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <system_error>
#include <utility>

#include "qilin/path.hpp"
#include "qilin/rt/system.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace windwaker {

namespace rt = qilin::rt;

namespace {

// The calling thread below the ones that pace frames: what it does only has
// to be done eventually (Mario Kart Double Dash's priority.cpp, its
// background level). Best effort.
void lower_this_thread() {
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#else
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);  // (per thread on Linux)
#endif
}

uint64_t fnv64(const void* data, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    const auto* b = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

constexpr char kCacheMagic[8] = {'W', 'W', 'H', 'D', 'P', 'C', 'A', 'C'};
constexpr char kKeysMagic[8] = {'W', 'W', 'H', 'D', 'K', 'E', 'Y', 'S'};
constexpr uint32_t kFileVersion = 1;

// Before the driver's cache: the device and driver that wrote it, its length and hash.
struct CacheHeader {
    char magic[8];
    uint32_t version, vendor, device, driver;
    uint8_t uuid[VK_UUID_SIZE];
    uint64_t bytes, hash;
};
static_assert(sizeof(CacheHeader) == 56);
CacheHeader cache_header(const PipelineStore::Device& d, uint64_t bytes, uint64_t hash) {
    CacheHeader h{};
    std::memcpy(h.magic, kCacheMagic, sizeof h.magic);
    h.version = kFileVersion, h.vendor = d.vendor, h.device = d.device, h.driver = d.driver;
    std::memcpy(h.uuid, d.uuid.data(), VK_UUID_SIZE);
    h.bytes = bytes, h.hash = hash;
    return h;
}
// Before the keys (each its length in words, then the words): the key's
// version, the device that recorded them (not the driver: the keys outlast
// an update of it, when making ahead matters most), their count, length and hash.
struct KeysHeader {
    char magic[8];
    uint32_t version, key_version, vendor, device, count, reserved;
    uint64_t bytes, hash;
};
static_assert(sizeof(KeysHeader) == 48);

std::vector<uint8_t> read_file(const std::filesystem::path& path) {
    std::vector<uint8_t> out;
    std::FILE* f = qilin::open_file(path, "rb");
    if (!f) return out;
    uint8_t buffer[65536];
    for (size_t n; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;) out.insert(out.end(), buffer, buffer + n);
    std::fclose(f);
    return out;
}
// Written whole or not at all: to a file beside it, then put in its place.
bool write_file(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
    std::filesystem::path partial = path;
    partial += ".part";  // (not through string(): a name outside the code page would throw there)
    std::FILE* f = qilin::open_file(partial, "wb");
    if (!f) return false;
    const bool written = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    if (std::fclose(f) != 0 || !written) return false;
    std::error_code e;
    std::filesystem::rename(partial, path, e);  // replaces the old one, Windows too
    return !e;
}
template <class T>
void append(std::vector<uint8_t>& out, const T& v) {
    const auto* b = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), b, b + sizeof v);
}

}  // namespace

void ShaderStore::expect(const std::vector<uint64_t>& keys) {
    for (const uint64_t key : keys) {
        auto [it, fresh] = expected_.try_emplace(key);
        if (!fresh) continue;
        it->second = std::make_unique<Entry>();
        order_.emplace_back(key, it->second.get());
    }
}

bool ShaderStore::read_next() {
    for (; next_ < order_.size(); ++next_) {
        Entry& e = *order_[next_].second;
        uint8_t unread = kUnread;
        if (!e.state.compare_exchange_strong(unread, kReading, std::memory_order_acq_rel)) continue;  // (a draw has read it, or is reading it)
        const uint64_t key = order_[next_++].first;
        fill(e, key);
        ++read_ahead_;
        return true;
    }
    return false;
}

// `e` claimed (kReading) by this thread: read, then published to the others.
void ShaderStore::fill(Entry& e, uint64_t key) {
    e.words = read_(key, e.error);
    {
        const std::lock_guard lock(mutex_);
        e.state.store(kRead, std::memory_order_release);
    }
    read_cv_.notify_all();
}

const ShaderStore::Words* ShaderStore::result(const Entry& e, std::string& error) const {
    if (e.words) return &*e.words;
    error = e.error;
    return nullptr;
}

const ShaderStore::Words* ShaderStore::get(uint64_t key, std::string& error, bool* here) {
    if (here) *here = false;
    if (const auto it = expected_.find(key); it != expected_.end()) {
        Entry& e = *it->second;
        uint8_t state = e.state.load(std::memory_order_acquire);
        if (state == kRead) return result(e, error);  // (read: no lock)
        if (state == kUnread && e.state.compare_exchange_strong(state, kReading, std::memory_order_acq_rel)) {
            // The worker hasn't reached it: read here (it passes it by).
            if (here) *here = true;
            fill(e, key);
            ++read_drawing_;
            return result(e, error);
        }
        if (state != kRead) {
            // The worker is reading it: wait for that.
            if (here) *here = true;
            ++waited_;
            std::unique_lock lock(mutex_);
            read_cv_.wait(lock, [&] { return e.state.load(std::memory_order_acquire) == kRead; });
        }
        return result(e, error);
    }
    // One no recorded pipeline used: the drawing thread's own.
    auto [it, fresh] = others_.try_emplace(key);
    Entry& e = it->second;
    if (fresh) {
        if (here) *here = true;
        e.words = read_(key, e.error);
        ++read_drawing_;
    }
    return result(e, error);
}

size_t ShaderStore::size() const {
    size_t n = others_.size();
    for (const auto& [key, e] : order_) n += e->state.load(std::memory_order_acquire) == kRead;
    return n;
}

PipelineStore::Device PipelineStore::device_of(const VkPhysicalDeviceProperties& p) {
    Device d;
    d.vendor = p.vendorID, d.device = p.deviceID, d.driver = p.driverVersion;
    std::memcpy(d.uuid.data(), p.pipelineCacheUUID, VK_UUID_SIZE);
    return d;
}

PipelineStore::PipelineStore(std::filesystem::path cache_file, const Device& device, uint32_t key_version)
    : cache_file_(std::move(cache_file)), device_(device), key_version_(key_version) {
    if (!cache_file_.empty()) keys_file_ = std::filesystem::path(cache_file_).replace_extension(".keys");
}

PipelineStore::~PipelineStore() { stop(); }

std::vector<uint8_t> PipelineStore::load_cache() {
    std::vector<uint8_t> data;
    if (cache_file_.empty()) return data;
    const std::vector<uint8_t> file = read_file(cache_file_);
    if (file.empty()) return data;
    CacheHeader h{};
    if (file.size() >= sizeof h) std::memcpy(&h, file.data(), sizeof h);
    const uint64_t bytes = file.size() >= sizeof h ? file.size() - sizeof h : 0;
    const CacheHeader want = cache_header(device_, bytes, fnv64(file.data() + (file.size() >= sizeof h ? sizeof h : 0), bytes));
    if (file.size() >= sizeof h && std::memcmp(&h, &want, sizeof h) == 0) data.assign(file.begin() + sizeof h, file.end());
    else rt::log("renderer: the pipeline cache on disk was written by another device, driver or version, or is damaged: not used");
    return data;
}

void PipelineStore::start(Make make, CacheData data, Shaders shaders) {
    make_ = std::move(make), data_ = std::move(data), shaders_ = std::move(shaders);
    if (cache_file_.empty()) return;
    // The pipelines an earlier run on this device made, made again on the worker while the game starts.
    const std::vector<uint8_t> file = read_file(keys_file_);
    KeysHeader h{};
    if (file.size() >= sizeof h) {
        std::memcpy(&h, file.data(), sizeof h);
        const uint64_t bytes = file.size() - sizeof h;
        const uint8_t* at = file.data() + sizeof h;
        bool whole = std::memcmp(h.magic, kKeysMagic, sizeof h.magic) == 0 && h.version == kFileVersion && h.bytes == bytes &&
                     h.hash == fnv64(at, bytes);
        if (whole && h.key_version == key_version_ && h.vendor == device_.vendor && h.device == device_.device) {
            const uint8_t* end = at + bytes;
            for (uint32_t i = 0; i < h.count && whole; ++i) {
                uint32_t n = 0;
                if (end - at < 4) break;
                std::memcpy(&n, at, 4), at += 4;
                if (n == 0 || static_cast<uint64_t>(end - at) < uint64_t{n} * 4) {
                    whole = false;
                    break;
                }
                Key k(n);
                std::memcpy(k.data(), at, size_t{n} * 4), at += size_t{n} * 4;
                ahead_.push_back(std::move(k));
            }
            if (!whole || ahead_.size() != h.count || at != end) {
                ahead_.clear();
                rt::log("renderer: the pipelines recorded on disk are damaged: not made ahead");
            }
        } else if (whole) {
            rt::log("renderer: the pipelines recorded on disk are of another version or graphics device: not made ahead");
        } else {
            rt::log("renderer: the pipelines recorded on disk are damaged: not made ahead");
        }
    } else if (!file.empty()) {
        rt::log("renderer: the pipelines recorded on disk are damaged: not made ahead");
    }
    rt::log("renderer: %zu pipelines to make ahead (recorded by an earlier run)", ahead_.size());
    if (shaders_.store && shaders_.of) {
        // Their shaders, read first (in the order the pipelines were first made).
        std::vector<uint64_t> keys;
        for (const Key& k : ahead_) shaders_.of(k, keys);
        shaders_.store->expect(keys);
    }
    ahead_done_ = false;
    thread_ = std::thread([this] { worker(); });
}

VkPipeline PipelineStore::get(const Key& key) {
    // The worker done making ahead: the table is this thread's alone.
    if (ahead_done_.load(std::memory_order_acquire)) {
        if (const auto it = pipelines_.find(key); it != pipelines_.end()) return it->second;
        return make_for_draw(key, nullptr);
    }
    std::unique_lock lock(mutex_);
    for (bool waited = false;;) {
        if (const auto it = pipelines_.find(key); it != pipelines_.end()) return it->second;
        if (!making_.contains(key)) break;
        // (The worker is making it.)
        if (!waited) ++waited_, waited = true;
        made_.wait(lock);
    }
    return make_for_draw(key, &lock);
}

// `lock`: held on mutex_ (the worker still making ahead), else null.
VkPipeline PipelineStore::make_for_draw(const Key& key, std::unique_lock<std::mutex>* lock) {
    if (lock) making_.insert(key), lock->unlock();
    const VkPipeline p = make_(key, false);
    if (lock) {
        lock->lock();
        making_.erase(key);
        pipelines_.emplace(key, p);
        made_.notify_all();
    } else {
        pipelines_.emplace(key, p);
    }
    if (!p) return p;  // (refused: kept as such, so it is asked, and said, once; not recorded)
    ++made_drawing_, ++made_since_save_;
    if (lock) {
        recorded_.push_back(key);
    } else {
        const std::lock_guard g(mutex_);
        recorded_.push_back(key);
    }
    return p;
}

void PipelineStore::worker() {
    // The shaders first: a draw that needs one finds it read (or reads it itself, as without the worker).
    if (shaders_.store) {
        for (;;) {
            {
                const std::lock_guard lock(mutex_);
                if (quit_) break;
            }
            if (!shaders_.store->read_next()) break;
        }
        if (const uint64_t n = shaders_.store->counts().ahead)
            rt::log("renderer: %llu shaders read ahead", static_cast<unsigned long long>(n));
    }
    for (const Key& key : ahead_) {
        {
            const std::lock_guard lock(mutex_);
            if (quit_) break;
            if (pipelines_.contains(key) || making_.contains(key)) continue;  // (made already, or being made, for a draw)
            making_.insert(key);
        }
        const VkPipeline p = make_(key, true);
        const std::lock_guard lock(mutex_);
        making_.erase(key);
        pipelines_.emplace(key, p);
        if (p) recorded_.push_back(key), ++made_ahead_;
        made_.notify_all();
    }
    ahead_.clear();
    ahead_.shrink_to_fit();
    std::unique_lock lock(mutex_);
    ahead_done_.store(true, std::memory_order_release);
    made_.notify_all();
    if (made_ahead_) rt::log("renderer: %llu pipelines made ahead", static_cast<unsigned long long>(made_ahead_.load()));
    // From here on only the files: never ahead of a frame.
    lower_this_thread();
    for (;;) {
        work_.wait(lock, [&] { return save_asked_ || quit_; });
        const bool quit = quit_;
        save_asked_ = false;
        lock.unlock();
        if (made_since_save_.load() != 0) write_files();
        if (quit) return;
        lock.lock();
    }
}

void PipelineStore::wait_ahead() {
    std::unique_lock lock(mutex_);
    made_.wait(lock, [&] { return ahead_done_.load(); });
}

void PipelineStore::save() {
    if (cache_file_.empty() || made_since_save_.load() == 0) return;
    const std::lock_guard lock(mutex_);
    save_asked_ = true;
    work_.notify_all();
}

void PipelineStore::stop() {
    if (!thread_.joinable()) return;
    {
        const std::lock_guard lock(mutex_);
        quit_ = true;
    }
    work_.notify_all();
    thread_.join();  // (writes the files a last time)
}

void PipelineStore::write_files() {
    made_since_save_ = 0;
    std::vector<Key> keys;
    {
        const std::lock_guard lock(mutex_);
        keys = recorded_;
    }
    // The keys, in the order they were first made (what the game draws first, made first next time).
    std::vector<uint8_t> body;
    for (const Key& k : keys) {
        append(body, static_cast<uint32_t>(k.size()));
        const auto* b = reinterpret_cast<const uint8_t*>(k.data());
        body.insert(body.end(), b, b + k.size() * 4);
    }
    KeysHeader kh{};
    std::memcpy(kh.magic, kKeysMagic, sizeof kh.magic);
    kh.version = kFileVersion, kh.key_version = key_version_, kh.vendor = device_.vendor, kh.device = device_.device;
    kh.count = static_cast<uint32_t>(keys.size()), kh.bytes = body.size(), kh.hash = fnv64(body.data(), body.size());
    std::vector<uint8_t> out;
    append(out, kh);
    out.insert(out.end(), body.begin(), body.end());
    std::error_code e;
    std::filesystem::create_directories(cache_file_.parent_path(), e);
    const bool keys_written = write_file(keys_file_, out);
    const std::vector<uint8_t> data = data_ ? data_() : std::vector<uint8_t>{};
    bool cache_written = true;
    if (!data.empty()) {
        out.clear();
        append(out, cache_header(device_, data.size(), fnv64(data.data(), data.size())));
        out.insert(out.end(), data.begin(), data.end());
        cache_written = write_file(cache_file_, out);
    }
    if (!keys_written || !cache_written)
        rt::log("renderer: couldn't write the pipelines to %s (the next start makes them when they are drawn)",
                qilin::utf8_path(cache_file_.parent_path()).c_str());
}

std::vector<VkPipeline> PipelineStore::all() const {
    const std::lock_guard lock(mutex_);
    std::vector<VkPipeline> out;
    for (const auto& [k, p] : pipelines_)
        if (p) out.push_back(p);
    return out;
}

size_t PipelineStore::size() const {
    if (ahead_done_.load(std::memory_order_acquire)) return pipelines_.size();
    const std::lock_guard lock(mutex_);
    return pipelines_.size();
}

}  // namespace windwaker
