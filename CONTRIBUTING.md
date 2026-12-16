# Contributing

Thanks for helping. tinygen is one translation unit: `src/tinygen.c` includes every other
`src/*.c`. Compile that one file only.

## Build

```sh
make            # build/tinygen.o and build/libtinygen.a
make examples   # build and run examples/
```

On Windows use `make.bat` from the repository root. It needs MSVC 2019 16.8 or later,
because `cl` has no `/std:c99` and `/std:c11` is the lowest mode that accepts the source.

## Test

```sh
make test                      # test/run.sh: emits objects for every target, runs what the host can run
make test TEST_ARGS="--docker" # also run the Linux targets in Docker
make.bat test                  # Windows, MSVC (make.bat test clang-cl for clang-cl)
```

Output is deterministic. To check that a change leaves the objects byte-identical:

```sh
sh test/run.sh --save /tmp/before     # on the old code
sh test/run.sh --compare /tmp/before  # on the new code
```

Use two runs. `--save` and `--compare` in one run fail before anything is written: the save could overwrite the reference the compare reads, and a run compared with itself always passes. Both runs need the same `CC`, flags, host and relative generated paths (CodeView embeds paths). Byte equality across compilers is not promised: nested builder calls like `f(g(), h())` run in a compiler-dependent argument order, which changes the IR of the same code.

`--save` and `--compare` use the objects of the current run only, never a `*.o` glob of `TG_TEST_OUT`, so leftovers of an older run do not count. Both fail if an emit fails or emits nothing.

`--compare` checks the same set in both directions: it reports an object missing from the directory, one that differs, and one the directory has that this run did not emit. A new test adds files, so save again after adding one. `--save` refuses a directory that holds `*.o` files this run does not emit (a removed or renamed test): use an empty one. It deletes nothing, and it refuses before the first copy if a target in the directory is a symlink, a directory or another non-file (it replaces a plain file by renaming a fresh copy over it). `--save` and `--compare` also refuse the directory this run writes its objects to.

Add a test with every behaviour change. The generators are in `test/*.c`, their mains in `test/*_main.c`.

## Adding an IR op

Add it at the end of the `tgOp` enum in `src/tg_ir.h`, just before `tgOp_COUNT`: never reorder or renumber. Then, in this order:

1. Builder: `src/build.c` emits it with `tg_instr`. An op no builder emits is backend only: say so in its enum comment.
2. Name: add it to `tg_op_names` in `src/dump.c`. A missing or extra name fails the build.
3. Operands: give it a `case` in `tg_for_each_vreg_slot` (`src/analysis.c`): which of `a`, `b`, `c`, `mem` it reads, which it writes, in call order. The visitor has no fallback, an unlisted op panics. Check the other switches over ops there too: `tg_op_is_pure`, `tg__cse_op`, the memory and side-effect walks.
4. Register allocation: `tg__alloc_target_op` in `src/regalloc.c` if it clobbers or wants fixed registers.
5. Lowering: a case in `src/x64_lower.c` and `src/a64_lower.c`. Their `default` is a `TG_PANIC`.
6. Unsupported: refuse a target or option that cannot lower it in the builder with `tg_fail`, so no lowerer sees it. A `TG_PANIC` is for a bug, not for user input.
7. C output: print it in `src/cgen.c`, or leave it to `tg_c_unsupported`, which fails the procedure with a message.
8. Tests: a case in a `test/*.c` generator that runs it, and `test/unsupported.c` for a refusal. Build with `-DTG_CHECK_IR` and compare objects with `--save` and `--compare`. An op no public builder call creates yet (backend-only) has no such case: add a generator that includes `../src/tinygen.c`, as `test/grow.c` does, and appends the op through the internal API.

## Sanitizers

`test/run.sh` reads `CC`, not `CFLAGS`, so put the flags in `CC`:

```sh
make test CC="gcc -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
```

CI runs this on Linux. Run it before you open a pull request that touches `src/`.

## Style

- C99 only. No compiler extensions in `src/` without a guard.
- Tabs for indentation in `src/`. Match the code around your change.
- No global or thread-local mutable state: independent modules must build concurrently.
- Comments say why, one line each. Skip the obvious.
- Keep the public API in `include/tinygen.h` and document new calls in the README table.

## Pull requests

Keep them small and focused. Say what changed, why, and how you tested it.
Add a line under `Unreleased` in `CHANGELOG.md` for any user-visible change.
