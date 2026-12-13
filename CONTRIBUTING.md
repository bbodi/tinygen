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

`--compare` checks the same set of test objects: a new test adds files, so save again after adding one, or the comparison reports them as missing and fails.

Add a test with every behaviour change. The generators are in `test/*.c`, their mains in `test/*_main.c`.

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
