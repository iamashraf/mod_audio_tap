---
name: delete-comment
description: Use when a change in mod_audio_tap adds or touches code comments, when reviewing comments, or when a comment records a decision. Keeps only what the code cannot show, deletes restatement, history and excuses, fixes stale text, and proves behaviour did not change.
---

# Delete comments

Comment only what the code cannot show, such as a rule that must not be broken or a non-obvious reason. One line where possible. Do not restate the code or narrate history.

## 1. Review

List every comment the change adds or touches, with its line. Check each against the code as it is now, not by its wording.

| Comment | Action |
|---|---|
| Restates the code, a section ruler, boilerplate, an editor modeline | Delete |
| History: what the code used to do, how it got here | Delete |
| Excuse for a known weakness in our own code | Delete, and report the weakness so the owner can track it |
| Stale or wrong about the code now | Fix it if it is a contract or rule, else delete |
| A better name, enum, test name or assert message could carry it | Rename first, in its own change, then delete |
| A non-obvious decision | Move it out of the repository (step 2) |
| Header contract: ownership, return values, preconditions, thread and lock rules | Keep |
| A rule that guards concurrency, memory safety or security | Keep, as one line |
| SPDX and licence notice, shebang, tool directives (`cppcheck-suppress`, `static ok`, `wall clock ok`, `clang-format off/on`, `NOLINT`), commented examples in sample configs | Keep |

A workaround for a FreeSWITCH or libwebsockets defect is a decision, not an excuse.

## 2. Move decisions out

- Write the decision into the owner's decision records, which are kept outside the repository. Ask the owner where they are; never add them to the repository. Keep the upstream file and function it relies on.
- If the comment guards a concurrency, memory-safety or security rule, keep one line that states the rule: `/* Never attach once an unload has begun. */`. Otherwise delete it.

## 3. Verify

Comment changes must not change behaviour.

- Run `make format` if a trailing comment changed length: alignment may move.
- C: strip comments from the old (`git show <base>:<file>`) and new file, collapse whitespace, and compare. String literals must match exactly.
- Python: `ast.dump(ast.parse(old)) == ast.dump(ast.parse(new))`. Docstrings are in the AST, so a changed docstring shows here; check that nothing else differs.
- Make, Containerfile, shell, YAML, XML: compare with comment lines removed. A `#` inside a heredoc or a generated script is content.
- Run `make lint`, `make check` and `make receiver-test`. Do not edit the tree while `make valgrind` runs: `test/integration/vg_gate.py` reads source lines by number.

Report the comments removed or fixed, the decisions moved, and every weakness an excuse named.
