# libc — the C toolchain for Fastix user programs

Builds musl and compiler-rt's builtins into `build/sysroot/usr/{include,lib}` and makes
`build/bin/fastix-cc`, the compiler command for Fastix programs (docs/adr/0007-musl-toolchain.md).

- `CMakeLists.txt`: compiler-rt builtins library, the `musl` build target, `fastix-cc`, and
  `fastix_libc_program()` for test programs built with `fastix-cc`.
- `build_musl.sh`: copies `third_party/musl` (never edited) to `build/musl/src`, lays
  `musl_port/` over it, then runs musl's `configure` and `make install`.
- `fastix-cc/fastix-cc.in`: template for `build/bin/fastix-cc`.
- `musl_port/` (from Step 5B): Fastix files that replace musl files of the same path.

compiler-rt sources come from `tools/fetch_compiler_rt.sh` (run by `tools/build.sh`) into `.deps/`.

```sh
build/bin/fastix-cc -O2 -o hello hello.c   # static AArch64 ELF for Fastix
```
