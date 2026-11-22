// coreinit's dynamic loading (OSDynLoad_*): a program asking for a Cafe OS
// library by name, and for its functions and variables by name.
//
// There is nothing to load: every library is the runtime's own code. A
// module handle stands for a library's name; a function found in it is the
// runtime's native function at an address in the native range, so calling
// it through the pointer reaches the same code an import does. A function
// the runtime has no code for yet is still found (the console's library has
// it), at an address that stops the program naming it when called: the same
// as an import nothing provides. A library that isn't one of the system's
// is not found, as on the console. Variables come from what the libraries
// provide as data (rt::data_export).
#include <cctype>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include "cafe.hpp"
#include "kernel.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;

namespace {

constexpr uint32_t kOk = 0, kModuleNotFound = 0xFFFFFFFAu, kInvalidModuleNamePtr = 0xBAD1000Fu,
                   kInvalidAcquirePtr = 0xBAD10011u, kEmptyModuleName = 0xBAD10012u, kInvalidAllocatorPtr = 0xBAD10017u;

// The Wii U's system libraries (the RPLs in its system title), by the name a
// program imports them with.
constexpr const char* kSystemLibraries[] = {
    "avm", "camera", "coreinit", "dc", "dmae", "drmapp", "erreula", "gx2", "h264", "lzma920", "mic", "nfc", "nio_prof",
    "nlibcurl", "nlibnss", "nlibnss2", "nn_ac", "nn_acp", "nn_act", "nn_aoc", "nn_boss", "nn_ccr", "nn_cmpt", "nn_dlp",
    "nn_ec", "nn_fp", "nn_hai", "nn_hpad", "nn_idbe", "nn_ndm", "nn_nets2", "nn_nfp", "nn_nim", "nn_olv", "nn_pdm",
    "nn_save", "nn_sl", "nn_spm", "nn_temp", "nn_uds", "nn_vctl", "nsysccr", "nsyshid", "nsyskbd", "nsysnet", "nsysuhs",
    "nsysuvd", "ntag", "padscore", "proc_ui", "sndcore2", "snd_core", "snd_user", "snduser2", "swkbd", "sysapp", "tcl",
    "tve", "uac", "uac_rpl", "usb_mic", "uvc", "uvd", "vpad", "vpadbase", "zlib125",
};

std::mutex g_mutex;
std::map<std::string, uint32_t> g_handles;  // by library: a word of system memory holding its index
std::map<uint32_t, std::string> g_names;    // by handle
std::map<std::string, uint32_t> g_refs;     // acquisitions not yet released
uint32_t g_alloc = 0, g_free = 0;           // OSDynLoad_SetAllocator's
uint32_t g_tls_alloc = 0, g_tls_free = 0;   // OSDynLoad_SetTLSAllocator's

std::string guest_string(rt::Cpu& c, uint32_t a, const char* what) {
    std::string s;
    for (uint32_t i = 0; i < 256; ++i) {
        if (!rt::mapped(a + i, 1)) rt::fatal(&c, "%s at %08X runs out of memory", what, a);
        const char ch = static_cast<char>(rt::peek8(a + i));
        if (!ch) return s;
        s += ch;
    }
    rt::fatal(&c, "%s at %08X is longer than 255 bytes", what, a);
}

// "coreinit", "coreinit.rpl", "CoreInit": all one library.
std::string library_name(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (s.ends_with(".rpl")) s.resize(s.size() - 4);
    return s;
}

bool is_system_library(const std::string& name) {
    for (const char* l : kSystemLibraries)
        if (name == l) return true;
    return false;
}

uint32_t handle_of(const std::string& library) {
    const auto it = g_handles.find(library);
    if (it != g_handles.end()) return it->second;
    const uint32_t h = kernel::system_alloc(16);
    rt::poke32(h, static_cast<uint32_t>(g_handles.size() + 1));
    g_handles[library] = h;
    g_names[h] = library;
    return h;
}

// OSDynLoad_Error OSDynLoad_Acquire(const char* name, OSDynLoad_Module* out)
void OSDynLoad_Acquire(rt::Cpu& c) {
    const uint32_t name_at = c.r[3], out = c.r[4];
    if (!name_at) {
        c.r[3] = kInvalidModuleNamePtr;
        return;
    }
    if (!out) {
        c.r[3] = kInvalidAcquirePtr;
        return;
    }
    const std::string given = guest_string(c, name_at, "OSDynLoad_Acquire's library name");
    if (given.empty()) {
        c.r[3] = kEmptyModuleName;
        return;
    }
    const std::string library = library_name(given);
    if (!is_system_library(library)) {
        rt::log("OSDynLoad_Acquire(\"%s\"): not one of the system's libraries", given.c_str());
        c.r[3] = kModuleNotFound;
        return;
    }
    const std::lock_guard g(g_mutex);
    rt::poke32(out, handle_of(library));
    ++g_refs[library];
    c.r[3] = kOk;
}

// OSDynLoad_Error OSDynLoad_IsModuleLoaded(const char* name, OSDynLoad_Module* out):
// every system library is (they are all part of the runtime).
void OSDynLoad_IsModuleLoaded(rt::Cpu& c) {
    const std::string library = library_name(guest_string(c, c.r[3], "OSDynLoad_IsModuleLoaded's library name"));
    const uint32_t out = c.r[4];
    const std::lock_guard g(g_mutex);
    if (out) rt::poke32(out, is_system_library(library) ? handle_of(library) : 0);
    c.r[3] = is_system_library(library) ? kOk : kModuleNotFound;
}

const std::string& library_of(rt::Cpu& c, uint32_t handle, const char* call) {
    const auto it = g_names.find(handle);
    if (it == g_names.end()) rt::fatal(&c, "%s with module %08X, which OSDynLoad_Acquire never gave", call, handle);
    return it->second;
}

void OSDynLoad_Release(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    const std::string& library = library_of(c, c.r[3], "OSDynLoad_Release");
    uint32_t& refs = g_refs[library];
    if (refs == 0) rt::fatal(&c, "OSDynLoad_Release of %s more times than it was acquired", library.c_str());
    --refs;
}

// OSDynLoad_Error OSDynLoad_FindExport(OSDynLoad_Module, BOOL isData, const char* name, void** out)
void OSDynLoad_FindExport(rt::Cpu& c) {
    const uint32_t handle = c.r[3], is_data = c.r[4], out = c.r[6];
    const std::string name = guest_string(c, c.r[5], "OSDynLoad_FindExport's name");
    std::string library;
    {
        const std::lock_guard g(g_mutex);
        library = library_of(c, handle, "OSDynLoad_FindExport");
    }
    uint32_t address = 0;
    if (is_data) {
        address = rt::data_export(library.c_str(), name.c_str(), [](uint32_t size) { return kernel::system_alloc(size, 8); });
        // A variable the runtime has no value for can't stand in for one the
        // console's library has: stop here rather than hand out a wrong one.
        if (!address)
            rt::fatal(&c, "OSDynLoad_FindExport: the variable %s (%s), which the runtime has no value for yet", name.c_str(),
                      library.c_str());
    } else if (const rt::Native fn = rt::find_native(library.c_str(), name.c_str())) {
        address = rt::native_address(fn, name.c_str());
    } else {
        // Said when it's looked up (calling it stops the program): what to provide next.
        rt::log("OSDynLoad_FindExport: %s (%s) has no native code yet", name.c_str(), library.c_str());
        address = rt::missing_native_address(name + " (" + library + "), found with OSDynLoad_FindExport");
    }
    if (out) rt::poke32(out, address);
    c.r[3] = kOk;
}

// OSDynLoad_Error OSDynLoad_GetModuleName(OSDynLoad_Module, char* out, int32_t* size)
void OSDynLoad_GetModuleName(rt::Cpu& c) {
    std::string library;
    {
        const std::lock_guard g(g_mutex);
        library = library_of(c, c.r[3], "OSDynLoad_GetModuleName");
    }
    const uint32_t out = c.r[4], size_at = c.r[5];
    const uint32_t size = size_at ? rt::peek32(size_at) : 0;
    if (size_at) rt::poke32(size_at, static_cast<uint32_t>(library.size() + 1));
    if (!out || size <= library.size()) {
        c.r[3] = kInvalidModuleNamePtr;
        return;
    }
    std::memcpy(rt::guest_ptr(out), library.c_str(), library.size() + 1);
    c.r[3] = kOk;
}

// The allocator OSDynLoad would load a program's own libraries with, and
// the one for thread-local storage. Kept and given back; this runtime loads
// nothing with them.
void OSDynLoad_SetAllocator(rt::Cpu& c) {
    if (!c.r[3] || !c.r[4]) {
        c.r[3] = kInvalidAllocatorPtr;
        return;
    }
    const std::lock_guard g(g_mutex);
    g_alloc = c.r[3], g_free = c.r[4];
    c.r[3] = kOk;
}
void OSDynLoad_GetAllocator(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    if (c.r[3]) rt::poke32(c.r[3], g_alloc);
    if (c.r[4]) rt::poke32(c.r[4], g_free);
    c.r[3] = kOk;
}
void OSDynLoad_SetTLSAllocator(rt::Cpu& c) {
    if (!c.r[3] || !c.r[4]) {
        c.r[3] = kInvalidAllocatorPtr;
        return;
    }
    const std::lock_guard g(g_mutex);
    g_tls_alloc = c.r[3], g_tls_free = c.r[4];
    c.r[3] = kOk;
}
void OSDynLoad_GetTLSAllocator(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    if (c.r[3]) rt::poke32(c.r[3], g_tls_alloc);
    if (c.r[4]) rt::poke32(c.r[4], g_tls_free);
    c.r[3] = kOk;
}

const rt::NativeEntry kDynLoad[] = {
    {"coreinit", "OSDynLoad_Acquire", OSDynLoad_Acquire},
    {"coreinit", "OSDynLoad_IsModuleLoaded", OSDynLoad_IsModuleLoaded},
    {"coreinit", "OSDynLoad_Release", OSDynLoad_Release},
    {"coreinit", "OSDynLoad_FindExport", OSDynLoad_FindExport},
    {"coreinit", "OSDynLoad_GetModuleName", OSDynLoad_GetModuleName},
    {"coreinit", "OSDynLoad_SetAllocator", OSDynLoad_SetAllocator},
    {"coreinit", "OSDynLoad_GetAllocator", OSDynLoad_GetAllocator},
    {"coreinit", "OSDynLoad_SetTLSAllocator", OSDynLoad_SetTLSAllocator},
    {"coreinit", "OSDynLoad_GetTLSAllocator", OSDynLoad_GetTLSAllocator},
};

}  // namespace

void provide_dynload() { rt::provide(kDynLoad); }

}  // namespace windwaker
