#!/usr/bin/env python3
"""check_rules.py - check the AGENTS.md / FORMAT.md rules that a program can check.

Usage:
  python3 tools/check_rules.py                 # source rules only
  python3 tools/check_rules.py --build build   # also size budgets (needs a finished build)
  python3 tools/check_rules.py --warnings LOG  # also fail on build warnings in LOG

Known, accepted exceptions live in tools/rules_allow.txt, one per line, each with a reason.
Only the owner may approve new entries. Entries that no longer match anything are reported
so the list only ever shrinks.
"""
import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ALLOW_FILE = os.path.join(ROOT, "tools", "rules_allow.txt")
MAX_FUNC_LINES = 50     # FORMAT.md 2.5
MAX_FILE_LINES = 800    # AGENTS.md 2.1 rule 3
MAX_PROGRESS_LINES = 150  # AGENTS.md 2 rule 10
LLVM_BIN = os.environ.get("LLVM_BIN", "/opt/homebrew/opt/llvm/bin")
# Paths that changed code must be accompanied by a PROGRESS.md update.
CODE_DIRS = ("arch/", "include/", "libs/", "servers/", "drivers/", "tests/", "tools/",
             "userland/", "libc/", "rootfs/", "bench/", "config/", "CMakeLists.txt")


def git(*args):
    out = subprocess.run(["git", "-C", ROOT, *args], capture_output=True, text=True, check=True)
    return out.stdout


def fastix_files(exts):
    """Tracked + new (untracked, not ignored) Fastix files, never third_party/."""
    names = git("ls-files", "--cached", "--others", "--exclude-standard").split("\n")
    return sorted(n for n in set(names)
                  if n and not n.startswith("third_party/") and n.endswith(exts)
                  and os.path.isfile(os.path.join(ROOT, n)))


def read(path):
    with open(os.path.join(ROOT, path), encoding="utf-8", errors="replace") as f:
        return f.read()


class Allow:
    """tools/rules_allow.txt: `<kind> <path> [<name>]  # reason`."""

    def __init__(self):
        self.entries = {}
        if not os.path.exists(ALLOW_FILE):
            return
        for no, line in enumerate(read(os.path.relpath(ALLOW_FILE, ROOT)).splitlines(), 1):
            body, _, reason = line.partition("#")
            parts = body.split()
            if not parts:
                continue
            if not reason.strip():
                print(f"rules_allow.txt:{no}: entry has no '# reason'")
                sys.exit(2)
            self.entries[tuple(parts)] = False

    def ok(self, *key):
        if key in self.entries:
            self.entries[key] = True
            return True
        return False

    def unused(self):
        return [" ".join(k) for k, used in self.entries.items() if not used]


def strip_code(text):
    """Blanks out comments and string/char literals, keeping line breaks."""
    pattern = r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\''
    return re.sub(pattern, lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)


def functions(text):
    """Yields (name, first_line, body_lines). Relies on FORMAT.md 2.1: a function's opening
    brace is alone at column 0 and nothing else puts a brace there."""
    lines = strip_code(text).split("\n")
    i = 0
    while i < len(lines):
        if not lines[i].startswith("{"):
            i += 1
            continue
        start = i - 1  # walk back to the start of the signature (first non-indented line)
        while start > 0 and lines[start][:1] in (" ", "\t"):
            start -= 1
        names = re.findall(r"(\w+)\s*\(", " ".join(lines[start:i]))
        depth, end = 0, i
        for end in range(i, len(lines)):
            depth += lines[end].count("{") - lines[end].count("}")
            if depth == 0:
                break
        yield (names[0] if names else "?"), start + 1, end - i - 1
        i = end + 1


def check_function_and_file_length(allow, errors):
    for path in fastix_files((".c", ".h")):
        text = read(path)
        nlines = text.count("\n")
        if nlines > MAX_FILE_LINES and not allow.ok("long-file", path):
            errors.append(f"{path}: {nlines} lines (limit {MAX_FILE_LINES}; split the file)")
        for name, line, body in functions(text):
            if body > MAX_FUNC_LINES and not allow.ok("long-function", path, name):
                errors.append(f"{path}:{line}: {name}() is {body} lines "
                              f"(limit {MAX_FUNC_LINES}; split it into named steps)")


def check_file_headers(errors):
    for path in fastix_files((".c", ".h", ".S")):
        if not read(path).lstrip().startswith(("/*", "//")):
            errors.append(f"{path}: must start with a comment saying the file's job")


def check_includes(allow, errors):
    """userland/ never sees seL4 (AGENTS.md 4.2); include/fastix and libos stay pure C."""
    for path in fastix_files((".c", ".h")):
        pure = path.startswith(("userland/", "include/fastix/", "libs/libos/"))
        if pure and re.search(r"#\s*include\s*<sel4/", read(path)) \
                and not allow.ok("sel4-include", path):
            errors.append(f"{path}: includes <sel4/...>; this directory must not use seL4")


def check_arch_code(allow, errors):
    """CPU-specific seL4 calls belong in arch/ (AGENTS.md 3.3)."""
    for path in fastix_files((".c", ".h")):
        if path.startswith("arch/"):
            continue
        if re.search(r"\bseL4_ARM_\w+|\btpidr_el0\b|\bCNTVCT_EL0\b", strip_code(read(path))) \
                and not allow.ok("arch-specific", path):
            errors.append(f"{path}: uses ARM-only code outside arch/ (wrap it in arch/<arch>/)")


def check_fastix_defines(allow, errors):
    """FASTIX_* constants live only in include/fastix/ (FORMAT.md 2.4); header guards are fine."""
    for path in fastix_files((".c", ".h")):
        if path.startswith("include/fastix/"):
            continue
        for name in re.findall(r"^\s*#\s*define\s+(FASTIX_\w+)", read(path), flags=re.M):
            if not name.endswith("_H") and not allow.ok("fastix-define", path, name):
                errors.append(f"{path}: defines {name}; FASTIX_* constants belong in "
                              "include/fastix/ (single source of truth)")


def check_format(errors):
    """All Fastix C code matches .clang-format (fix with tools/format.sh)."""
    files = fastix_files((".c", ".h"))
    out = subprocess.run([os.path.join(LLVM_BIN, "clang-format"), "--dry-run", *files],
                         cwd=ROOT, capture_output=True, text=True, check=False).stderr
    bad = sorted(set(re.findall(r"^(\S+?):\d+:\d+: warning: code should be clang-formatted",
                                out, flags=re.M)))
    for path in bad:
        errors.append(f"{os.path.relpath(path, ROOT) if os.path.isabs(path) else path}: "
                      "not formatted (run tools/format.sh)")


def check_todo(errors):
    for path in fastix_files((".c", ".h", ".S", ".py", ".sh")):
        if path == "tools/check_rules.py":
            continue  # this file names the markers it looks for
        for no, line in enumerate(read(path).splitlines(), 1):
            if re.search(r"\b(TODO|FIXME|XXX)\b", line):
                errors.append(f"{path}:{no}: TODO/FIXME left in code (FORMAT.md 2.8)")


def check_readmes(errors):
    servers = os.path.join(ROOT, "servers")
    for name in sorted(os.listdir(servers)):
        if os.path.isdir(os.path.join(servers, name)) and \
                not os.path.isfile(os.path.join(servers, name, "README.md")):
            errors.append(f"servers/{name}/README.md is missing (AGENTS.md 2.1 rule 9)")


def check_third_party(errors, report):
    status = git("submodule", "status", "--recursive")
    for line in status.splitlines():
        if line.startswith("+"):
            errors.append(f"third_party moved off its pinned commit: {line.split()[1]}")
    # A submodule added since HEAD (an owner-approved new pin) is not an edit.
    pins = git("config", "-f", ".gitmodules", "--get-regexp", r"\.path$").split()[1::2]
    added = git("diff", "--cached", "--name-only", "--diff-filter=A", "HEAD", "--",
                "third_party").split()
    for path in git("diff", "--name-only", "HEAD", "--", "third_party").split():
        if path in added and path in pins and git("ls-files", "-s", path).startswith("160000"):
            report.append(f"  new third_party pin: {path} (not yet committed)")
            continue
        errors.append(f"{path}: third_party/ was edited (never edit upstream code)")
    for path in pins:
        if git("-C", path, "status", "--porcelain").strip():
            errors.append(f"{path}: files changed inside the submodule (never edit upstream code)")


def check_progress(base, errors):
    """Code changes since `base` must come with a PROGRESS.md update (AGENTS.md 2 rule 10)."""
    text = read("PROGRESS.md")
    if text.count("\n") > MAX_PROGRESS_LINES:
        errors.append(f"PROGRESS.md is {text.count(chr(10))} lines "
                      f"(limit {MAX_PROGRESS_LINES}; collapse old Done Log entries)")
    changed = set(git("diff", "--name-only", base).split())
    changed |= set(git("ls-files", "--others", "--exclude-standard").split())
    code = [p for p in changed if p.startswith(CODE_DIRS)]
    if code and "PROGRESS.md" not in changed:
        errors.append(f"code changed since {base} ({len(code)} files) but PROGRESS.md was not "
                      "updated")


def section_sizes(elf):
    out = subprocess.run([os.path.join(LLVM_BIN, "llvm-size"), "-A", elf],
                         capture_output=True, text=True, check=True).stdout
    total = 0
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[0].startswith((".text", ".rodata")):
            total += int(parts[1])
    return total


def embedded_images(elf):
    """Bytes of other programs embedded in procd (fastix_image_*_start/_end, images.S)."""
    out = subprocess.run([os.path.join(LLVM_BIN, "llvm-nm"), elf],
                         capture_output=True, text=True, check=True).stdout
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2].startswith("fastix_image_"):
            syms[parts[2]] = int(parts[0], 16)
    return sum(syms[s] - syms[s[:-4] + "_start"] for s in syms
               if s.endswith("_end") and s[:-4] + "_start" in syms)


def check_sizes(build, errors, report):
    config = read("include/fastix/config.h")
    budgets = {m.group(1).lower(): int(m.group(2)) for m in
               re.finditer(r"#define\s+FASTIX_BUDGET_(\w+)\s+(\d+)", config)}
    programs = [n for n in budgets if n != "driver"]
    drivers = [n for n in sorted(os.listdir(os.path.join(ROOT, "drivers")))
               if os.path.isfile(os.path.join(build, n))]
    for name in programs + drivers:
        elf = os.path.join(build, name)
        if not os.path.isfile(elf):
            continue  # not built yet (e.g. netd, ttyd)
        size = section_sizes(elf) - embedded_images(elf)
        limit = budgets.get(name, budgets.get("driver"))
        report.append(f"  size {name}: {size} B (budget {limit} B)")
        if size > limit:
            errors.append(f"{name}: .text+.rodata is {size} B, over its {limit} B budget "
                          "(AGENTS.md 14.4; changing a budget needs an ADR)")


def check_warnings(log, allow, errors):
    """Any build warning fails, except known upstream ones listed as `upstream-warning`."""
    patterns = [k[1:] for k in allow.entries if k[0] == "upstream-warning"]
    with open(log, encoding="utf-8", errors="replace") as f:
        for line in f:
            if "warning:" not in line:
                continue
            hit = [p for p in patterns if " ".join(p) in line]
            if hit:
                allow.ok("upstream-warning", *hit[0])
            else:
                errors.append(f"build warning: {line.strip()}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--build", help="build directory: also check size budgets")
    ap.add_argument("--warnings", help="build log: fail on any non-upstream warning")
    ap.add_argument("--base", default="HEAD",
                    help="git revision for the PROGRESS.md check (default: HEAD)")
    args = ap.parse_args()

    allow, errors, report = Allow(), [], []
    check_function_and_file_length(allow, errors)
    check_file_headers(errors)
    check_format(errors)
    check_includes(allow, errors)
    check_arch_code(allow, errors)
    check_fastix_defines(allow, errors)
    check_todo(errors)
    check_readmes(errors)
    check_third_party(errors, report)
    check_progress(args.base, errors)
    if args.build:
        check_sizes(args.build, errors, report)
    if args.warnings:
        check_warnings(args.warnings, allow, errors)
    full = bool(args.build and args.warnings)
    stale = [e for e in allow.unused() if full or not e.startswith("upstream-warning")]

    print("\n".join(report))
    for e in errors:
        print(f"RULE FAIL: {e}")
    for e in stale:
        print(f"RULE FAIL: tools/rules_allow.txt entry no longer needed, delete it: {e}")
    bad = len(errors) + len(stale)
    print(f"check_rules: {'PASS' if bad == 0 else f'FAIL ({bad} problems)'}")
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
