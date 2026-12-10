# GEMINI.md

Read and follow `AGENTS.md` and `FORMAT.md` before every task. They are the rules for this project.

1. Start with `AGENTS.md` Section 0 (Quick Rules), then read `PROGRESS.md` to see where the project stands.
2. A task is done only when `tools/check.sh` prints `ALL CHECKS PASSED`. Do not say a task is finished, fixed, or working without that output.
3. Never edit `third_party/`, add entries to `tools/rules_allow.txt`, or weaken or delete a test to make a check pass. Ask the owner instead.
4. Before reporting a code change as done, follow `.agents/skills/fastix-change-review/SKILL.md`.
5. If this file and `AGENTS.md` disagree, `AGENTS.md` wins.
