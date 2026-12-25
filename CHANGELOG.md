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
- Docs: the header and README now say which handles a procedure owns and when they expire, which `tyg_proc_begin` errors are immediate (NULL) and which wait for `tyg_proc_end`, that a `tyg_sig` belongs to one module, and that a discarded C definition leaves prototypes unchanged.
- Docs: `tyg_module_write` can leave a truncated file on failure; write to a temporary file and replace the old one to keep an existing artifact.
- Docs: the C output is ABI sensitive. For `TYG_ARCH_ANY` or `TYG_OS_ANY`, `tyg_va_list_size` is a conservative 32 bytes aligned to 8, which fits Linux arm64, checked against the compiler's `va_list` when the C has va operations. Use a concrete target for exact layouts. `TYG_STACK_POINTER` and `TYG_STACK_RESTORE` are not supported in C output.
- Optimization levels `TYG_OPT_O2` (value reuse across blocks, small aggregates split into scalars, loop invariant code motion) and `TYG_OPT_O3` (also inlining and loop unrolling). O3 generates the code in `tyg_module_emit` or `tyg_module_write`, not in `tyg_proc_end`.
- `make bench-opt`: compares the compile time and run time of the opt levels with GCC and Clang, and fails if a kernel's checksum differs from `gcc -O2`'s.
- `test/opt.c`: directed and regression tests of the O2 and O3 passes. `test/limits.c` bounds the compile time of inputs that were once quadratic at O2.
- README: a C output recipe for `hello.c` with `tyg_c_header` and `TYG_SYM_DECLARED`.

### Changed
- `test/run.sh` and `test\run.bat` emit and run the tests at O2 and O3 too, and the LLVM checks of `test/run.sh` read those objects. CI runs `make bench-opt` on the Linux gcc leg.
- `examples/hello.c`, `examples/add.c` and the README Quick Start check `tyg_module_new` and each setup call, print a diagnostic, and free the module on every path. The Quick Start is the same program as `examples/hello.c` and builds from the repository root.
- A rejected or aborted procedure no longer changes C prototypes. `tyg_proc_begin` and `tyg_call` reject signatures from another module.
- README no longer claims that the objects link with every C compiler, or that the tests cover every feature.
- `make clean` and `make.bat clean` remove all of `build/`, not only the files `make` writes there.
- `make.bat` quotes its paths, and documents why it passes `/std:c11`.
- `make.bat examples` links `hello.obj` with `/defaultlib:libcmt`, which tinygen's COFF objects do not name.
- `tinygen.pc` quotes its paths, so a `PREFIX` with spaces works with pkg-config.
- `test\run.bat` builds and runs `limits`, `unsupported`, `frame` and `coverage` too; cl's C output of `smoke` leaves out the weak and common symbols its C has no form for.
- CI installs the library and builds an example through `pkg-config`; the sanitizer job no longer adds `-O2` after `-O1`.
- `make` keeps `-std=c99 -Iinclude` when `CFLAGS` is set on the command line (`make examples CFLAGS=-O0` failed to find `tinygen.h`), and honours an optional `CPPFLAGS`.
- `test/run.sh` fails when `TG_REQUIRE_LLVM=1` and `llvm-readobj`, `llvm-objdump`, `llvm-dwarfdump` or `llvm-pdbutil` is missing; without it those checks are still skipped.
- CI: the Linux clang leg installs LLVM and requires its tools; new jobs run native Linux arm64 and macOS Intel; Windows also runs `make.bat test clang-cl`.
