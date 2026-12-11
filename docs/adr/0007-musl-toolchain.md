# ADR 0007: musl, compiler-rt and `fastix-cc` (Phase 5A)

- **Status:** Accepted (2026-12-11, Phase 5A; owner approved the musl pin, the compiler-rt pin,
  and testing SQLite with `speedtest1` instead of its Tcl suite)
- **Context:** Phase 5 ports musl so ordinary C programs run on Fastix (AGENTS.md 7). Step 5A
  only builds the toolchain: a sysroot with musl and the compiler helper library, and a
  compiler command. Making musl's system calls reach Fastix servers is Step 5B.

## Decisions

1. **musl v1.2.6 as a submodule** (`third_party/musl`, upstream
   `https://git.musl-libc.org/git/musl`, commit `9fa28ece`). It is never edited.
   `libc/build_musl.sh` copies it into `build/musl/src`, lays `libc/musl_port/` over the copy
   (musl picks `src/<dir>/<arch>/*.c` and `arch/<arch>/` files over generic ones), and runs
   musl's own `configure` + `make install` into `build/sysroot/usr`. When the pin or the list
   of port files changes, the copy and its objects are deleted and rebuilt, so a removed port
   file never leaves its object in `libc.a`. Static only (`--disable-shared`) until Phase 8.

2. **compiler-rt builtins, built from source.** On AArch64 `long double` is 128-bit IEEE quad,
   done in software: musl's `printf`, `strtold` and `libm` need `__addtf3`, `__multf3`,
   `__floatsitf` and others. Homebrew's LLVM ships these only for macOS. LLVM no longer
   publishes a separate compiler-rt archive, so `tools/fetch_compiler_rt.sh` fetches just
   `compiler-rt/lib/builtins/` (2.6 MB, sparse git checkout) of `llvmorg-23.1.6`, the version
   of the Homebrew clang, pinned to commit `5b10d2d7`, into `.deps/` (not tracked, survives
   `check.sh`'s clean build). `libc/CMakeLists.txt` reads the `GENERIC_SOURCES` and
   `GENERIC_TF_SOURCES` lists from the pinned `CMakeLists.txt`, so the file list always matches
   the pin, and builds them with `aarch64/fp_mode.c` into
   `build/sysroot/usr/lib/libclang_rt.builtins-aarch64.a`. Left out: Apple-only files,
   `cpu_model/` (function multiversioning, needs `getauxval`), `emupac`, SME and outline
   atomics.

3. **`fastix-cc`** (`build/bin/fastix-cc`, from `libc/fastix-cc/fastix-cc.in`): clang with
   `--target=aarch64-none-elf`, `-nostdinc`, clang's resource headers then musl's headers, and
   for links `ld.lld`, `-static`, image base `FASTIX_EXEC_BASE`, `crt1.o crti.o ... -lc
   builtins crtn.o`. `-shared`, `-pie` and `-rdynamic` fail with a clear message for now. The
   target is a bare-metal ELF triple, not Linux: programs do not see `__linux__`. A real
   `aarch64-unknown-fastix` clang target is Phase 11A.

4. **Tests.** `tests/libc/libc_hello.c` is built with `fastix-cc` on every build. It uses
   `printf` of a `long double`, `malloc` and `strtod`, so a sysroot missing musl's stdio, malloc
   or the compiler-rt quad-float helpers fails the build. It does not run yet: stock musl makes
   Linux system calls (`svc 0`), which Fastix does not take. Step 5B replaces them.

## Consequences

- A first build fetches 2.6 MB from GitHub and builds musl (about 16 s on this M-series Mac);
  a no-change rebuild of the whole tree takes under 1 s.
- `tools/check_rules.py` accepts a newly added, staged submodule as a new pin (reported, not an
  error) and now fails on any changed file inside any submodule.
- Measured: `libc.a` 2.4 MB, `libclang_rt.builtins-aarch64.a` 170 KB; a `printf("hello\n")`
  program links to 6.7 KB stripped (budget 24 KB, AGENTS.md 1.4); `libc_hello` (long double
  `printf` + `strtod` + `malloc`) is 43 KB stripped.
