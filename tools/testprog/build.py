"""Builds the runtime's test programs: C compiled for the Wii U's CPU, linked,
and written as RPX files the runtime's tests lift and run.

    python3 tools/testprog/build.py [--check]

Needs zig (pip install ziglang==0.17.1; it is run as `python3 -m ziglang`)
for its Clang and lld. Writes windwaker/tests/programs/<name>.rpx; with
--check, writes nothing and fails if what it builds differs from what is
committed (CI runs this, so the committed files are known to come from the
sources beside this script).

The RPX is made here, by our own converter: the linked ELF's sections as they
are, the import sections given Nintendo's type, an export table for the
functions a program exports, the sections' CRC-32s and the file information.
Sections are stored as zlib streams (of stored blocks, which every zlib
writes the same way, so the output doesn't depend on the zlib version).
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
OUT = os.path.join(ROOT, "windwaker", "tests", "programs")

# Each program: its sources (with support.c), what it exports, its stack size.
PROGRAMS = {
    "threads": {"sources": ["threads.c"], "exports": [], "stack": 0x20000},
    "heaps": {"sources": ["heaps.c"], "exports": [], "stack": 0x20000},
    "preinit": {"sources": ["preinit.c"], "exports": ["__preinit_user"], "stack": 0x20000},
    "hang": {"sources": ["hang.c"], "exports": [], "stack": 0x20000},
    "idle": {"sources": ["idle.c"], "exports": [], "stack": 0x20000},
    "vpad": {"sources": ["vpad.c"], "exports": [], "stack": 0x20000},
    "fs": {"sources": ["fs.c"], "exports": [], "stack": 0x20000},
    "dynload": {"sources": ["dynload.c"], "exports": [], "stack": 0x20000},
    "dynmissing": {"sources": ["dynmissing.c"], "exports": [], "stack": 0x20000},
    "procui": {"sources": ["procui.c"], "exports": [], "stack": 0x20000},
    "ax": {"sources": ["ax.c"], "exports": [], "stack": 0x20000},
    "gx2": {"sources": ["gx2.c"], "exports": [], "stack": 0x20000},
}

# Imports that are variables rather than functions.
DATA_IMPORTS = {"MEMAllocFromDefaultHeap", "MEMAllocFromDefaultHeapEx", "MEMFreeToDefaultHeap"}
# The library an import comes from, by its name's prefix (coreinit otherwise).
# link.ld has a section for each.
LIBRARIES = [("VPAD", "vpad"), ("SAVE", "nn_save"), ("ProcUI", "proc_ui"), ("AX", "snd_core"), ("GX2", "gx2")]


def library_of(name):
    for prefix, library in LIBRARIES:
        if name.startswith(prefix):
            return library
    return "coreinit"

CFLAGS = [
    "-target", "powerpc-freestanding-eabihf", "-mcpu=750", "-O2", "-g0", "-std=c11",
    "-ffreestanding", "-fno-builtin", "-fno-pic", "-fno-stack-protector",
    "-fno-asynchronous-unwind-tables", "-fno-unwind-tables",
    "-ffunction-sections", "-fdata-sections", "-Wall", "-Werror",
    # The sources' folder and its separator mapped to nothing: the programs
    # carry their bare file names (__FILE__), the same built on Windows as
    # on Linux (mapped to ".", Windows kept ".\\").
    "-ffile-prefix-map=" + HERE + os.sep + "=",
]

SHT_NULL, SHT_PROGBITS, SHT_SYMTAB, SHT_STRTAB, SHT_RELA, SHT_NOBITS = 0, 1, 2, 3, 4, 8
SHT_RPL_EXPORTS, SHT_RPL_IMPORTS, SHT_RPL_CRCS, SHT_RPL_FILEINFO = 0x80000001, 0x80000002, 0x80000003, 0x80000004
SHF_ALLOC, SHF_EXECINSTR, SHF_RPL_ZLIB = 2, 4, 0x08000000


def zig(*args, cwd=None):
    # zig passes -mabi=ieeelongdouble for PowerPC, which Clang then calls unused.
    subprocess.run([sys.executable, "-m", "ziglang", *args, *(["-Wno-unused-command-line-argument"] if args[0] == "cc" else [])],
                   check=True, cwd=cwd)


class Section:
    def __init__(self, name, type_, flags, addr, data, link=0, info=0, align=4, entsize=0, size=None):
        self.name, self.type, self.flags, self.addr = name, type_, flags, addr
        self.data, self.link, self.info, self.align, self.entsize = data, link, info, align, entsize
        self.size = len(data) if size is None else size


def read_elf(path):
    d = open(path, "rb").read()
    if d[:4] != b"\x7fELF" or d[4] != 1 or d[5] != 2:
        raise SystemExit(f"{path}: not a 32-bit big-endian ELF")
    entry, = struct.unpack_from(">I", d, 24)
    shoff, = struct.unpack_from(">I", d, 32)
    shentsize, shnum, shstrndx = struct.unpack_from(">HHH", d, 46)
    raw = [struct.unpack_from(">10I", d, shoff + i * shentsize) for i in range(shnum)]
    names = raw[shstrndx]
    sections = []
    for (name, type_, flags, addr, off, size, link, info, align, entsize) in raw:
        n = d[names[4] + name:d.index(b"\0", names[4] + name)].decode()
        data = b"" if type_ in (SHT_NOBITS, SHT_NULL) else d[off:off + size]
        sections.append(Section(n, type_, flags, addr, data, link, info, align, entsize, size))
    return entry, sections, shstrndx


def undefined_symbols(obj):
    """The names an object file uses and doesn't define."""
    _, sections, _ = read_elf(obj)
    names = set()
    for s in sections:
        if s.type != SHT_SYMTAB:
            continue
        strings = sections[s.link].data
        for o in range(16, len(s.data), 16):
            name, value, size, info, other, shndx = struct.unpack_from(">IIIBBH", s.data, o)
            if shndx == 0 and name:
                names.add(strings[name:strings.index(b"\0", name)].decode())
    return names


def import_stubs(functions, data):
    """Assembly for the import sections, one per library and kind: each a
    header (a count, a signature, the library's name), then an eight-byte
    slot for each import."""
    out = []
    for kind, names, flags, typ in (("fimport", functions, "ax", "@function"), ("dimport", data, "aw", "@object")):
        by_library = {}
        for n in names:
            by_library.setdefault(library_of(n), []).append(n)
        for library in sorted(by_library):
            group = sorted(by_library[library])
            out.append(f'.section .{kind}_{library},"{flags}",@progbits')
            out.append(".balign 32")
            out.append(f".long {len(group)}")
            out.append(".long 0")
            out.append(f'.asciz "{library}"')
            out.append(".balign 8")
            for n in group:
                out += [f".globl {n}", f".type {n},{typ}", f"{n}:", ".long 0", ".long 0", f".size {n},8"]
    return "\n".join(out) + "\n"


def zlib_stored(data):
    c = zlib.compressobj(0, zlib.DEFLATED, 15, 9, zlib.Z_DEFAULT_STRATEGY)
    return struct.pack(">I", len(data)) + c.compress(data) + c.flush()


def write_rpx(elf, out, exports, stack):
    entry, sections, shstrndx = read_elf(elf)
    symtab = next(s for s in sections if s.type == SHT_SYMTAB)
    strtab = sections[symtab.link].data

    def symbol(name):
        for o in range(16, len(symtab.data), 16):
            n, value, size, info, other, shndx = struct.unpack_from(">IIIBBH", symtab.data, o)
            if n and strtab[n:strtab.index(b"\0", n)].decode() == name:
                return value
        raise SystemExit(f"{elf}: no symbol {name} to export")

    for s in sections:
        if s.name.startswith(".fimport_") or s.name.startswith(".dimport_"):
            s.type = SHT_RPL_IMPORTS
    shstr = sections[shstrndx]
    extra = []
    if exports:
        names = b""
        entries = b""
        table = 8 + 8 * len(exports)
        for e in exports:
            entries += struct.pack(">II", symbol(e), table + len(names))
            names += e.encode() + b"\0"
        extra.append(Section(".fexports", SHT_RPL_EXPORTS, SHF_ALLOC | SHF_EXECINSTR, 0xC0000000,
                             struct.pack(">II", len(exports), 0) + entries + names))
    extra.append(Section(".rplcrcs", SHT_RPL_CRCS, 0, 0, b""))
    extra.append(Section(".rplfileinfo", SHT_RPL_FILEINFO, 0, 0, b""))
    for s in extra:
        s.name_offset = len(shstr.data)
        shstr.data += s.name.encode() + b"\0"
    sections += extra

    text = sum(s.size for s in sections if s.type == SHT_PROGBITS and s.flags & SHF_EXECINSTR)
    data = sum(s.size for s in sections if s.type in (SHT_PROGBITS, SHT_NOBITS) and s.flags & SHF_ALLOC
               and not s.flags & SHF_EXECINSTR and s.addr < 0xC0000000)
    info = struct.pack(">I", 0xCAFE0402) + struct.pack(">IIIIII", text, 32, data, 32, 0, 4)
    info += struct.pack(">IIIII", 0, 0, 0, 0, stack)      # temp size, trampoline adjust, small data bases, stack
    info += struct.pack(">IIII", 0, 0, 0, 0)               # string table, flags, heap size, tag offset
    info += struct.pack(">Ii", 0, 0)                       # minimum version, compression level
    info += bytes(0x60 - len(info))
    extra[-1].data = info

    crcs = []
    for s in sections:
        crcs.append(0 if s.type in (SHT_NULL, SHT_NOBITS, SHT_RPL_CRCS) or not s.data else zlib.crc32(s.data))
    extra[-2].data = b"".join(struct.pack(">I", c) for c in crcs)

    name_offsets = []
    shstr_data = shstr.data
    for s in sections:
        if hasattr(s, "name_offset"):
            name_offsets.append(s.name_offset)
        elif s.type == SHT_NULL:
            name_offsets.append(0)
        else:
            name_offsets.append(shstr_data.index(s.name.encode() + b"\0") if s.name else 0)

    body = bytearray(52)
    headers = []
    for i, s in enumerate(sections):
        stored, flags = s.data, s.flags
        if s.type not in (SHT_NULL, SHT_NOBITS, SHT_RPL_CRCS) and len(s.data) > 64:
            stored, flags = zlib_stored(s.data), flags | SHF_RPL_ZLIB
        while len(body) % 64:
            body.append(0)
        offset = len(body) if s.type not in (SHT_NULL, SHT_NOBITS) else 0
        body += stored if s.type not in (SHT_NULL, SHT_NOBITS) else b""
        size = s.size if s.type == SHT_NOBITS else len(stored)
        headers.append(struct.pack(">10I", name_offsets[i], s.type, flags, s.addr, offset, size, s.link, s.info,
                                   s.align, s.entsize))
    while len(body) % 64:
        body.append(0)
    shoff = len(body)
    body += b"".join(headers)
    ident = b"\x7fELF\x01\x02\x01\xca\xfe" + bytes(7)
    body[0:52] = ident + struct.pack(">HHIIIIIHHHHHH", 0xFE01, 20, 1, entry, 0, shoff, 0, 52, 0, 0, 40,
                                     len(sections), shstrndx)
    open(out, "wb").write(bytes(body))


def build(name, spec, workdir):
    objs = []
    undefined = set()
    for src in ["support.c"] + spec["sources"]:
        obj = os.path.join(workdir, os.path.basename(src) + ".o")
        zig("cc", *CFLAGS, "-c", os.path.join(HERE, src), "-o", obj)
        objs.append(obj)
        undefined |= undefined_symbols(obj)
    defined = set()
    for obj in objs:
        _, sections, _ = read_elf(obj)
        for s in sections:
            if s.type != SHT_SYMTAB:
                continue
            strings = sections[s.link].data
            for o in range(16, len(s.data), 16):
                n, value, size, info, other, shndx = struct.unpack_from(">IIIBBH", s.data, o)
                if shndx and n:
                    defined.add(strings[n:strings.index(b"\0", n)].decode())
    needed = undefined - defined
    stubs = os.path.join(workdir, "imports.s")
    open(stubs, "w").write(import_stubs(sorted(needed - DATA_IMPORTS), sorted(needed & DATA_IMPORTS)))
    stub_obj = os.path.join(workdir, "imports.o")
    # Assembled from the work folder by its own name, so no temporary path ends up in the program.
    zig("cc", "-target", "powerpc-freestanding-eabihf", "-mcpu=750", "-c", "imports.s", "-o", "imports.o", cwd=workdir)
    elf = os.path.join(workdir, name + ".elf")
    keep = [f"--undefined={e}" for e in spec["exports"]]  # exported: kept though nothing calls it
    zig("ld.lld", "-T", os.path.join(HERE, "link.ld"), "--emit-relocs", "--gc-sections", "--build-id=none",
        "-e", "_start", *keep, *objs, stub_obj, "-o", elf)
    out = os.path.join(workdir, name + ".rpx")
    write_rpx(elf, out, spec["exports"], spec["stack"])
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true", help="fail if the committed programs differ from a fresh build")
    args = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    differ = []
    with tempfile.TemporaryDirectory() as workdir:
        for name, spec in PROGRAMS.items():
            built = open(build(name, spec, workdir), "rb").read()
            target = os.path.join(OUT, name + ".rpx")
            if args.check:
                if not os.path.exists(target) or open(target, "rb").read() != built:
                    differ.append(name)
            else:
                open(target, "wb").write(built)
                print(f"{target}: {len(built)} bytes")
    if differ:
        raise SystemExit("built differently from what is committed: " + ", ".join(differ))


if __name__ == "__main__":
    main()
