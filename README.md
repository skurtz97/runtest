# runtest

A fast, zero-dependency, parallel C23 test runner for POSIX and z/OS.

Runs tests concurrently in isolated per-worker scratch directories using `posix_spawnp()` on POSIX systems and `spawn()` on z/OS (no `fork()` in the harness).

## Features

- **Two test modes out of the box:**
  - **Exit-code tests:** Run any executable (or any script via `-r RUNNER`). Exit `0` passes, exit `77` skips, non-zero fails and prints captured output.
  - **Golden-file (`.exp`) tests:** When a sibling `<base>.exp` (or `<base><suffix>.exp` via `-s`) exists, compares normalized output + `[status N]` in memory and invokes `diff -u` only on failure. Pass `-u` to update `.exp` files.
- **Parallel & isolated:** `-j N` runs tests concurrently, each in its own clean temporary working directory (`PWD`).
- **Large-suite ergonomics:** `-k PATTERN` filtering (repeatable), `-T SECONDS` per-test timeouts, `-x` fail-fast, `-F` rerun-failed, `-t` timing breakdown, `-l` list-only, `-w CMD` wrapper (e.g. Valgrind), and `--tap` (TAP v13 output).

## Build

```sh
make
make check
make install   # installs to /usr/local/bin/runtest
```

## Usage

```sh
runtest [options] [path ...]
```

Examples:

```sh
# Run all executable tests under tests/
runtest tests

# Run *.sh tests using a custom shell, 8 jobs, with timings
runtest -r ./mysh -j 8 -t tests

# Filter by substring, with 5s per-test timeout
runtest -k parser -k redir -T 5 tests

# Rerun only tests that failed in the previous run
runtest -F tests

# Emit TAP v13 output
runtest --tap tests
```

## Development

```sh
make check         # run self-test suite
make format-check  # verify clang-format
make tidy          # run clang-tidy
```

See [STANDARDS.md](STANDARDS.md) for engineering standards.

## License

MIT — see [LICENSE](LICENSE).
