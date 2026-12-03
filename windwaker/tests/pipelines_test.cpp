// The renderer's pipelines kept between runs (pipelines.hpp), without a GPU:
// pipelines are stood in for by numbers. A run's pipelines are made ahead by
// the next run's worker (none by its draws), in the order they were first
// made; the driver's cache comes back only to the device and driver that
// wrote it, the keys only to the device and key version that recorded them;
// damaged files are refused; a pipeline the driver refused is asked for once
// and not recorded; a draw that needs what the worker is making waits for it.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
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

// One run: a store on `file`, its pipelines made by counting.
struct Run {
    std::vector<uint8_t> cache;     // the driver's cache it was given
    std::vector<Key> made_ahead;    // in the order the worker made them
    std::atomic<int> made_drawing{0}, made_refused{0};
    std::atomic<uint64_t> next{1};
    PipelineStore store;            // (last: its worker stops before the rest goes)
    Run(const std::filesystem::path& file, const PipelineStore::Device& device, uint32_t version, std::vector<uint8_t> data = {'C', 'A', 'C', 'H', 'E'})
        : store(file, device, version) {
        cache = store.load_cache();
        store.start(
            [this](const Key& key, bool ahead) {
                if (key == kRefused) return ++made_refused, handle(0);
                if (ahead) made_ahead.push_back(key);  // (the worker alone)
                else ++made_drawing;
                return handle(next++);
            },
            [data] { return data; });
        store.wait_ahead();
    }
    void draw_all() {
        for (const Key& k : kKeys) check(store.get(k) != handle(0), "a draw's pipeline");
        check(store.get(kRefused) == handle(0), "the refused pipeline");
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
