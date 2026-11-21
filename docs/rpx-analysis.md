# RPX analysis

How to get the game's executable, what an RPX is, what `qilin` reads from it, and what it found in the game (*The game's executable*, below: the first analysis, 2026-11-21).

## Getting the executable

The game's code is one file, `code/<name>.rpx`, beside `cos.xml` and `app.xml`. However you hold your copy, `qilin` takes it as it is:

| You have | Give `qilin` |
|---|---|
| A `.wua` archive (Cemu's format: a whole title in one file) | the `.wua` |
| A dump's folder (`code/`, `content/`, `meta/`) | the folder |
| The `.rpx` alone | the `.rpx` |

A `.wua` may hold more than one title (the game and an update, say): each sits in a folder named `<title id>_v<version>`, and `--title` picks one when more than one has an executable. `qilin wua file.wua` lists what an archive holds, and `qilin extract file.wua -o folder [--only prefix]` writes files out.

## The format

An RPX is a big-endian 32-bit PowerPC ELF with Nintendo's changes:

- The ELF header's OS/ABI bytes are `CA FE`, and there are **no program headers**: the loader works from the section headers alone.
- A section may be stored as a **zlib stream** (flag `0x08000000`), led by its inflated size. `qilin` inflates these with its own decoder (`recomp/src/inflate.*`, written from RFC 1950 and 1951).
- **Addresses.** Code is linked at `0x02000000`, data at `0x10000000`. Sections only the loader reads (symbols, strings, relocations, the export tables) sit at `0xC0000000` and are not part of the running program.
- **Imports** (section type `0x80000002`): one section per Cafe OS library, `.fimport_<library>` for functions and `.dimport_<library>` for data, each holding a count, a signature and the library's name. The symbol table places every imported name in its library's section. **This is the whole boundary between the game and the system**: nothing reaches Cafe OS any other way, so the list `qilin imports` prints is the complete list of what the runtime must provide.
- **Exports** (type `0x80000001`): what the executable offers back, as (address, name) pairs.
- **CRCs** (type `0x80000003`): a CRC-32 of every section's inflated bytes. `qilin` checks every one and refuses a file that fails.
- **File information** (type `0x80000004`, version `0xCAFE0402`): the sizes the loader reserves, the small-data bases, the stack and heap sizes, the SDK's version and revision, and the linker's tag strings.
- **Relocations are kept**, because Cafe OS may load an executable anywhere. For the analysis they are a gift: every address the program holds in data or builds in code is marked, so function pointers, virtual tables and jump tables are *listed* rather than guessed. The port itself loads the game at its linked addresses and needs none applied.

## What `qilin` reads

```sh
qilin info    <game> [--json info.json]   # SHA-256, entry point, file information, sections, imports by library, relocations by type
qilin imports <game>                      # every library and each name taken from it
qilin symbols <game> [-o symbols.txt]     # the symbol table
qilin insns   <game> [-o listing.txt]     # every word of the code, decoded
qilin profile <game>                      # which instructions the code uses, and how often
```

Their output is derived from the game: keep it out of the repository (`.gitignore` covers the usual names).

## Checks

- The `.wua` reader extracts, byte for byte, an archive of 46 files written by the format's reference tool (compressed and stored blocks, a file across blocks, an empty file, a 140-character name).
- The zlib decoder is tested on zlib's own output (dynamic and fixed Huffman blocks, stored blocks) and on damage: any flipped bit in a stream is either refused or lies in the unused bits after the last block.
- The RPX loader is tested on a synthetic executable built by the tests, and was checked (v0.2.0) on a file made by an independent tool: a C program compiled for the 750 by Clang and converted by wut's `elf2rpl` (the homebrew toolchain's, run as it is; not read, not in the repository). Every section inflated and matched its CRC-32; the file information, the import section's layout (a count, a signature, the library's name, then one eight-byte slot per import), the symbols and the relocations read as expected. It read the game's own RPX (2026-11-21) without an error: every section inflated and matched its CRC.

## The game's executable

The owner's copy: the European release as it shipped (WUP-P-BCZP, title `0005000010143600`, version 0, no update), a `.wua` made by NKit from the disc. In the archive its title folder is `0000000000000000_v0` (NKit leaves the title ID out); the title ID is in `meta/meta.xml`. The archive holds 1,020 files (1.83 GB unpacked): `code/` 3 files, `meta/` 8, `content/` 1,009.

| | |
|---|---|
| Executable | `code/cking.rpx`, 6,995,904 bytes, SHA-256 `f9f461738949a09481dc1a31c01ad27db813c4c6058fdd7d015624a4146bbf0b` (recorded in `known_build`) |
| Built with | Cafe SDK 2.09.11 (20911, revision 50334); tags `BUILD_TYPE`, `NDEBUG`; the Green Hills compiler (its runtime's names: `__ghs_*`, `__gh_FOPEN_MAX`) |
| Entry point | `0x028EA9E0` |
| Code | `.text` `0x02000020`-`0x028F90B4` (9.4 MB, 2,352,165 words), and an 8-byte `.syscall` at `0x02000000` |
| Data | `.rodata` from `0x10000000` (1.6 MB), `.data` (0.46 MB), `.module_id`, `.bss` (3.0 MB) to `0x104DA2C8`; small-data bases `0x104E22E0` and `0x10008000` |
| Stack, heap | 64 KB, 32 KB as the file information asks |
| Symbols | none for functions (the symbol table names only the imports) |
| Relocations | 73,784 `ADDR32`, 117,629 `ADDR16_LO`, 107,910 `ADDR16_HA`, 27 `ADDR16_HI`, 3,664 `REL24`; none for thread-local storage |

**Imports**: 398 functions and 10 variables from 18 sections: `coreinit` (122 functions, 10 variables), `gx2` (108), `snd_core` (59: the older sound library's name, not `sndcore2`), `nn_olv` (46: Miiverse, for the Tingle Bottles), `padscore` (14: the Wii Remotes, which it looks for), `nn_boss` (14: SpotPass), `nn_save` (7), `nn_ac` (5), `nn_act` (5), `proc_ui` (5), `vpad` (4), `nsysnet` (4), `nlibcurl` (2), `sysapp` (2), `vpadbase` (1). `qilin imports` lists the names. coreinit's variables are the Green Hills C library's (`_iob`, `environ`, `__gh_FOPEN_MAX`, `__atexit_cleanup`, `__stdio_cleanup`, `__cpp_exception_init_ptr`/`cleanup_ptr`, `__ghs_mtx_init`/`dst`) and the default heap's three function pointers.

### Where the imports are

The file puts each import section at `0xC0000000` and up, but the game's code was linked as if they sat just past its code: a call to `OSBlockMove` is a `bl` to `0x028FE4C0`, `MEMAllocFromDefaultHeap` is built as `0x028FF408` with `lis`/`addi`, and the relocations are left for the console's loader to apply. This runtime runs the code as it was linked, so `Rpx::parse` moves each import section to where the code's references put it (`place_imports` in `rpx.cpp`): every reference to a section that points where nothing of the program is must agree on one offset, or the load fails. Here 16 sections moved (`.fimport_coreinit` to `0x028FD3B8`, `.dimport_coreinit` to `0x028FF400`, ...); the two no code refers to (`.dimport_nn_act`, `.dimport_nn_boss`) stay. Two `bl`s go to a weak function nothing defines (their relocation names an undefined symbol, address 0); the code checks for it before calling, and they are lifted as traps.

### What the control-flow pass finds

`qilin cfg` (13 s here) finds 39,707 functions covering **99.98% of the code** (2,351,735 words), with 293 switches and 5 suspects; `qilin lift` lifts every one of them (100%, no stubs) into 289 MB of C++.

What it took (each is in `cfg.cpp` and `lift.cpp`):

- **Green Hills' register save and restore routines**: one run of `stw` (or `lwz`, `stfd`, `lfd`) per register, entered at the register a function needs (`bl` to save, `b` to restore and return). Any branch into such a straight run to a return makes a function there that falls into the next (`straight_to_return`).
- **Green Hills' switches** are tables of branches in the code: `bctr` to `table + 4 * index`, the table's address built with `lis`/`addic` (or the scaled index added in the `addis`), each entry a `b` to its case. 288 have a `cmplwi`/`bgt` bound; 5 have none (every path sets the index to a constant): those read the run of branches after the `bctr` and are listed as suspects. The cases and the table sit after the `bctr`, each after a branch, so they first looked like functions: a switch found by a linear scan drops the weak starts from its dispatch to its last case.
- **Function addresses built with `lis`/`addic`**: Green Hills builds some callbacks' addresses so (not only with `addi`); one, a function that is only a `blr` right after another function's, was found only when the game called it (27 functions in all, 2026-11-21).
- **Green Hills' prologue** `mflr r0` then `bl` to the save routine (no `stwu` at the entry): recognised as a frame set-up.
- **The Espresso's user-mode GQRs** (SPRs 896-903): the game sets the paired-single quantisation registers through them; they are the GQRs.
- **`lswi`/`stswi`** (463 each): Green Hills copies small structures with them; lifted, and in the differential test.

What's left unreached: 373 words in 6 spans, Green Hills' save and restore routines for registers nothing saves, and one function nothing refers to. The 157 kinds of instruction the code uses all decode, and the decoder cross-check over every word (`verify_decoder.py --game`, against GNU objdump's 750CL disassembler) finds no disagreement: 2,351,873 words decode identically, 43 are invalid for both, and the rest are `mfcr`'s known difference in objdump's raw mode.
