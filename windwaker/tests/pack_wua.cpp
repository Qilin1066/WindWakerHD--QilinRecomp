// Packs a folder as a .wua (a ZArchive): pack_wua <folder> <title> <out.wua>
// puts the folder's contents under <title>/. For the tests only: every block
// is stored as it is (uncompressed), which the format allows, so no
// compressor is needed.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kBlock = 64 * 1024;

void be(std::vector<uint8_t>& out, uint64_t v, int bytes) {
    for (int i = bytes - 1; i >= 0; --i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

struct Node {
    std::string name;
    fs::path path;     // files: what to store
    bool dir = false;
    std::vector<size_t> children;  // directories: indices into the nodes
};

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: pack_wua <folder> <title> <out.wua>\n");
        return 2;
    }
    // The tree, breadth first as the format stores it: the root, the title's
    // folder, then each folder's entries (sorted, so the archive is the same
    // every time) one level after another.
    std::vector<Node> nodes(2);
    nodes[0].dir = true;
    nodes[0].children = {1};
    nodes[1] = {argv[2], argv[1], true, {}};
    std::vector<size_t> order{0, 1};
    for (size_t q = 1; q < order.size(); ++q) {
        const size_t at = order[q];
        if (!nodes[at].dir) continue;
        std::vector<fs::directory_entry> entries(fs::directory_iterator(nodes[at].path), {});
        std::ranges::sort(entries, {}, [](const fs::directory_entry& e) { return e.path().filename().string(); });
        for (const auto& e : entries) {
            nodes.push_back({e.path().filename().string(), e.path(), e.is_directory(), {}});
            nodes[at].children.push_back(nodes.size() - 1);
            order.push_back(nodes.size() - 1);
        }
    }
    // Node numbers in that order: a folder's children are consecutive because
    // they were appended together.
    std::vector<uint8_t> data, names, tree;
    std::vector<uint64_t> offset(nodes.size()), size(nodes.size());
    std::vector<uint32_t> name_at(nodes.size());
    for (size_t i = 1; i < nodes.size(); ++i) {
        name_at[i] = static_cast<uint32_t>(names.size());
        const std::string& n = nodes[i].name;
        if (n.size() >= 128) {
            names.push_back(static_cast<uint8_t>(0x80 | (n.size() & 0x7F)));
            names.push_back(static_cast<uint8_t>(n.size() >> 7));
        } else {
            names.push_back(static_cast<uint8_t>(n.size()));
        }
        names.insert(names.end(), n.begin(), n.end());
        if (!nodes[i].dir) {
            std::ifstream f(nodes[i].path, std::ios::binary);
            const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(f), {}};
            offset[i] = data.size();
            size[i] = bytes.size();
            data.insert(data.end(), bytes.begin(), bytes.end());
        }
    }
    const uint64_t data_size = data.size();
    data.resize((data.size() + kBlock - 1) / kBlock * kBlock);
    const uint64_t blocks = data.size() / kBlock;
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].dir) {
            be(tree, i == 0 ? 0x7FFFFFFFu : name_at[i], 4);
            be(tree, nodes[i].children.empty() ? 0 : nodes[i].children.front(), 4);
            be(tree, nodes[i].children.size(), 4);
            be(tree, 0, 4);
        } else {
            be(tree, name_at[i] | 0x80000000u, 4);
            be(tree, offset[i] & 0xFFFFFFFFu, 4);
            be(tree, size[i] & 0xFFFFFFFFu, 4);
            be(tree, (size[i] >> 32) << 16 | offset[i] >> 32, 4);
        }
    }
    std::vector<uint8_t> records;
    for (uint64_t b = 0; b < (blocks + 15) / 16 * 16; b += 16) {
        be(records, b * kBlock, 8);
        for (int i = 0; i < 16; ++i) be(records, kBlock - 1, 2);  // every block stored whole
    }
    (void)data_size;

    std::vector<uint8_t> out = data;
    const uint64_t records_at = out.size();
    out.insert(out.end(), records.begin(), records.end());
    const uint64_t names_at = out.size();
    out.insert(out.end(), names.begin(), names.end());
    const uint64_t tree_at = out.size();
    out.insert(out.end(), tree.begin(), tree.end());
    const uint64_t footer = out.size();
    std::vector<uint8_t> f;
    for (const auto [at, n] : {std::pair{uint64_t{0}, uint64_t{data.size()}}, {records_at, records.size()}, {names_at, names.size()},
                               {tree_at, tree.size()}, {footer, uint64_t{0}}, {footer, uint64_t{0}}}) {
        be(f, at, 8);
        be(f, n, 8);
    }
    f.resize(f.size() + 32);  // the SHA-256 of the whole file: not checked by our reader
    be(f, footer + 144, 8);
    be(f, 0x61BF3A01, 4);
    be(f, 0x169F52D6, 4);
    out.insert(out.end(), f.begin(), f.end());
    std::ofstream o(argv[3], std::ios::binary);
    o.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return o ? 0 : 1;
}
