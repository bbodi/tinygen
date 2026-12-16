# tinygen

**A tiny, fast C99 compiler backend: native objects for instant debug builds, readable C99 for `-O2` release builds — from one single-translation-unit library.**

`tinygen` is a standalone, zero-dependency C99 library: one translation unit (`src/tinygen.c`, which includes the other files in `src/`) and one public header (`include/tinygen.h`). Your compiler frontend builds procedures through a small, ergonomic IR, and tinygen emits either:

- **Native object files** (ELF, Mach-O, COFF) for x86-64 and arm64 with **DWARF or CodeView** debug info — in milliseconds, for fast debug iteration.
- **Idiomatic, optimizable C99** — from the exact same IR — to hand to GCC, Clang, MSVC, or TinyCC for `-O2`/`-O3` release builds or portable targets.

---

## Why tinygen?

- **One translation unit, zero dependencies**: Copy `src/` and `include/` into your project and compile only `src/tinygen.c` with `-Iinclude`, as C99 (or MSVC C11). Or link `libtinygen.a`. The other `src/*.c` files are included by `tinygen.c`: do not compile them on their own.
- **Dual-backend workflow**: Millisecond native debug builds during development; full optimizing C compiler performance for releases — no second backend to maintain.
- **No SSA/phi boilerplate**: Address-not-taken scalar locals are automatically promoted to registers, so AST-walking frontends can emit straightforward code without building SSA.
- **Full C ABI & varargs**: Classifies structs, unions, HFAs, `sret`, and `va_list` for System V x86-64, Win64, AAPCS64, and Apple arm64 — links seamlessly with any C compiler.
- **Unified type system**: One `tyg_type` graph drives ABI classification, C codegen, and DWARF/CodeView debug info (structs, unions, enums, bitfields, typedefs, qualifiers).
- **First-class pointers (`TYG_PTR`)**: Explicit pointer scalar type (`tyg_null`, `tyg_ptr_add`, `tyg_ptr_diff`, `TYG_PTRTOINT`/`TYG_INTTOPTR`) gives type safety in the builder and exact pointer provenance for C alias analysis.
- **Deterministic & reentrant**: Byte-identical object output across runs; zero global or thread-local mutable state, so independent modules can be built concurrently on separate threads.
- **Permissive license**: zlib — use freely in open-source or commercial compilers.

---

## Platforms & Outputs

| Platform | x86-64 Native | arm64 Native | C99 Output (`TYG_OUTPUT_C`) | Object / Debug Format |
|----------|:-------------:|:------------:|:---------------------------:|-----------------------|
| **Linux** | ✅ | ✅ | ✅ | ELF / DWARF |
| **macOS** | ✅ | ✅ | ✅ | Mach-O / DWARF |
| **Windows** | ✅ | ❌ | ✅ | COFF / CodeView or DWARF |
| **Portable (`TYG_ARCH_ANY` / `TYG_OS_ANY`)** | — | — | ✅ | Target-agnostic C99 |

- **Any host cross-compiles** objects for every supported target.
- **Debuggers**: `gdb`, `lldb`, Visual Studio, WinDbg, RAD Debugger.
- **Named sections, aliases, common and weak symbols** work on every object format. On Mach-O a section name is `"segment,section"`, as in clang's `section` attribute. Thread-local named sections are ELF only. See `tyg_data_named` in the header.
- **Not supported**: `long double` on arm64 Linux, where it is IEEE binary128. A procedure that uses it fails with an error; the C output supports it.

---

## Build

tinygen is a single translation unit. `src/tinygen.c` includes every other file in `src/`, so compile that one file and keep `src/` and `include/` together:

```sh
# GCC / Clang
cc -std=c99 -O2 -Iinclude -c src/tinygen.c -o tinygen.o
```

Or `make` (builds `build/tinygen.o` and `build/libtinygen.a`), `make test`, `make bench`, `make examples`, `make clean`.

To install the library, the header and a `tinygen.pc` file (`PREFIX` defaults to `/usr/local`; `DESTDIR` is honoured), then build against it with pkg-config:

```sh
make install PREFIX=$HOME/.local
export PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig
cc -std=c99 examples/hello.c $(pkg-config --cflags --libs tinygen) -o hello_gen
```

`make uninstall` removes them. The `examples/` folder has `hello.c` and `add.c`, which emits an object that `add_main.c` links.
On Windows, `make.bat` does the same with MSVC (`build\tinygen.obj`, `build\tinygen.lib`); `make.bat test clang-cl` picks the compiler.

```bat
:: MSVC (Visual Studio 2019 16.8+)
cl /std:c11 /O2 /W3 /Iinclude /c src\tinygen.c
```

---

## Quick Start

`tinygen` is a library, not a standalone CLI compiler. Here is a complete program (`hello.c`) that generates `main` calling libc's `puts("hello, world")`:

```c
#include "tinygen.h"
#include <stdio.h>

int main(void) {
    tyg_module *m = tyg_module_new(tyg_host_target(), "hello.c");

    /* static const char msg[] = "hello, world"; */
    static const char msg[] = "hello, world";
    tyg_sym msg_sym = tyg_symbol_local(m, "msg", 0);
    tyg_data(m, msg_sym, TYG_SECTION_RODATA, msg, sizeof(msg), 1);

    /* extern int puts(const char *); */
    const tyg_type *i32 = tyg_type_scalar(m, TYG_I32);
    const tyg_type *ptr = tyg_type_ptr(m);
    tyg_sig *puts_sig = tyg_sig_new(m, i32, &ptr, 1, 0);
    tyg_sym puts_sym = tyg_symbol(m, "puts", TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);

    /* int main(void) { puts(msg); return 0; } */
    tyg_sig *main_sig = tyg_sig_new(m, i32, NULL, 0, 0);
    tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "main", TYG_SYM_FUNC | TYG_SYM_GLOBAL), main_sig);
    tyg_arg arg = tyg_arg_val(tyg_addr_of(p, tyg_at_sym(msg_sym, 0)));
    tyg_call(p, puts_sig, tyg_direct(puts_sym), &arg, 1, NULL, NULL);
    tyg_ret(p, tyg_iconst(p, TYG_I32, 0));

    if (tyg_proc_end(p) != 0 || tyg_module_write(m, "hello.o") != 0) {
        fprintf(stderr, "%s\n", tyg_error(m));
        return 1;
    }
    tyg_module_free(m);
    return 0;
}
```

Build, emit `hello.o`, link with your C compiler, and run:

```sh
cc -std=c99 -Iinclude hello.c src/tinygen.c -o hello_gen
./hello_gen
cc hello.o -o hello
./hello
# hello, world
```

To link with another linker, pass the usual flag to your C compiler. On Linux with lld installed:

```sh
cc -fuse-ld=lld hello.o -o hello
```

`make examples LDFLAGS=-fuse-ld=lld` does the same for the examples. `LDFLAGS` is empty by default, so `cc` picks its own linker.

### Switching to C99 Release Output

Change one line to emit a self-contained `.c` file instead of an object:

```c
tyg_target t = tyg_host_target();
t.output = TYG_OUTPUT_C;          /* or use tyg_c_target() for portable C99 */
tyg_module *m = tyg_module_new(t, "hello.c");
/* ... exact same frontend code ... */
tyg_module_write(m, "hello.tg.c");
```

Then compile `hello.tg.c` with `cc -O2 hello.tg.c -o hello`.

---

## API Overview

Everything lives in [`include/tinygen.h`](include/tinygen.h).

| Area | Key APIs |
|------|----------|
| **Modules & Targets** | `tyg_host_target`, `tyg_c_target`, `tyg_module_new`, `tyg_module_language`, `tyg_module_write`, `tyg_module_emit`, `tyg_module_trace`, `tyg_module_free`, `tyg_target.opt` (`TYG_OPT_FAST`: quicker to compile, slower code) |
| **Errors & Diagnostics** | `tyg_error` (calls return nonzero or NULL on failure; `tyg_proc_end` reports a failure inside a procedure), `tyg_error_clear`, `tyg_proc_abort`, `tyg_proc_dump` (human-readable IR dump), `tyg_target.verify_ir` (runtime IR verification) |
| **Symbols & Data** | `tyg_symbol`, `tyg_symbol_local` (unique private symbols), `tyg_data` + `tyg_data_reloc`, structured `tyg_data_begin` / `tyg_data_bytes` / `tyg_data_zero` / `tyg_data_ptr` / `tyg_data_end`, `tyg_data_named`, `tyg_alias`, `tyg_common`, `tyg_symbol_add_flags`, `tyg_symbol_prototype`, `tyg_c_header` |
| **Unified Types** | `tyg_type_scalar`, `tyg_type_int`, `tyg_type_ptr`, `tyg_type_ptr_to`, `tyg_type_array`, `tyg_type_record`, `tyg_type_record_begin`/`member`/`bitfield`/`record_complete`, `tyg_type_enum`/`enumerator`, `tyg_type_typedef`, `tyg_type_const`/`volatile`, `tyg_type_func`, `tyg_type_void`, `tyg_type_base`, `tyg_type_name`, `tyg_type_size`/`align`, `tyg_va_list_size`/`align`, `tyg_sig_new`, `tyg_sig_read_only`, `tyg_sig_noalias` |
| **Values & Memory** | `tyg_iconst`, `tyg_fconst`, `tyg_null`, `tyg_addr_of`, `tyg_ptr_add`, `tyg_ptr_diff`, `tyg_load`/`tyg_load_volatile`, `tyg_store`/`tyg_store_volatile`, `tyg_copy`/`move`/`zero`, `tyg_alloca`, `tyg_local_new`/`typed`/`set_aliasing`, `tyg_param`, `tyg_val_type`, `tyg_copy_dyn`/`move_dyn`/`set_dyn`, addresses `tyg_at_sym`/`local`/`val`, typed paths `tyg_at_type`/`field`/`elem`/`index` |
| **Ops & Control Flow** | `tyg_bin`, `tyg_bin_ovf` (overflow-checked arithmetic), `tyg_un`, `tyg_cmp`, `tyg_convert`, `tyg_select`, `tyg_jump`/`branch`/`branch_table`, blocks `tyg_block_new`/`set`/`current`/`terminated`, structured `tyg_if`/`if_not`/`else`/`endif`, `tyg_loop`/`break`/`continue`/`endloop`, `tyg_switch`/`case`/`default`/`endswitch`, `tyg_ret`/`ret_void`/`ret_mem`, `tyg_trap`/`debug_trap`/`unreachable`, `tyg_proc_begin`/`proc_end`/`proc_section` |
| **Calls, Atomics, Intrinsics** | `tyg_call` (`tyg_direct`/`tyg_indirect`, `tyg_arg_val`/`tyg_arg_mem`), `tyg_va_start`/`va_arg`/`va_copy`, `tyg_fence`, `tyg_atomic_load`/`store`/`rmw`/`cas`, `tyg_intrin` (`TYG_SQRT`, `BSWAP`, `POPCOUNT`, `CTZ`, `CLZ`, etc.), `long double` (`tyg_ld_bin`/`neg`/`cmp`/`from`/`to`) |
| **Debug Info** | `tyg_debug_file`, `tyg_loc`, `tyg_debug_proc`, `tyg_scope_begin`/`end`, `tyg_debug_var`, `tyg_debug_param`, `tyg_debug_var_ref`, `tyg_debug_global` |

See [`test/smoke.c`](test/smoke.c) and [`test/cgen.c`](test/cgen.c) for end-to-end examples of every feature.

---

## C99 Release Output

The C backend is designed so that `-O2` produces fast machine code *and* the generated `.c` file is readable and debuggable:

- **Expression & local folding**: Single-use IR values and unnamed single-use temporaries are inlined into expressions; named variables read naturally (`v = v ^ (v << 13)`).
- **Structured control flow**: `tyg_if`/`tyg_else`/`tyg_loop`/`tyg_switch` emit native C `if`/`else`, `for (;;)`, `break`, `continue`, and `switch` statements (falling back to labels/`goto` only when non-nested).
- **Strict-aliasing-friendly typed memory**: Tagging addresses with `tyg_at_type`, `tyg_at_field`, `tyg_at_elem`, and `tyg_at_index` emits typed struct/array paths (`((struct Point *)p)->x`), enabling C compilers to hoist loads and auto-vectorize loops. Untagged accesses use `__builtin_memcpy` so arbitrary type punning stays UB-free.
- **Exact pointer provenance**: `TYG_PTR` values are declared as `char *`, preserving provenance for alias analysis without integer-to-pointer round-trips.
- **Source-level debugging**: `tyg_loc` emits `#line` directives; named locals/parameters use their source names and C types so optimized builds remain debuggable.
- **Host headers**: `tyg_c_header(m, "#include \"runtime.h\"")` + `TYG_SYM_DECLARED` lets generated C call directly into your runtime headers (including `static inline` helpers).
- **Compiler support**: GCC, Clang, MSVC, and TinyCC.

### Performance

On Apple Silicon, a benchmark module of 2,000 procedures (~300k lines of C):
- **Native object emission**: ~40 ms
- **C99 source emission**: ~43 ms (followed by ~1.3 s at `clang -O0` or ~2.7 s at `clang -O2`)

---

## Debug Info Formats

`tyg_target.debug_info` selects the debug format:

- `TYG_DEBUG_NONE`: No debug info.
- `TYG_DEBUG_DEFAULT`: DWARF on Linux/macOS; CodeView on Windows (for Visual Studio, WinDbg, RAD).
- `TYG_DEBUG_DWARF`: DWARF on all platforms, including COFF on Windows (for `gdb`, `lldb`, and MinGW; link with GNU `ld` or `lld-link /debug:dwarf`).

Notes on debugger behavior:
- On Windows, `lldb` displays variables in XMM registers and low sub-registers incorrectly for CodeView (the same happens with clang's COFF output); use `TYG_DEBUG_DWARF` for `lldb` on Windows.
- CodeView resolves typedefs to their underlying types on variables, whereas DWARF preserves the typedef name.

---

## Tests & Benchmarks

Run the full test suite (builds generators with `TG_CHECK_IR`, emits objects for all targets, compiles & runs native and C output at `-O0`, `-O2`, UBSan, and C23):

```sh
test/run.sh
```

Useful flags:
- `test/run.sh --docker` — also runs Linux targets inside Docker.
- `test/run.sh --save DIR` / `--compare DIR` — verifies byte-identical deterministic output across changes.

On Windows (MSVC, clang-cl, MinGW):

```bat
test\run.bat            :: MSVC
test\run.bat clang-cl   :: clang-cl
```

With MinGW-w64, run `test/run.sh` from Git Bash or MSYS2. See [`test/WINDOWS.md`](test/WINDOWS.md) for Windows toolchain and debugger verification commands.

### Benchmark

```sh
mkdir -p build
cc -std=c99 -O2 -Iinclude test/bench.c src/tinygen.c -o build/bench
./build/bench build/bench.o linux-x64 40000 50000        # default quality
./build/bench build/bench.o linux-x64 40000 50000 fast   # TYG_OPT_FAST
```

The arguments are the output file, the target, the number of procedures, the number of data symbols, and an optional `fast`. `make bench` runs the same program; set `BENCH_TARGET` and `BENCH_ARGS` (for example `BENCH_ARGS="40000 50000 fast"`). The timings cover building and writing the module only. Linking the object, and compiling C output, are not timed.

---

## License

`tinygen` is licensed under the **zlib license** — see [`LICENSE`](LICENSE). You may use it for any purpose, including in closed-source and commercial products, without attribution in shipped binaries.
