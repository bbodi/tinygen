# Changelog

All notable changes to tinygen are listed here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project aims to follow
[Semantic Versioning](https://semver.org/) once it has a tagged release.

## [Unreleased]

The header (`include/tinygen.h`) reports version 0.2. No release is tagged yet.

### Added
- Native object output (ELF, Mach-O, COFF) for x86-64 and arm64, with DWARF or CodeView debug info.
- Readable C99 output from the same IR (`TYG_OUTPUT_C`), for `-O2` builds with GCC, Clang, MSVC or TinyCC.
- C ABI classification and varargs for System V x86-64, Win64, AAPCS64 and Apple arm64.
- One type graph (`tyg_type`) for ABI, C output and debug info: structs, unions, enums, bitfields, typedefs, qualifiers.
- Explicit pointer type (`TYG_PTR`) with `tyg_ptr_add` and `tyg_ptr_diff`.
- Automatic promotion of address-not-taken scalar locals to registers, so frontends need no SSA.
- Deterministic output: the same input gives byte-identical objects.
- `make install` and `make uninstall` (`PREFIX`, `DESTDIR`), with a generated `tinygen.pc` for pkg-config.
- `make examples` and `make.bat examples`: `examples/hello.c` and `examples/add.c`.
- GitHub Actions CI: Linux (gcc, clang, ASan + UBSan), macOS, Windows (MSVC).
- `CONTRIBUTING.md` and issue templates.
- `make examples` honours an optional `LDFLAGS` when it links the programs, for example `LDFLAGS=-fuse-ld=lld`. The default linker is unchanged.

### Changed
- `make clean` and `make.bat clean` remove all of `build/`, not only the files `make` writes there.
- `make.bat` quotes its paths, and documents why it passes `/std:c11`.
- `make.bat examples` links `hello.obj` with `/defaultlib:libcmt`, which tinygen's COFF objects do not name.
- `tinygen.pc` quotes its paths, so a `PREFIX` with spaces works with pkg-config.
- `test\run.bat` builds and runs `limits`, `unsupported`, `frame` and `coverage` too; cl's C output of `smoke` leaves out the weak and common symbols its C has no form for.
- CI installs the library and builds an example through `pkg-config`; the sanitizer job no longer adds `-O2` after `-O1`.
