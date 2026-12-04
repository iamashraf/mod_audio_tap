---
name: delete-comment
description: Use when cleaning up code comments in mod_audio_tap, when `make lint` fails on the comment ratchet (mk/comments.txt), or when a change adds a comment that records a decision. Sorts each comment into a category, deletes it or moves the decision out of the repository, lowers the ratchet baseline and proves behaviour did not change.
---

# Delete comments

A comment stays only if it states a contract the code cannot show. Decision records live outside the repository, never in it. `make lint` counts comment lines per C file against `mk/comments.txt` and fails on any change.

## 1. Categorise

List every comment in the files you touch, with its line. Give each one category:

| Code | Category | Action |
|---|---|---|
| T | Tautology: repeats the code, a section ruler, boilerplate, an editor modeline | Delete |
| Tn | A better name, enum, test name or assert message could carry it | Leave it. Rename first, in its own change, then delete |
| S | Stale or wrong about the code now | Fix it if it is a contract, else delete |
| E | Excuse for a known weakness in our own code | Delete, and report the weakness so the owner can track it |
| D | A non-obvious decision | Move it out of the repository (step 2) |
| K | Header API contract: ownership, return values, preconditions, thread and lock rules | Keep |
| X | Exempt: SPDX, licence notice, shebang, `cppcheck-suppress`, `static ok`, `wall clock ok`, `clang-format off/on`, `NOLINT`, commented examples in sample configs | Keep |

Check S and E against the code as it is now. A workaround for a FreeSWITCH or libwebsockets defect is D, not E.

## 2. Move decisions out

- Write the decision into the owner's decision records, which are kept outside the repository. Ask the owner where they are; never add them to the repository. Plain words, no em dashes. Keep the upstream file and function it relies on.
- If the comment guards a concurrency, memory-safety or security rule, keep one line that states the rule, with no record number: `/* Never attach once an unload has begun. */`. Otherwise delete it.

## 3. Lower the baseline

1. Run `make format`: deleting a trailing comment changes alignment.
2. Run `make comments-baseline` on the host. It rewrites `mk/comments.txt`.
3. Check that `git diff mk/comments.txt` only lowers numbers. A rise needs a reason in review.

## 4. Verify

Comment changes must not change behaviour.

- C: strip comments from the old (`git show <base>:<file>`) and new file, collapse whitespace, and compare. String literals must match exactly. Objects of the pure files (`gcc -O2 -g0 -DNDEBUG -DTAP_STANDALONE -c`) must be byte-identical; files that use `__LINE__` (asserts, FreeSWITCH log macros) differ by line only.
- Python: `ast.dump(ast.parse(old)) == ast.dump(ast.parse(new))`.
- Make, Containerfile, shell, YAML, XML: compare with comment lines removed. A `#` inside a heredoc or a generated script is content.
- Run `make lint`, `make check`, `make receiver-test`, `make valgrind` and `make helgrind`. Do not edit the tree while valgrind runs: `test/integration/vg_gate.py` reads source lines by number.

Report the lines removed per area, the decisions moved, and every weakness an E comment named.
