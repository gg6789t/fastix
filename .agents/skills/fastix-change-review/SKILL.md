---
name: fastix-change-review
description: >-
  Use this skill before reporting any Fastix code change as done (a new step,
  feature, or fix in servers/, drivers/, libs/, or include/). It is the
  self-review that catches what tools/check.sh cannot: other code paths that
  touch what you changed, lost data, silently lowered limits, rules the checker
  misses, and incomplete Known Issues.
---

# Fastix change review

`tools/check.sh` proves the tests you wrote pass. It does not prove you wrote the
right tests. Phase 4E passed every check and still shipped a data-loss bug, a
limit cut from 64 MB to 16 MB, and "KNOWN ISSUES: None" while PROGRESS.md listed
one. Do every step below, after check.sh passes and before you report.

## 1. Find every other path that touches what you changed

For each new state, flag, resource or rule you added (for example "a page is
dirty", "a frame belongs to the page cache"), grep for every reader and writer,
not only the ones you built. In Fastix, always check these paths:

- procd copying user memory: every caller of `vms_read`, `vms_write`,
  `vms_write_user`, `vms_get_frame` (pipes, eventfd, futex, wait4/waitid,
  robust futex list at exit, exec argv/envp, pipe2 fd array).
- Address-space changes: fork (`vms_clone`), mprotect, munmap splits, exec,
  exit teardown, vfork.
- vfsd changes: eviction, truncate, unlink-while-open/mapped, sync, close.
- Deferred completions: work that finishes later (a parked thread woken by
  vfsd, a pipe writer, a child exit) after the state may have changed.

Write the list down. For each item answer: "if the object is in my new state,
does this path handle it?" Fix or test every "no" or "not sure".

## 2. Data-loss check (anything that caches, buffers or tracks changes)

- Can anything change the data without the tracker knowing (procd writing
  straight into a frame, DMA, another process)?
- What happens to a change made while writeback or I/O is in progress? Mark
  clean before writing, mark dirty again on failure.
- What happens when the write fails? Does a retry loop over a list always end?
- Is anything freed or evicted while something else still uses it?

## 3. Limits and error codes

Compare every limit before and after your change (sizes, counts, memory, FDs).
If one went down or a different errno appears (ENOMEM instead of ENOSPC),
write a test at and past the limit, and say it in the report.

## 4. Tests from the outside

- At least one test per path from step 1 that touches your feature, written
  from the user's side (for example `read()` from a pipe into a mapped file,
  then check the disk), not only the paths you built.
- Planted bugs must include at least one in an interaction path you did not
  build (remove a check in a caller), and a new test must catch it.
- Run the QEMU suite 20 times (`tests/run_qemu_tests.py --quiet`); report N/20.

## 5. Rules the checker does not see

- No magic numbers: limits and sizes come from `include/fastix/` (for example
  `FASTIX_PAGE_SIZE`, `FASTIX_PCACHE_MAX_FRAMES`), never a bare 4096.
- No test-only code in `servers/` or `drivers/`; put it in `tests/`.
- No `(void)` on a call that can fail and leave something leaked; reserve
  resources early so cleanup cannot fail.

## 6. Honest report

- Write "3 ways this change could lose data or break other code" and the test
  that covers each. If one has no test, it goes in KNOWN ISSUES.
- KNOWN ISSUES must include every limitation you wrote this task into
  PROGRESS.md, an ADR, a README or a code comment. Check with
  `git diff -- PROGRESS.md docs/`. Write "None" only if that list is empty.
- Mention every command that failed and why (for example an unknown option),
  even when the final answer is still right.
