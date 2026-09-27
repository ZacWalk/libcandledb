# libcandledb

libcandledb is a C17 library that stores market ticks and candles, keyed by `(symbol, time, seq)`, in one file of
checksummed 64 KiB pages, for Windows x64 and Linux; it needs only dd.h, and reaches its file through a host table the
caller fills. The workspace's shared rules are in [dd's docs](../dd/README.md); this file holds what is particular to
libcandledb.

## Commands

Run from the repository root: `.\dd.ps1 <command>` in PowerShell on Windows, `./dd <command>` on Linux.

| Task | Command |
| --- | --- |
| Build Debug and Release | `.\dd.ps1 build` (`debug` or `release` for one) |
| Test, headless | `.\dd.ps1 test-debug` (`test-release`, `test` for both) |
| One suite | `.\dd.ps1 test-debug -R candledb-keys`: what follows a test command goes to `ctest` |
| One case | `build\x64-windows\debug\candledb_tests.exe "keys.*"`; `--list` prints the names |
| A small cache | `.\dd.ps1 test-debug -L lowmem`, or the test program with `--cache 16` |
| The audited engine | `.\dd.ps1 test-debug -R candledb-audit` |
| Sanitizers | `.\dd.ps1 asan` (AddressSanitizer; on Linux, UBSan too) |
| Format | `.\dd.ps1 fmt` |
| Static analysis | `.\dd.ps1 debug`, then `pwsh ..\tools\analyze.ps1 -Project libcandledb` (`-Tidy` for clang-tidy) |
| The MSVC environment in this shell | `.\dd.ps1 env` |
| Remove the Windows builds | `.\dd.ps1 clean` |

`.\dd.ps1 test` runs everything: the twelve suites, the audited engine, the 16- and 32-page caches, the example, and
the header, `dd-h` and `alloc-sites` checks. Each run of the test program, and the example, has a folder of its own
under `build\x64-windows\<config>\tests`.

## Layout

- **`include/candledb.h`** is the public API and its contracts; **`include/candledb_os.h`** is the operating system's
  host, a target of its own (`candledb_os`) that the engine never links.
- **`src/candledb.c`** is the whole engine. `src/cdb_base.h` is private to the library and its tests: `CDB_CHECK`,
  the CRC-32C entry points, the audit hook and the test hooks that pin a cache page.
- **The engine builds twice**: `candledb`, and for the tests `candledb_audit`, which audits the structure at the end of
  every mutating call (`src/cdb_audit_on.c`), so a leaked pin fails the call that leaked it.
- **`tests/cdb_test.h`** holds `cdb_mem_fs`, an in-memory host that injects faults, and `cdb_fixture`. Every suite but
  `os` runs in memory; `os` makes real files in its test's folder.
- **A new suite goes in four places**: its source in `candledb_test_sources` and its name in `candledb_suites`
  (`CMakeLists.txt`), its `extern` in `tests/cdb_test.h`, and its entry in `suites[]` (`tests/candledb_tests_main.c`).
- **`include/dd.h`, `tests/dd_test.h`, `cmake/dd-h.cmake` and `cmake/dd-c.cmake`** are dd's, copied byte for byte.

## Rules

- **The engine has no file system and no allocator of its own**: files through the caller's `cdb_host`, memory from
  the caller's blocks and allocators; `alloc-sites` fails an allocation in `src` or `include`
  ([memory](../dd/docs/memory.md#the-rules)).
- **Pin every page**: reach one through `page_pin`, `symdir_pin` or `page_pin_zero`, mark changes with `page_dirty`, and
  `page_unpin` it on every path; its bytes are valid only while it is pinned.
- **Trust nothing read from the file**: check each link, count and length before use and return `DD_MALFORMED`
  naming the page; `CDB_CHECK` is for the engine's own bugs ([errors](../dd/docs/c.md#errors-and-checks)).
- **Spill only fresh pages**: a changed page the last commit can reach stays in the cache until the commit
  ([why](docs/design.md#the-page-cache)).
- **One transaction for each mutating call**: `write_begin`, then exactly one of `write_done`, `write_failed` and
  `write_nothing`.
- **Note, then finish**: record a failure with `note` where it happens; the public call's `finish` copies it into the
  caller's `dd_error`.
- **Keep tombstones**: a dropped symbol's directory slot carries other symbols' probe chains.
- **One thread for each `cdb_db`**: the engine has no lock in memory; handles and processes share a file through the
  host's lock ([threads](../dd/docs/threads.md#locks)).
- **A format change** changes `CDB_FORMAT_VERSION` and the low byte of `CDB_MAGIC` together, and design.md with them;
  an old file is then refused, as nothing migrates.
- **An API change** updates price-app in the same step.

## Boundaries

- **Always:** run the audited engine and the small caches (`-R candledb-audit`, `-L lowmem`) after touching the cache,
  a transaction, the index or a leaf.
- **Ask first:** changing `candledb.h` or `candledb_os.h`, the file format, the `cdb_host` contract, or
  `cmake/alloc-sites.cmake`, which every repository shares.
- **Never:** edit the files copied from dd, even through `fmt`. Change dd's master instead, then run
  `pwsh dd/sync.ps1` from the workspace root.
- **Never:** call `malloc` or the operating system from `src/candledb.c`; take memory from the caller, and reach files
  through `cdb_host`.
- **Never:** write an existing page in place before the undo journal that holds its old bytes is flushed, or claim more
  for a commit than [design.md](docs/design.md#durability-and-crash-safety) states; run `-R candledb-crash` after
  touching either.

## Before finishing

1. Build: `.\dd.ps1 build`. Warnings are errors.
2. Test what the change touches: `.\dd.ps1 test-debug -R candledb-<suite>`; then `.\dd.ps1 test`.
3. Sanitizers, which CI does not run: `.\dd.ps1 asan`, and `./dd asan` on Linux or in WSL.
4. Format: `.\dd.ps1 fmt`.
5. Analysis, for a change to `src`: `pwsh ..\tools\analyze.ps1 -Project libcandledb` after a debug build.
6. Build and test price-app, which builds this checkout as its sibling
   ([what depends on what](../dd/docs/workspace.md#what-depends-on-what)): `..\price-app\dd.ps1 test`.
7. Report the commands you ran, what failed, and the platforms you did not check; CI tests Release on Windows
   and Linux.

## Documents

| Read | When |
| --- | --- |
| [README.md](README.md) | for what the library is, and a first example |
| [docs/design.md](docs/design.md) | before changing the format, the cache, transactions, scans, the host or the tests |
| [docs/api.md](docs/api.md) | for the public calls, grouped, and their less obvious behaviour |
| [include/candledb.h](include/candledb.h) | for a call's exact contract |
| [../dd/docs/memory.md](../dd/docs/memory.md) | before allocating, or returning a result |
| [../dd/docs/testing.md](../dd/docs/testing.md) | before writing a test |
| [../dd/docs/build.md](../dd/docs/build.md) | for the `dd` wrappers, the checks and analysis |
