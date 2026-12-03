// The renderer's pipelines, kept between runs and made ahead (Ridge Racer
// 7's renderer_pipelines.cpp, with Mario Kart Double Dash's saver thread).
//
// Each pipeline the renderer makes is recorded by its key (everything it is
// made from) in pipelines.keys, beside the driver's own cache
// (pipelines.bin). At the next start a worker makes the recorded ones again,
// from the driver's cache, while the game boots, so a draw finds its pipeline
// made rather than compiling it in the middle of a frame. The same thread
// writes both files when asked, at a background priority, never the drawing
// thread. Each file is behind a header of ours: the driver's cache is given to
// the driver only if this device and driver wrote it and it is whole; the
// keys are made only on the device that recorded them (they name its formats
// and features), and only if they are whole and of this version.
//
// The shaders of the recorded pipelines are read by the same worker, before
// it makes the pipelines (ShaderStore): reading a shader the first time means
// unpacking its chunk of the build's shader file, most of what a new thing
// coming into view cost a frame (docs/speed.md), so a draw finds its shaders
// read too.
//
// No Vulkan calls here: the renderer makes the pipelines, reads the shaders
// and the driver's cache (Make, ShaderStore::Read, CacheData), so the test
// can drive it without a GPU.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <vulkan/vulkan_core.h>

namespace windwaker {

// The shaders' words (SPIR-V, by the key the build stored them under), each
// read once: the ones the recorded pipelines use by the pipeline store's
// worker, ahead, any other by the draw that first needs it. A shader read is
// found without a lock; a draw that needs one the worker is reading waits for
// it, one the worker hasn't reached yet it reads itself (and the worker then
// passes it by).
class ShaderStore {
public:
    using Words = std::vector<uint32_t>;
    // Reads a shader's words: nothing if the build has none with that key
    // (`error` saying why if it is something else). On the worker and the
    // drawing thread both, so the reader's own lock is the caller's.
    using Read = std::function<std::optional<Words>(uint64_t key, std::string& error)>;
    explicit ShaderStore(Read read) : read_(std::move(read)) {}
    ShaderStore(const ShaderStore&) = delete;
    ShaderStore& operator=(const ShaderStore&) = delete;

    // The keys to read ahead, in the order to read them: once, before the
    // worker starts and before any get(); fixed from then on.
    void expect(const std::vector<uint64_t>& keys);
    // On the worker: reads the next one expected that nothing has read or is
    // reading. False: none left.
    bool read_next();

    // A shader's words (null: the build has none; `error` says why, if it is
    // something else). Without a lock once read. `here` (if given): set if
    // this call read the shader or waited for it, the time a draw spends.
    // A key that wasn't expected: the drawing thread only.
    const Words* get(uint64_t key, std::string& error, bool* here = nullptr);

    // The shaders read (the drawing thread).
    size_t size() const;
    struct Counts {
        uint64_t ahead, drawing, waited;  // read by the worker, by draws, and draws that waited for the worker
    };
    Counts counts() const { return {read_ahead_.load(), read_drawing_.load(), waited_.load()}; }

private:
    enum : uint8_t { kUnread, kReading, kRead };
    struct Entry {
        std::atomic<uint8_t> state{kUnread};  // kRead: words and error are set, and fixed
        std::optional<Words> words;
        std::string error;
    };
    void fill(Entry& e, uint64_t key);
    const Words* result(const Entry& e, std::string& error) const;

    Read read_;
    std::unordered_map<uint64_t, std::unique_ptr<Entry>> expected_;  // fixed after expect()
    std::vector<std::pair<uint64_t, Entry*>> order_;                 // expected_'s, in the order to read them
    size_t next_ = 0;                                                // the worker's place in order_
    std::unordered_map<uint64_t, Entry> others_;                     // read by draws, not expected (the drawing thread's alone)
    std::mutex mutex_;                                               // for waiting for a shader being read
    std::condition_variable read_cv_;
    std::atomic<uint64_t> read_ahead_{0}, read_drawing_{0}, waited_{0};
};

class PipelineStore {
public:
    using Key = std::vector<uint32_t>;
    // Makes the pipeline for `key` (VK_NULL_HANDLE: the driver refused it,
    // which the maker says and saves). `ahead`: on the worker, for a key an
    // earlier run recorded; else on the drawing thread, for a draw.
    using Make = std::function<VkPipeline(const Key& key, bool ahead)>;
    // The driver's cache as it is now (vkGetPipelineCacheData), for the saver.
    using CacheData = std::function<std::vector<uint8_t>()>;
    // What the files are checked against.
    struct Device {
        uint32_t vendor = 0, device = 0, driver = 0;
        std::array<uint8_t, VK_UUID_SIZE> uuid{};
    };
    static Device device_of(const VkPhysicalDeviceProperties& p);

    // `cache_file`: the driver's cache (the keys go beside it, as .keys;
    // empty: nothing kept). `key_version`: the key's layout and meaning, as
    // the renderer has them (a change makes earlier keys unused).
    PipelineStore(std::filesystem::path cache_file, const Device& device, uint32_t key_version);
    ~PipelineStore();  // stop()
    PipelineStore(const PipelineStore&) = delete;
    PipelineStore& operator=(const PipelineStore&) = delete;

    // The driver's cache as an earlier run left it: empty unless this device
    // and driver wrote it and it is whole.
    std::vector<uint8_t> load_cache();
    // The shaders the recorded pipelines use, read ahead by the worker before
    // it makes them: `of` adds a key's shaders' keys to its list.
    struct Shaders {
        ShaderStore* store;  // (outlives the worker; null: none)
        std::function<void(const Key& key, std::vector<uint64_t>& out)> of;
    };
    // The worker: reads the shaders of the pipelines an earlier run recorded,
    // makes the pipelines (in the order they were first drawn), then writes
    // the files when asked.
    void start(Make make, CacheData data, Shaders shaders = {});

    // A draw's pipeline: made now, on the calling thread, if neither an
    // earlier draw nor the worker has made it (waiting for the worker if it
    // is making it). VK_NULL_HANDLE: the driver refused it (said once).
    // One drawing thread.
    VkPipeline get(const Key& key);

    // Until the worker has made what was recorded (the test).
    void wait_ahead();
    // Have the files written, on the worker (if anything new was made since
    // they last were).
    void save();
    uint64_t made_since_save() const { return made_since_save_.load(); }
    // The worker stopped, the files written a last time. Before the pipelines
    // and the driver's cache are destroyed.
    void stop();

    // Every pipeline made (after stop(), to destroy them).
    std::vector<VkPipeline> all() const;
    size_t size() const;
    struct Counts {
        uint64_t ahead, drawing, waited;  // made by the worker, by draws, and draws that waited for the worker
    };
    Counts counts() const { return {made_ahead_.load(), made_drawing_.load(), waited_.load()}; }

private:
    VkPipeline make_for_draw(const Key& key, std::unique_lock<std::mutex>* lock);
    void worker();
    void write_files();

    std::filesystem::path cache_file_, keys_file_;
    Device device_;
    uint32_t key_version_;
    Make make_;
    CacheData data_;
    Shaders shaders_;

    mutable std::mutex mutex_;
    std::condition_variable made_, work_;
    // While the worker makes ahead, under mutex_; after it (ahead_done_), the
    // drawing thread's alone, without the lock.
    std::map<Key, VkPipeline> pipelines_;  // null: refused by the driver
    std::set<Key> making_;                 // being made (under mutex_)
    std::vector<Key> recorded_;            // the keys made, in the order they were (under mutex_)
    std::vector<Key> ahead_;               // read from the file, for the worker
    std::atomic<bool> ahead_done_{true};
    bool save_asked_ = false, quit_ = false;
    std::thread thread_;
    std::atomic<uint64_t> made_ahead_{0}, made_drawing_{0}, waited_{0}, made_since_save_{0};
};

}  // namespace windwaker
