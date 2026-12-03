// coreinit's file system (FS*), over the game's own files and a folder for
// what it writes.
//
// A program sees volumes under /vol: content/, code/ and meta/ are the
// title's (read-only, from the player's .wua or dump), save/ is a folder of
// the runtime's in the game's data folder (read and written; nn_save gives a
// program its paths in it). Names are matched without regard to case, as
// the console's file system does.
//
// Every call does its work at once. The asynchronous ones (…Async) then
// report it as the console does, after they return: to the callback their
// FSAsyncData names, run by a thread of the runtime's (the "app I/O"
// thread), or as a message on the queue it names. An error a call's error
// mask doesn't let through stops the program, as the console stops with its
// error screen; FS_STATUS_END (the end of a file or a folder) always goes
// through.
#include "fs.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <system_error>
#include <vector>

#include "cafe.hpp"
#include "kernel.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;
namespace fs = std::filesystem;

namespace {

// FSStatus
constexpr int32_t kOk = 0, kEnd = -2, kMax = -3, kAlreadyOpen = -4, kExists = -5, kNotFound = -6, kNotFile = -7,
                  kNotDir = -8, kAccessError = -9, kPermissionError = -10, kStorageFull = -12, kUnsupported = -14,
                  kMediaError = -17;
constexpr uint32_t kStatDirectory = 0x80000000u, kStatFile = 0x01000000u;
constexpr uint32_t kStatSize = 0x64, kEntrySize = 0x164, kMaxPath = 0x27F;
constexpr uint32_t kFsCmdAsync = 8;  // OSFunctionType of the message an asynchronous command posts
// Where a command block keeps its FSAsyncResult (0x28 bytes) of the 0xA80 the
// program gives it: the body's last bytes, which the runtime alone uses.
constexpr uint32_t kResultInBlock = 0xA80 - 0x40;

uint32_t flag_of(int32_t status) {
    switch (status) {
        case kMax: return 0x1;
        case kAlreadyOpen: return 0x2;
        case kExists: return 0x4;
        case kNotFound: return 0x8;
        case kNotFile: return 0x10;
        case kNotDir: return 0x20;
        case kAccessError: return 0x40;
        case kPermissionError: return 0x80;
        case -11: return 0x100;  // file too big
        case kStorageFull: return 0x200;
        case kUnsupported: return 0x400;
        case -13: return 0x800;  // journal full
        default: return 0;       // media errors and the like: never let through
    }
}

const char* status_name(int32_t status) {
    switch (status) {
        case kMax: return "too many open";
        case kAlreadyOpen: return "already open";
        case kExists: return "already exists";
        case kNotFound: return "not found";
        case kNotFile: return "not a file";
        case kNotDir: return "not a folder";
        case kAccessError: return "access error";
        case kPermissionError: return "permission error";
        case kStorageFull: return "storage full";
        case kUnsupported: return "unsupported";
        case kMediaError: return "media error";
        default: return "error";
    }
}

char lower(char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + 32) : ch; }
std::string lower(std::string s) {
    for (char& ch : s) ch = lower(ch);
    return s;
}

// ---------------------------------------------------------------- volumes

struct Node {
    bool dir = false;
    uint64_t size = 0;
};

class File {
public:
    virtual ~File() = default;
    virtual uint64_t size() = 0;
    // Bytes read (fewer at the end), or -1 on an error.
    virtual int64_t read(uint64_t at, uint8_t* out, uint32_t n) = 0;
    virtual int64_t write(uint64_t, const uint8_t*, uint32_t) { return -1; }
    virtual bool truncate(uint64_t) { return false; }
    virtual bool flush() { return true; }
};

class Volume {
public:
    virtual ~Volume() = default;
    virtual bool writable() const { return false; }
    // `path` is relative to the volume, '/' separated, without a leading '/'.
    virtual std::optional<Node> stat(const std::string& path) = 0;
    virtual std::unique_ptr<File> open(const std::string& path, bool write, bool create, bool truncate, int32_t& status) = 0;
    virtual bool list(const std::string& path, std::vector<std::pair<std::string, Node>>& out) = 0;
    virtual int32_t make_dir(const std::string&) { return kPermissionError; }
    virtual int32_t remove(const std::string&) { return kPermissionError; }
    virtual int32_t rename(const std::string&, const std::string&) { return kPermissionError; }
    virtual uint64_t free_space() { return 0; }
};

// A folder of the title's in a .wua. The archive is shared (one reader, one
// block cache): reads take its lock.
class WuaVolume : public Volume {
public:
    WuaVolume(std::shared_ptr<Wua> wua, std::shared_ptr<std::mutex> lock, std::string root)
        : wua_(std::move(wua)), lock_(std::move(lock)), root_(std::move(root)) {
        // Every entry under the root, by its lower-case path.
        const std::string prefix = lower(root_) + "/";
        for (const Wua::Entry& e : wua_->entries()) {
            const std::string l = lower(e.path);
            if (l == lower(root_)) continue;
            if (!l.starts_with(prefix)) continue;
            entries_[l.substr(prefix.size())] = &e;
        }
    }
    std::optional<Node> stat(const std::string& path) override {
        if (path.empty()) return Node{true, 0};
        const auto it = entries_.find(lower(path));
        if (it == entries_.end()) return std::nullopt;
        return Node{!it->second->file, it->second->size};
    }
    std::unique_ptr<File> open(const std::string& path, bool write, bool, bool, int32_t& status) override {
        if (write) {  // a read-only volume, whether or not the file is there
            status = kPermissionError;
            return nullptr;
        }
        const auto it = entries_.find(lower(path));
        if (it == entries_.end()) {
            status = kNotFound;
            return nullptr;
        }
        if (!it->second->file) {
            status = kNotFile;
            return nullptr;
        }
        struct WuaFile : File {
            WuaVolume* v;
            const Wua::Entry* e;
            uint64_t size() override { return e->size; }
            int64_t read(uint64_t at, uint8_t* out, uint32_t n) override {
                if (at >= e->size) return 0;
                const uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(n, e->size - at));
                const std::lock_guard g(*v->lock_);
                return v->wua_->read(*e, at, std::span(out, take)) ? take : -1;
            }
        };
        auto f = std::make_unique<WuaFile>();
        f->v = this;
        f->e = it->second;
        status = kOk;
        return f;
    }
    bool list(const std::string& path, std::vector<std::pair<std::string, Node>>& out) override {
        const std::string dir = lower(path);
        if (!dir.empty()) {
            const auto it = entries_.find(dir);
            if (it == entries_.end() || it->second->file) return false;
        }
        const std::string prefix = dir.empty() ? "" : dir + "/";
        for (const auto& [l, e] : entries_) {
            if (!l.starts_with(prefix) || l.find('/', prefix.size()) != std::string::npos) continue;
            out.emplace_back(e->path.substr(e->path.rfind('/') + 1), Node{!e->file, e->size});
        }
        return true;
    }

private:
    std::shared_ptr<Wua> wua_;
    std::shared_ptr<std::mutex> lock_;
    std::string root_;
    std::map<std::string, const Wua::Entry*> entries_;
};

// A folder on the host: a dump's (read-only) or the saves' (read and write).
class HostVolume : public Volume {
public:
    HostVolume(fs::path root, bool writable) : root_(std::move(root)), writable_(writable) {}
    bool writable() const override { return writable_; }

    // The host path for a volume path, its names matched without regard to
    // case where the host's file system minds it. Missing names are kept as
    // given (for creating).
    fs::path resolve(const std::string& path) const {
        fs::path p = root_;
        size_t at = 0;
        while (at < path.size()) {
            size_t end = path.find('/', at);
            if (end == std::string::npos) end = path.size();
            const std::string name = path.substr(at, end - at);
            at = end + 1;
            if (name.empty() || name == ".") continue;
            std::error_code ec;
            if (fs::exists(p / name, ec)) {
                p /= name;
                continue;
            }
            fs::path found;
            for (fs::directory_iterator it(p, ec), e; !ec && it != e; it.increment(ec))
                if (lower(qilin::utf8_path(it->path().filename())) == lower(name)) found = it->path();
            p = found.empty() ? p / name : found;
        }
        return p;
    }
    std::optional<Node> stat(const std::string& path) override {
        std::error_code ec;
        const fs::path p = resolve(path);
        const auto st = fs::status(p, ec);
        if (ec || !fs::exists(st)) return std::nullopt;
        if (fs::is_directory(st)) return Node{true, 0};
        return Node{false, static_cast<uint64_t>(fs::file_size(p, ec))};
    }
    std::unique_ptr<File> open(const std::string& path, bool write, bool create, bool truncate, int32_t& status) override {
        if (write && !writable_) {
            status = kPermissionError;
            return nullptr;
        }
        const fs::path p = resolve(path);
        std::error_code ec;
        const bool exists = fs::exists(p, ec);
        if (exists && fs::is_directory(p, ec)) {
            status = kNotFile;
            return nullptr;
        }
        if (!exists && !create) {
            status = kNotFound;
            return nullptr;
        }
        if (!exists && !fs::is_directory(p.parent_path(), ec)) {
            status = kNotFound;
            return nullptr;
        }
        std::ios::openmode mode = std::ios::binary | std::ios::in;
        if (write) mode |= std::ios::out;
        if (truncate || !exists) mode |= std::ios::trunc;
        struct HostFile : File {
            std::fstream f;
            fs::path path;
            bool writing = false;
            uint64_t size() override {
                f.clear();
                f.seekg(0, std::ios::end);
                return static_cast<uint64_t>(f.tellg());
            }
            int64_t read(uint64_t at, uint8_t* out, uint32_t n) override {
                f.clear();
                f.seekg(static_cast<std::streamoff>(at));
                f.read(reinterpret_cast<char*>(out), n);
                return f.bad() ? -1 : f.gcount();
            }
            int64_t write(uint64_t at, const uint8_t* in, uint32_t n) override {
                f.clear();
                f.seekp(static_cast<std::streamoff>(at));
                f.write(reinterpret_cast<const char*>(in), n);
                return f.bad() ? -1 : n;
            }
            bool flush() override { return static_cast<bool>(f.flush()); }
            bool truncate(uint64_t n) override {
                if (!writing) return false;
                f.flush();
                f.close();
                std::error_code ec;
                fs::resize_file(path, n, ec);
                f.open(path, std::ios::binary | std::ios::in | std::ios::out);
                return !ec && f.good();
            }
        };
        auto f = std::make_unique<HostFile>();
        f->path = p;
        f->writing = write;
        f->f.open(p, mode);
        if (!f->f) {
            status = kAccessError;
            return nullptr;
        }
        status = kOk;
        return f;
    }
    bool list(const std::string& path, std::vector<std::pair<std::string, Node>>& out) override {
        std::error_code ec;
        const fs::path p = resolve(path);
        if (!fs::is_directory(p, ec)) return false;
        for (fs::directory_iterator it(p, ec), e; !ec && it != e; it.increment(ec)) {
            const bool dir = it->is_directory(ec);
            out.emplace_back(qilin::utf8_path(it->path().filename()), Node{dir, dir ? 0 : static_cast<uint64_t>(it->file_size(ec))});
        }
        std::ranges::sort(out, {}, &std::pair<std::string, Node>::first);
        return true;
    }
    int32_t make_dir(const std::string& path) override {
        if (!writable_) return kPermissionError;
        const fs::path p = resolve(path);
        std::error_code ec;
        if (fs::exists(p, ec)) return kExists;
        if (!fs::is_directory(p.parent_path(), ec)) return kNotFound;
        return fs::create_directory(p, ec) ? kOk : kAccessError;
    }
    int32_t remove(const std::string& path) override {
        if (!writable_) return kPermissionError;
        const fs::path p = resolve(path);
        std::error_code ec;
        if (!fs::exists(p, ec)) return kNotFound;
        if (fs::is_directory(p, ec) && !fs::is_empty(p, ec)) return kAccessError;
        return fs::remove(p, ec) ? kOk : kAccessError;
    }
    int32_t rename(const std::string& from, const std::string& to) override {
        if (!writable_) return kPermissionError;
        const fs::path a = resolve(from), b = resolve(to);
        std::error_code ec;
        if (!fs::exists(a, ec)) return kNotFound;
        if (fs::exists(b, ec)) return kExists;
        fs::rename(a, b, ec);
        return ec ? kAccessError : kOk;
    }
    uint64_t free_space() override {
        std::error_code ec;
        const auto info = fs::space(root_, ec);
        return ec ? 0 : info.available;
    }

private:
    fs::path root_;
    bool writable_;
};

// ---------------------------------------------------------------- state

std::mutex g_mutex;  // everything below
std::map<std::string, std::unique_ptr<Volume>> g_volumes;  // by name under /vol
fs::path g_save_folder;

struct OpenFile {
    Volume* volume;
    std::unique_ptr<File> file;
    uint64_t pos = 0;
    bool read = false, write = false, append = false;
};
struct OpenDir {
    std::vector<std::pair<std::string, Node>> entries;
    size_t next = 0;
};
std::map<uint32_t, OpenFile> g_files;
std::map<uint32_t, OpenDir> g_dirs;
uint32_t g_next_handle = 1;
struct Client {
    std::string cwd = "/vol/content";
    int32_t last_error = 0;
};
std::map<uint32_t, Client> g_clients;

// "/vol/<volume>/<path>", from a path the program gives (relative to the
// client's current folder, with . and .. resolved).
bool split(const std::string& cwd, const std::string& given, Volume*& volume, std::string& path) {
    std::string full = given.starts_with("/") ? given : cwd + "/" + given;
    std::vector<std::string> parts;
    size_t at = 0;
    while (at <= full.size()) {
        size_t end = full.find('/', at);
        if (end == std::string::npos) end = full.size();
        const std::string name = full.substr(at, end - at);
        at = end + 1;
        if (name.empty() || name == ".") continue;
        if (name == "..") {
            if (!parts.empty()) parts.pop_back();
            continue;
        }
        parts.push_back(name);
    }
    if (parts.size() < 2 || lower(parts[0]) != "vol") return false;
    const auto it = g_volumes.find(lower(parts[1]));
    if (it == g_volumes.end()) return false;
    volume = it->second.get();
    path.clear();
    for (size_t i = 2; i < parts.size(); ++i) path += (path.empty() ? "" : "/") + parts[i];
    return true;
}

// nn_save's calls name a file within an account's save folder: the path the
// file system is to use is made on the host and passed in place of a guest
// address as one of these (never an address: the top of the address space
// isn't memory a program can have).
constexpr uint32_t kHostPath[2] = {0xFFFFFF00u, 0xFFFFFF10u};
thread_local std::string g_host_path[2];

std::string path_arg(rt::Cpu& c, uint32_t a) {
    for (int i = 0; i < 2; ++i)
        if (a == kHostPath[i]) return g_host_path[i];
    std::string s;
    for (uint32_t i = 0; i < kMaxPath; ++i) {
        if (!rt::mapped(a + i, 1)) rt::fatal(&c, "a file path at %08X that runs out of memory", a);
        const char ch = static_cast<char>(rt::peek8(a + i));
        if (!ch) return s;
        s += ch;
    }
    rt::fatal(&c, "a file path at %08X longer than the file system's limit", a);
}

void put_stat(uint32_t a, const Node& n) {
    std::memset(rt::guest_ptr(a), 0, kStatSize);
    rt::poke32(a + 0x00, n.dir ? kStatDirectory : kStatFile);
    rt::poke32(a + 0x04, n.dir ? 0x777 : 0x666);
    rt::poke32(a + 0x10, static_cast<uint32_t>(std::min<uint64_t>(n.size, 0xFFFFFFFFu)));
    rt::poke32(a + 0x14, static_cast<uint32_t>(std::min<uint64_t>((n.size + 0x3FFF) & ~uint64_t{0x3FFF}, 0xFFFFFFFFu)));
}

// The arguments of a call: r3-r10, then the stack (from 8 bytes above r1).
uint32_t arg(rt::Cpu& c, unsigned i) { return i < 8 ? c.r[3 + i] : rt::peek32(c.r[1] + 8 + 4 * (i - 8)); }

// ---------------------------------------------------------------- the commands
// Each takes the call's arguments from the third (after the client and the
// command block) and returns what the call returns: a status, or for reads
// and writes the number of elements on success.

using Args = std::vector<uint32_t>;  // from the third argument on
using Command = int32_t (*)(rt::Cpu& c, Client& client, const Args& a);

// A path the program asks after that isn't there: often expected (a program
// looks for optional files), so logged once, not stopped at.
int32_t not_found(const std::string& path) {
    static std::mutex lock;
    static std::set<std::string> seen;
    const std::lock_guard hold(lock);
    if (seen.insert(path).second) rt::log("fs: no %s", path.c_str());
    return kNotFound;
}

int32_t cmd_open_file(rt::Cpu& c, Client& client, const Args& a) {
    const std::string path = path_arg(c, a[0]), mode = path_arg(c, a[1]);
    const uint32_t handle_out = a[2];
    Volume* v = nullptr;
    std::string rel;
    if (!split(client.cwd, path, v, rel)) return not_found(path);
    const bool plus = mode.find('+') != std::string::npos;
    bool read = false, write = false, create = false, truncate = false, append = false;
    switch (mode.empty() ? 'r' : mode[0]) {
        case 'r': read = true, write = plus; break;
        case 'w': write = true, read = plus, create = true, truncate = true; break;
        case 'a': write = true, read = plus, create = true, append = true; break;
        default: rt::fatal(&c, "FSOpenFile(\"%s\") with mode \"%s\"", path.c_str(), mode.c_str());
    }
    int32_t status = kOk;
    auto file = v->open(rel, write, create, truncate, status);
    if (!file) return status == kNotFound ? not_found(path) : status;
    const uint32_t h = g_next_handle++;
    OpenFile& f = g_files[h];
    f.volume = v;
    f.file = std::move(file);
    f.read = read, f.write = write, f.append = append;
    if (append) f.pos = f.file->size();
    rt::poke32(handle_out, h);
    return kOk;
}

OpenFile* file_of(rt::Cpu& c, uint32_t h, const char* what) {
    const auto it = g_files.find(h);
    if (it == g_files.end()) rt::fatal(&c, "%s on file handle %u, which isn't open", what, h);
    return &it->second;
}

int32_t cmd_close_file(rt::Cpu& c, Client&, const Args& a) {
    OpenFile* f = file_of(c, a[0], "FSCloseFile");
    f->file->flush();
    g_files.erase(a[0]);
    return kOk;
}

// (buffer, size, count, handle, flag) and WithPos: (buffer, size, count, pos, handle, flag)
int32_t read_or_write(rt::Cpu& c, const Args& a, bool with_pos, bool write) {
    const uint32_t buffer = a[0], size = a[1], count = a[2];
    const uint32_t handle = with_pos ? a[4] : a[3];
    OpenFile* f = file_of(c, handle, write ? "FSWriteFile" : "FSReadFile");
    if (write ? !f->write : !f->read) return kAccessError;
    const uint64_t bytes = uint64_t{size} * count;
    if (bytes > 0xFFFFFFFFu || (bytes && !rt::mapped(buffer, static_cast<uint32_t>(bytes))))
        rt::fatal(&c, "%s of %u x %u bytes at %08X, which isn't all memory", write ? "FSWriteFile" : "FSReadFile", size, count,
                  buffer);
    uint64_t pos = with_pos ? a[3] : f->pos;
    if (write && f->append) pos = f->file->size();
    const int64_t done = write ? f->file->write(pos, rt::guest_ptr(buffer), static_cast<uint32_t>(bytes))
                               : f->file->read(pos, rt::guest_ptr(buffer), static_cast<uint32_t>(bytes));
    if (done < 0) return kMediaError;
    f->pos = pos + static_cast<uint64_t>(done);
    return size ? static_cast<int32_t>(static_cast<uint64_t>(done) / size) : 0;
}
int32_t cmd_read(rt::Cpu& c, Client&, const Args& a) { return read_or_write(c, a, false, false); }
int32_t cmd_read_pos(rt::Cpu& c, Client&, const Args& a) { return read_or_write(c, a, true, false); }
int32_t cmd_write(rt::Cpu& c, Client&, const Args& a) { return read_or_write(c, a, false, true); }
int32_t cmd_write_pos(rt::Cpu& c, Client&, const Args& a) { return read_or_write(c, a, true, true); }

int32_t cmd_get_pos(rt::Cpu& c, Client&, const Args& a) {
    rt::poke32(a[1], static_cast<uint32_t>(file_of(c, a[0], "FSGetPosFile")->pos));
    return kOk;
}
int32_t cmd_set_pos(rt::Cpu& c, Client&, const Args& a) {
    file_of(c, a[0], "FSSetPosFile")->pos = a[1];
    return kOk;
}
int32_t cmd_stat_file(rt::Cpu& c, Client&, const Args& a) {
    OpenFile* f = file_of(c, a[0], "FSGetStatFile");
    put_stat(a[1], Node{false, f->file->size()});
    return kOk;
}
int32_t cmd_is_eof(rt::Cpu& c, Client&, const Args& a) {
    OpenFile* f = file_of(c, a[0], "FSGetEof");
    return f->pos >= f->file->size() ? kEnd : kOk;
}
int32_t cmd_flush(rt::Cpu& c, Client&, const Args& a) {
    return file_of(c, a[0], "FSFlushFile")->file->flush() ? kOk : kMediaError;
}
int32_t cmd_truncate(rt::Cpu& c, Client&, const Args& a) {
    OpenFile* f = file_of(c, a[0], "FSTruncateFile");
    return f->write && f->file->truncate(f->pos) ? kOk : kAccessError;
}

int32_t cmd_stat(rt::Cpu& c, Client& client, const Args& a) {
    Volume* v = nullptr;
    std::string rel;
    const std::string path = path_arg(c, a[0]);
    if (!split(client.cwd, path, v, rel)) return not_found(path);
    const auto n = v->stat(rel);
    if (!n) return not_found(path);
    put_stat(a[1], *n);
    return kOk;
}

int32_t cmd_open_dir(rt::Cpu& c, Client& client, const Args& a) {
    Volume* v = nullptr;
    std::string rel;
    if (!split(client.cwd, path_arg(c, a[0]), v, rel)) return kNotFound;
    const auto n = v->stat(rel);
    if (!n) return kNotFound;
    if (!n->dir) return kNotDir;
    OpenDir d;
    if (!v->list(rel, d.entries)) return kNotFound;
    const uint32_t h = g_next_handle++;
    g_dirs[h] = std::move(d);
    rt::poke32(a[1], h);
    return kOk;
}
OpenDir* dir_of(rt::Cpu& c, uint32_t h, const char* what) {
    const auto it = g_dirs.find(h);
    if (it == g_dirs.end()) rt::fatal(&c, "%s on folder handle %u, which isn't open", what, h);
    return &it->second;
}
int32_t cmd_read_dir(rt::Cpu& c, Client&, const Args& a) {
    OpenDir* d = dir_of(c, a[0], "FSReadDir");
    if (d->next >= d->entries.size()) return kEnd;
    const auto& [name, node] = d->entries[d->next++];
    std::memset(rt::guest_ptr(a[1]), 0, kEntrySize);
    put_stat(a[1], node);
    std::memcpy(rt::guest_ptr(a[1] + kStatSize), name.c_str(), std::min<size_t>(name.size(), 255));
    return kOk;
}
int32_t cmd_rewind_dir(rt::Cpu& c, Client&, const Args& a) {
    dir_of(c, a[0], "FSRewindDir")->next = 0;
    return kOk;
}
int32_t cmd_close_dir(rt::Cpu& c, Client&, const Args& a) {
    dir_of(c, a[0], "FSCloseDir");
    g_dirs.erase(a[0]);
    return kOk;
}

int32_t cmd_make_dir(rt::Cpu& c, Client& client, const Args& a) {
    Volume* v = nullptr;
    std::string rel;
    if (!split(client.cwd, path_arg(c, a[0]), v, rel)) return kNotFound;
    return v->make_dir(rel);
}
int32_t cmd_remove(rt::Cpu& c, Client& client, const Args& a) {
    Volume* v = nullptr;
    std::string rel;
    if (!split(client.cwd, path_arg(c, a[0]), v, rel)) return kNotFound;
    return v->remove(rel);
}
int32_t cmd_rename(rt::Cpu& c, Client& client, const Args& a) {
    Volume *v = nullptr, *w = nullptr;
    std::string from, to;
    if (!split(client.cwd, path_arg(c, a[0]), v, from) || !split(client.cwd, path_arg(c, a[1]), w, to)) return kNotFound;
    if (v != w) return kUnsupported;
    return v->rename(from, to);
}
int32_t cmd_change_dir(rt::Cpu& c, Client& client, const Args& a) {
    const std::string path = path_arg(c, a[0]);
    Volume* v = nullptr;
    std::string rel;
    if (!split(client.cwd, path, v, rel)) return kNotFound;
    const auto n = v->stat(rel);
    if (!n) return kNotFound;
    if (!n->dir) return kNotDir;
    for (const auto& [name, vol] : g_volumes)
        if (vol.get() == v) client.cwd = "/vol/" + name + (rel.empty() ? "" : "/" + rel);
    return kOk;
}
// (path, uint64_t* out)
int32_t cmd_free_space(rt::Cpu& c, Client& client, const Args& a) {
    Volume* v = nullptr;
    std::string rel;
    if (!split(client.cwd, path_arg(c, a[0]), v, rel)) return kNotFound;
    const uint64_t free = v->free_space();
    rt::poke32(a[1], static_cast<uint32_t>(free >> 32));
    rt::poke32(a[1] + 4, static_cast<uint32_t>(free));
    return kOk;
}

// (path): the console commits a save folder's changes here; the host's
// files are written as they go.
int32_t cmd_flush_quota(rt::Cpu& c, Client& client, const Args& a) {
    Volume* v = nullptr;
    std::string rel;
    if (!split(client.cwd, path_arg(c, a[0]), v, rel)) return kNotFound;
    return v->writable() ? kOk : kPermissionError;
}

// ---------------------------------------------------------------- calls

// The asynchronous results, delivered by the app I/O thread.
struct Pending {
    uint32_t client, block, result;  // result: the FSAsyncResult in the block
    int32_t status;
};
std::deque<Pending> g_pending;
kernel::WaitQueue g_io_wait;
std::once_flag g_io_started;

void io_main(rt::Cpu& c, void*) {
    auto lk = kernel::lock();
    for (;;) {
        while (g_pending.empty()) kernel::wait(lk, g_io_wait, "file system results", 0);
        const Pending p = g_pending.front();
        g_pending.pop_front();
        lk.unlock();
        const uint32_t callback = rt::peek32(p.result + 0x00), param = rt::peek32(p.result + 0x04);
        c.r[3] = p.client;
        c.r[4] = p.block;
        c.r[5] = static_cast<uint32_t>(p.status);
        c.r[6] = param;
        c.lr = 0;
        rt::call(c, callback);
        lk.lock();
    }
}

void check_mask(rt::Cpu& c, const char* name, int32_t status, uint32_t mask, const Args& a) {
    if (status >= 0 || status == kEnd) return;
    if (flag_of(status) & mask) return;
    std::string detail;
    if (!a.empty() && (a[0] == kHostPath[0] || (rt::mapped(a[0], 1) && rt::peek8(a[0]) == '/')))
        detail = " (" + path_arg(c, a[0]) + ")";
    rt::fatal(&c, "%s%s: %s (status %d), which the program doesn't handle (error mask %08X): the console would stop here too",
              name, detail.c_str(), status_name(status), status, mask);
}

// A synchronous call: `n` arguments after the client and block, the error mask last.
// The arguments after the client and the block.
Args fs_args(rt::Cpu& c, unsigned n) {
    Args args;
    for (unsigned i = 0; i < n; ++i) args.push_back(arg(c, 2 + i));
    return args;
}

int32_t run(rt::Cpu& c, const char* name, Command cmd, const Args& args) {
    const uint32_t client = c.r[3];
    const std::lock_guard g(g_mutex);
    const auto it = g_clients.find(client);
    if (it == g_clients.end()) rt::fatal(&c, "%s with client %08X, which FSAddClient never added", name, client);
    const int32_t status = cmd(c, it->second, args);
    if (status < 0) it->second.last_error = status;
    return status;
}

// A call's result once its command has run: returned (synchronous) or
// reported after the call returns (asynchronous, `data` its FSAsyncData).
void finish_async(rt::Cpu& c, const char* name, int32_t status, uint32_t data) {
    const uint32_t client = c.r[3], block = c.r[4];
    const uint32_t result = block + kResultInBlock;
    const uint32_t callback = rt::peek32(data), param = rt::peek32(data + 4), queue = rt::peek32(data + 8);
    std::memset(rt::guest_ptr(result), 0, 0x28);
    rt::poke32(result + 0x00, callback);
    rt::poke32(result + 0x04, param);
    rt::poke32(result + 0x08, queue);
    rt::poke32(result + 0x0C, result);  // the message's data: this result
    rt::poke32(result + 0x18, kFsCmdAsync);
    rt::poke32(result + 0x1C, client);
    rt::poke32(result + 0x20, block);
    rt::poke32(result + 0x24, static_cast<uint32_t>(status));
    if (callback) {
        std::call_once(g_io_started, [] { kernel::create_system_thread("app I/O", 16, kernel::kAffinityAny, io_main, nullptr, 64 * 1024); });
        auto lk = kernel::lock();
        g_pending.push_back({client, block, result, status});
        kernel::wake_one(g_io_wait);
    } else if (queue) {
        if (!post_message(queue, result + 0x0C)) rt::fatal(&c, "%s: its message queue %08X is full", name, queue);
    } else {
        rt::fatal(&c, "%s with neither a callback nor a message queue for its result", name);
    }
    c.r[3] = kOk;
}

// FS<call>(client, block, N arguments, mask) and FS<call>Async(..., mask, data).
template <const char* Name, Command Cmd, unsigned N>
void sync_call(rt::Cpu& c) {
    const Args args = fs_args(c, N);
    const int32_t status = run(c, Name, Cmd, args);
    check_mask(c, Name, status, arg(c, 2 + N), args);
    c.r[3] = static_cast<uint32_t>(status);
}
template <const char* Name, Command Cmd, unsigned N>
void async_call(rt::Cpu& c) {
    const Args args = fs_args(c, N);
    const int32_t status = run(c, Name, Cmd, args);
    check_mask(c, Name, status, arg(c, 2 + N), args);
    finish_async(c, Name, status, arg(c, 3 + N));
}

// ---------------------------------------------------------------- nn_save
// SAVE<call>(client, block, account, ...) is FS<call> with the paths (the
// first P arguments after the account; P = 0: one, the account's folder
// itself, is put before them) within the account's save folder:
// /vol/save/<the account's persistent ID> (accounts 1-12), or
// /vol/save/common (0xFF, the title's shared saves).

std::string account_folder(rt::Cpu& c, uint32_t account) {
    if (account == 0xFF) return "/vol/save/common";
    if (account < 1 || account > 12) rt::fatal(&c, "a save call for account slot %u, which isn't one (1-12, or 0xFF)", account);
    char id[32];
    std::snprintf(id, sizeof id, "/vol/save/%08x", 0x80000000u + account);
    return id;
}

template <unsigned N, unsigned P>
Args save_args(rt::Cpu& c) {
    const std::string folder = account_folder(c, arg(c, 2));
    Args args;
    if constexpr (P == 0) {
        g_host_path[0] = folder;
        args.push_back(kHostPath[0]);
    }
    for (unsigned i = 0; args.size() < N; ++i) {
        uint32_t a = arg(c, 3 + i);
        if (i < P) {
            const std::string given = path_arg(c, a);
            g_host_path[i] = folder + (given.starts_with("/") ? "" : "/") + given;
            a = kHostPath[i];
        }
        args.push_back(a);
    }
    return args;
}
// The mask comes after the account and the call's own arguments.
template <unsigned N, unsigned P>
constexpr unsigned save_mask_at = 3 + (P == 0 ? N - 1 : N);

template <const char* Name, Command Cmd, unsigned N, unsigned P>
void save_sync(rt::Cpu& c) {
    const Args args = save_args<N, P>(c);
    const int32_t status = run(c, Name, Cmd, args);
    check_mask(c, Name, status, arg(c, save_mask_at<N, P>), args);
    c.r[3] = static_cast<uint32_t>(status);
}
template <const char* Name, Command Cmd, unsigned N, unsigned P>
void save_async(rt::Cpu& c) {
    const Args args = save_args<N, P>(c);
    const int32_t status = run(c, Name, Cmd, args);
    check_mask(c, Name, status, arg(c, save_mask_at<N, P>), args);
    finish_async(c, Name, status, arg(c, save_mask_at<N, P> + 1));
}

#define FS_CALLS(X)                                     \
    X(FSOpenFile, cmd_open_file, 3)                     \
    X(FSCloseFile, cmd_close_file, 1)                   \
    X(FSReadFile, cmd_read, 5)                          \
    X(FSReadFileWithPos, cmd_read_pos, 6)               \
    X(FSWriteFile, cmd_write, 5)                        \
    X(FSWriteFileWithPos, cmd_write_pos, 6)             \
    X(FSGetPosFile, cmd_get_pos, 2)                     \
    X(FSSetPosFile, cmd_set_pos, 2)                     \
    X(FSGetStatFile, cmd_stat_file, 2)                  \
    X(FSGetEof, cmd_is_eof, 1)                          \
    X(FSFlushFile, cmd_flush, 1)                        \
    X(FSTruncateFile, cmd_truncate, 1)                  \
    X(FSGetStat, cmd_stat, 2)                           \
    X(FSOpenDir, cmd_open_dir, 2)                       \
    X(FSReadDir, cmd_read_dir, 2)                       \
    X(FSRewindDir, cmd_rewind_dir, 1)                   \
    X(FSCloseDir, cmd_close_dir, 1)                     \
    X(FSMakeDir, cmd_make_dir, 1)                       \
    X(FSRemove, cmd_remove, 1)                          \
    X(FSRename, cmd_rename, 2)                          \
    X(FSChangeDir, cmd_change_dir, 1)                   \
    X(FSGetFreeSpaceSize, cmd_free_space, 2)            \
    X(FSFlushQuota, cmd_flush_quota, 1)

#define DECLARE_NAMES(name, cmd, n)            \
    constexpr char k_##name[] = #name;         \
    constexpr char k_##name##Async[] = #name "Async";
FS_CALLS(DECLARE_NAMES)

// nn_save's: the name, the FS command, its argument count, the paths among them.
#define SAVE_CALLS(X)                                   \
    X(SAVEOpenFile, cmd_open_file, 3, 1)                \
    X(SAVEGetStat, cmd_stat, 2, 1)                      \
    X(SAVEOpenDir, cmd_open_dir, 2, 1)                  \
    X(SAVEMakeDir, cmd_make_dir, 1, 1)                  \
    X(SAVERemove, cmd_remove, 1, 1)                     \
    X(SAVERename, cmd_rename, 2, 2)                     \
    X(SAVEChangeDir, cmd_change_dir, 1, 1)              \
    X(SAVEGetFreeSpaceSize, cmd_free_space, 2, 0)       \
    X(SAVEFlushQuota, cmd_flush_quota, 1, 0)
#define DECLARE_SAVE_NAMES(name, cmd, n, p) DECLARE_NAMES(name, cmd, n)
SAVE_CALLS(DECLARE_SAVE_NAMES)
#undef DECLARE_SAVE_NAMES
#undef DECLARE_NAMES

void FSInit(rt::Cpu&) {}
void FSShutdown(rt::Cpu&) {}
// FSStatus FSAddClient(FSClient*, FSErrorFlag), and Ex (with an attach parameter).
void FSAddClient(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_clients[c.r[3]] = Client{};
    c.r[3] = kOk;
}
void FSDelClient(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_clients.erase(c.r[3]);
    c.r[3] = kOk;
}
void FSGetClientNum(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    c.r[3] = static_cast<uint32_t>(g_clients.size());
}
void FSInitCmdBlock(rt::Cpu& c) { std::memset(rt::guest_ptr(c.r[3]), 0, 0xA80); }
void FSSetCmdPriority(rt::Cpu& c) { c.r[3] = kOk; }  // one command at a time here: nothing to order
// FSStatus FSGetCwd(FSClient*, FSCmdBlock*, char* out, uint32_t size, FSErrorFlag)
void FSGetCwd(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    const std::string& cwd = g_clients[c.r[3]].cwd;
    const uint32_t out = c.r[5], size = c.r[6];
    if (size == 0) {
        c.r[3] = static_cast<uint32_t>(kMax);
        return;
    }
    const size_t n = std::min<size_t>(cwd.size(), size - 1);
    std::memcpy(rt::guest_ptr(out), cwd.data(), n);
    rt::poke8(out + static_cast<uint32_t>(n), 0);
    c.r[3] = kOk;
}
// FSAsyncResult* FSGetAsyncResult(OSMessage*): the result a message carries.
void FSGetAsyncResult(rt::Cpu& c) { c.r[3] = rt::peek32(c.r[3]); }
// FSVolumeState FSGetVolumeState(FSClient*): always ready.
void FSGetVolumeState(rt::Cpu& c) { c.r[3] = 1; }
void FSGetLastError(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    c.r[3] = static_cast<uint32_t>(g_clients[c.r[3]].last_error);
}
void FSSetStateChangeNotification(rt::Cpu&) {}  // the volumes never change state

// SAVEStatus SAVEInit(void), SAVEShutdown: the save volume is always there.
void SAVEInit(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    std::error_code ec;
    fs::create_directories(g_save_folder / "common", ec);
    c.r[3] = kOk;
}
void SAVEShutdown(rt::Cpu&) {}
// SAVEStatus SAVEInitSaveDir(uint8_t account): makes the account's folder.
void SAVEInitSaveDir(rt::Cpu& c) {
    const std::string folder = account_folder(c, c.r[3] & 0xFF);
    const std::lock_guard g(g_mutex);
    std::error_code ec;
    fs::create_directories(g_save_folder / folder.substr(std::string_view("/vol/save/").size()), ec);
    c.r[3] = static_cast<uint32_t>(ec ? kAccessError : kOk);
}
// SAVEStatus SAVEGetSharePath(uint8_t account, char* out, uint32_t size)
void SAVEGetSharePath(rt::Cpu& c) {
    const std::string folder = account_folder(c, c.r[3] & 0xFF);
    const uint32_t out = c.r[4], size = c.r[5];
    if (size <= folder.size()) {
        c.r[3] = static_cast<uint32_t>(kMax);
        return;
    }
    std::memcpy(rt::guest_ptr(out), folder.c_str(), folder.size() + 1);
    c.r[3] = kOk;
}

const rt::NativeEntry kFs[] = {
#define ENTRIES(name, cmd, n)                                    \
    {"coreinit", #name, sync_call<k_##name, cmd, n>},           \
    {"coreinit", #name "Async", async_call<k_##name##Async, cmd, n>},
    FS_CALLS(ENTRIES)
#undef ENTRIES
    {"coreinit", "FSInit", FSInit},
    {"coreinit", "FSShutdown", FSShutdown},
    {"coreinit", "FSAddClient", FSAddClient},
    {"coreinit", "FSAddClientEx", FSAddClient},
    {"coreinit", "FSDelClient", FSDelClient},
    {"coreinit", "FSGetClientNum", FSGetClientNum},
    {"coreinit", "FSInitCmdBlock", FSInitCmdBlock},
    {"coreinit", "FSSetCmdPriority", FSSetCmdPriority},
    {"coreinit", "FSGetCwd", FSGetCwd},
    {"coreinit", "FSGetAsyncResult", FSGetAsyncResult},
    {"coreinit", "FSGetVolumeState", FSGetVolumeState},
    {"coreinit", "FSGetLastError", FSGetLastError},
    {"coreinit", "FSSetStateChangeNotification", FSSetStateChangeNotification},
#define SAVE_ENTRIES(name, cmd, n, p)                              \
    {"nn_save", #name, save_sync<k_##name, cmd, n, p>},             \
    {"nn_save", #name "Async", save_async<k_##name##Async, cmd, n, p>},
    SAVE_CALLS(SAVE_ENTRIES)
#undef SAVE_ENTRIES
    {"nn_save", "SAVEInit", SAVEInit},
    {"nn_save", "SAVEShutdown", SAVEShutdown},
    {"nn_save", "SAVEInitSaveDir", SAVEInitSaveDir},
    {"nn_save", "SAVEGetSharePath", SAVEGetSharePath},
};

}  // namespace

void init_fs(const GameFiles& files, const fs::path& save_folder) {
    const std::lock_guard g(g_mutex);
    g_volumes.clear();
    if (files.wua) {
        auto lock = std::make_shared<std::mutex>();
        for (const char* v : {"content", "code", "meta"})
            g_volumes[v] = std::make_unique<WuaVolume>(files.wua, lock, files.title + "/" + v);
    } else if (!files.folder.empty()) {
        for (const char* v : {"content", "code", "meta"})
            g_volumes[v] = std::make_unique<HostVolume>(files.folder / v, false);
    }
    std::error_code ec;
    fs::create_directories(save_folder, ec);
    g_save_folder = save_folder;
    g_volumes["save"] = std::make_unique<HostVolume>(save_folder, true);
}

void provide_fs() { rt::provide(kFs); }

}  // namespace windwaker
