# tests

`nrk-style` governs the C here: load the skill before reading or writing
C in this tree. (`vim-smoke.*` is shell/Vim, not C.) Reviewers: load it
too and flag violations.

## Pitfalls & local norms

Format, routing and the self-improving rule: root
[AGENTS.md](../AGENTS.md) "Pitfalls & local norms".

- Prefer the fake platform in `test.c`; reach for `posix-test.c` only
  for what only real syscalls show (kinds, `lstat`, I/O errors, listing).
