# RPX analysis

How to get the game's executable, what an RPX is, and what `qilin` reads from it. The numbers for the owner's copy (hash, sections, imports) are recorded here once the first analysis has run on it: so far there is the loader and its checks, not yet those results.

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
- The RPX loader is tested on a synthetic executable built by the tests, and was checked (v0.2.0) on a file made by an independent tool: a C program compiled for the 750 by Clang and converted by wut's `elf2rpl` (the homebrew toolchain's, run as it is; not read, not in the repository). Every section inflated and matched its CRC-32; the file information, the import section's layout (a count, a signature, the library's name, then one eight-byte slot per import), the symbols and the relocations read as expected. **It has not yet met the game's own RPX**, which a different linker made: anything it gets wrong there is a loud error (a CRC that doesn't match, a table that points outside itself), not a quiet one.
