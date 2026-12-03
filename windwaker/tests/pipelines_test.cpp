// The renderer's pipelines kept between runs (pipelines.hpp), without a GPU:
// pipelines are stood in for by numbers. A run's pipelines are made ahead by
// the next run's worker (none by its draws), in the order they were first
// made; the driver's cache comes back only to the device and driver that
// wrote it, the keys only to the device and key version that recorded them;
// damaged files are refused; a pipeline the driver refused is asked for once
// and not recorded; a draw that needs what the worker is making waits for it.
// The shaders (ShaderStore): the recorded pipelines' are read by the worker
// before it makes them, so its pipelines and the draws find them read; each
// shader is read once, by the worker or by the draw that gets to it first, or
// waited for by a draw while the worker reads it.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "pipelines.hpp"

using namespace windwaker;
using Key = PipelineStore::Key;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "pipelines_test: FAIL %s\n", what);
    ++failures;
}

VkPipeline handle(uint64_t n) {
    VkPipeline p{};
    static_assert(sizeof p == sizeof n);
    std::memcpy(&p, &n, sizeof n);
    return p;
}

const Key kRefused = {9, 9, 9};
const std::vector<Key> kKeys = {{5, 1, 2, 3}, {1, 2}, {7}, {3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3}, {2, 0}};

// A key's shaders, as the test has them: its first word and its last.
void shaders_of(const Key& key, std::vector<uint64_t>& out) { out.push_back(key.front()), out.push_back(key.back()); }
constexpr size_t kKeysShaders = 6;  // in kKeys: 5, 3, 1, 2, 7, 0
const uint64_t kMissing = 9;        // a shader the build hasn't (kRefused's)

// Shaders read by counting: a shader's words are its key; reads counted by key.
struct Reader {
    std::mutex mutex;
    std::map<uint64_t, int> reads;
    std::optional<ShaderStore::Words> operator()(uint64_t key, std::string& error) {
        {
            const std::lock_guard lock(mutex);
            ++reads[key];
        }
        if (key == kMissing) return error = "not in the build", std::nullopt;
        return ShaderStore::Words{uint32_t(key), uint32_t(key >> 32)};
    }
    bool each_once() {
        const std::lock_guard lock(mutex);
        for (const auto& [k, n] : reads)
            if (n != 1) return false;
        return true;
    }
    size_t count() {
        const std::lock_guard lock(mutex);
        return reads.size();
    }
};

// One run: a store on `file`, its pipelines made by counting, their shaders read by counting.
struct Run {
    std::vector<uint8_t> cache;     // the driver's cache it was given
    std::vector<Key> made_ahead;    // in the order the worker made them
    std::atomic<int> made_drawing{0}, made_refused{0};
    std::atomic<uint64_t> next{1};
    std::atomic<bool> shaders_unread{false};  // a pipeline made ahead found a shader of its unread
    Reader reader;
    ShaderStore shaders{[this](uint64_t key, std::string& error) { return reader(key, error); }};
    PipelineStore store;            // (last: its worker stops before the rest goes)
    Run(const std::filesystem::path& file, const PipelineStore::Device& device, uint32_t version, std::vector<uint8_t> data = {'C', 'A', 'C', 'H', 'E'})
        : store(file, device, version) {
        cache = store.load_cache();
        store.start(
            [this](const Key& key, bool ahead) {
                // Its shaders: read already (by the worker ahead, or by the draw).
                std::vector<uint64_t> used;
                shaders_of(key, used);
                for (const uint64_t s : used) {
                    std::string error;
                    bool here = false;
                    shaders.get(s, error, &here);
                    if (here) shaders_unread = true;
                }
                if (key == kRefused) return ++made_refused, handle(0);
                if (ahead) made_ahead.push_back(key);  // (the worker alone)
                else ++made_drawing;
                return handle(next++);
            },
            [data] { return data; }, {&shaders, shaders_of});
        store.wait_ahead();
    }
    // A draw: its shaders (shader()), then its pipeline.
    VkPipeline draw(const Key& key) {
        std::vector<uint64_t> used;
        shaders_of(key, used);
        for (const uint64_t s : used) {
            std::string error;
            const ShaderStore::Words* words = shaders.get(s, error);
            check(s == kMissing ? !words && error == "not in the build" : words && (*words)[0] == uint32_t(s), "a draw's shader");
        }
        return store.get(key);
    }
    void draw_all() {
        for (const Key& k : kKeys) check(draw(k) != handle(0), "a draw's pipeline");
        check(draw(kRefused) == handle(0), "the refused pipeline");
    }
};

void corrupt(const std::filesystem::path& file, size_t at) {
    std::FILE* f = std::fopen(file.string().c_str(), "r+b");
    if (!f) return check(false, "a file to damage");
    std::fseek(f, static_cast<long>(at), SEEK_SET);
    const int c = std::fgetc(f);
    std::fseek(f, static_cast<long>(at), SEEK_SET);
    std::fputc(c ^ 0x40, f);
    std::fclose(f);
}

}  // namespace

int main(int argc, char** argv) {
    const std::filesystem::path folder = argc > 1 ? argv[1] : "pipelines-test";
    std::error_code e;
    std::filesystem::remove_all(folder, e);
    std::filesystem::create_directories(folder);
    const std::filesystem::path file = folder / "pipelines.bin", keys = folder / "pipelines.keys";
    PipelineStore::Device a;
    a.vendor = 0x10DE, a.device = 0x1B06, a.driver = 100;
    a.uuid[0] = 1;
    constexpr uint32_t kVersion = 3;

    // The first run: nothing on disk, so the draws make everything.
    {
        Run r(file, a, kVersion);
        check(r.cache.empty(), "no driver's cache on the first run");
        r.draw_all();
        check(r.store.get(kRefused) == handle(0), "the refused pipeline, again");
        check(r.made_refused == 1, "the refused pipeline asked for once");
        check(r.made_drawing == 5 && r.store.counts().drawing == 5 && r.store.counts().ahead == 0, "the first run's draws make them");
        check(r.store.made_since_save() == 5, "five to save");
        check(r.shaders.counts().ahead == 0 && r.shaders.counts().drawing == kKeysShaders + 1 && r.reader.each_once(),
              "the first run's draws read the shaders, each once");
        r.store.save();
        r.store.stop();
        check(r.store.all().size() == 5, "every pipeline, to destroy");
    }
    check(std::filesystem::exists(file) && std::filesystem::exists(keys), "the files written");

    // The second: all made ahead, in the order the first run made them; the draws make none.
    {
        Run r(file, a, kVersion);
        check(r.cache == std::vector<uint8_t>({'C', 'A', 'C', 'H', 'E'}), "the driver's cache back");
        check(r.made_ahead == kKeys, "made ahead, in the order first made");
        r.draw_all();
        check(r.made_drawing == 0 && r.store.counts().drawing == 0 && r.store.counts().ahead == 5, "nothing made by a draw on the second run");
        check(r.made_refused == 1, "the refused pipeline not recorded");
        check(r.store.made_since_save() == 0, "nothing new to save");
        check(!r.shaders_unread, "the worker read the shaders before it made the pipelines");
        check(r.shaders.counts().ahead == kKeysShaders && r.shaders.counts().drawing == 1 && r.shaders.counts().waited == 0,
              "the recorded pipelines' shaders read ahead, the refused one's by its draw");
        check(r.reader.each_once() && r.reader.count() == kKeysShaders + 1 && r.shaders.size() == kKeysShaders + 1, "each shader read once");
    }

    // A new driver: its cache is not given back, the keys are still made ahead.
    {
        PipelineStore::Device b = a;
        b.driver = 101;
        Run r(file, b, kVersion);
        check(r.cache.empty(), "another driver's cache refused");
        check(r.made_ahead.size() == 5, "the keys outlast a driver update");
    }
    // Another graphics device, or another key version: neither.
    {
        PipelineStore::Device b = a;
        b.device = 0x2204;
        Run r(file, b, kVersion);
        check(r.cache.empty() && r.made_ahead.empty(), "another device's files refused");
    }
    {
        Run r(file, a, kVersion + 1);
        check(!r.cache.empty() && r.made_ahead.empty(), "another key version's keys refused");
    }

    // Damaged files: refused, and written whole again by the next save.
    corrupt(file, 60);
    corrupt(keys, 60);
    {
        Run r(file, a, kVersion);
        check(r.cache.empty() && r.made_ahead.empty(), "damaged files refused");
        r.draw_all();
        r.store.save();
    }
    {
        Run r(file, a, kVersion);
        check(!r.cache.empty() && r.made_ahead.size() == 5, "the files written again");
    }
    std::filesystem::resize_file(keys, std::filesystem::file_size(keys) - 3);
    std::filesystem::resize_file(file, 20);
    {
        Run r(file, a, kVersion);
        check(r.cache.empty() && r.made_ahead.empty(), "cut-short files refused");
        r.draw_all();
    }

    // A draw needing the pipeline the worker is making waits for it, and it is made once.
    {
        PipelineStore store(file, a, kVersion);
        store.load_cache();
        std::atomic<bool> started{false};
        std::atomic<int> made{0};
        store.start(
            [&](const Key& key, bool ahead) {
                ++made;
                if (ahead && key == kKeys[0]) {
                    started = true;
                    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                    while (store.counts().waited == 0 && std::chrono::steady_clock::now() < until) std::this_thread::yield();
                }
                return handle(made + 100);
            },
            [] { return std::vector<uint8_t>{1}; });
        while (!started) std::this_thread::yield();
        check(store.get(kKeys[0]) != handle(0), "the pipeline waited for");
        store.wait_ahead();
        check(store.counts().waited == 1 && store.counts().drawing == 0, "the draw waited for the worker");
        for (const Key& k : kKeys) store.get(k);
        check(made == 5 && store.counts().ahead == 5, "each made once");
    }

    // The shaders alone: a draw that gets to one before the worker reads it
    // itself, and the worker passes it by; a draw that needs the one the
    // worker is reading waits for it; each read once; one no recorded
    // pipeline used is read by its draw, once.
    {
        Reader reader;
        std::atomic<bool> reading{false};
        ShaderStore* store = nullptr;
        ShaderStore shaders([&](uint64_t key, std::string& error) {
            if (key == 30) {  // (the worker's: held until a draw waits for it)
                reading = true;
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                while (store->counts().waited == 0 && std::chrono::steady_clock::now() < until) std::this_thread::yield();
            }
            return reader(key, error);
        });
        store = &shaders;
        shaders.expect({10, 20, 30, 40, 20, kMissing});
        std::string error;
        bool here = false;
        const ShaderStore::Words* w = shaders.get(20, error, &here);
        check(w && (*w)[0] == 20 && here && shaders.counts().drawing == 1, "a draw reads one the worker hasn't reached");
        std::thread worker([&] {
            while (shaders.read_next()) {
            }
        });
        while (!reading) std::this_thread::yield();
        w = shaders.get(30, error, &here);
        check(w && (*w)[0] == 30 && here && shaders.counts().waited == 1, "a draw waits for the one the worker is reading");
        worker.join();
        w = shaders.get(10, error, &here);
        check(w && (*w)[0] == 10 && !here, "one read ahead, found");
        w = shaders.get(kMissing, error, &here);
        check(!w && error == "not in the build" && !here, "one the build hasn't, read ahead");
        check(shaders.counts().ahead == 4 && shaders.counts().drawing == 1, "the worker passed by the one the draw read");
        w = shaders.get(50, error, &here);
        check(w && (*w)[0] == 50 && here, "one not expected, read by its draw");
        w = shaders.get(50, error, &here);
        check(w && !here && shaders.counts().drawing == 2, "and found the next time");
        check(reader.each_once() && reader.count() == 6 && shaders.size() == 6, "each shader read once");
    }

    // No file named: nothing kept, nothing made ahead.
    {
        Run r({}, a, kVersion);
        check(r.cache.empty() && r.made_ahead.empty(), "nothing kept without a file");
        r.draw_all();
        check(r.made_drawing == 5, "made by the draws");
    }

    if (failures) return std::fprintf(stderr, "pipelines_test: %d failed\n", failures), 1;
    std::printf("pipelines_test: all passed\n");
    return 0;
}
