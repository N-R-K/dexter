# dexter

dexter is a one-shot CLI that indexes C/C++ sources with tree-sitter and answers
what Vim's C navigation needs: go to a definition, list every occurrence of a
name, and list its callers. It replaces cscope + quickr_cscope +
`.semHighlight.vim`.

Design context, reached by need:

- [doc/AGENTS.md](doc/AGENTS.md) — current architecture: the unity build, the
  startup handoff, the `os_*` seam contracts, what is deferred, the test suites.
- [doc/PLAN.md](doc/PLAN.md) — the design log: the segment format, the refresh
  model, extraction rules and known limits, rejected alternatives, and the
  threading and grammar-loading decisions.

Style: C11 / NRK conventions. Load the nrk-style skill for any new code, and
before adding an interface, function or data type. ***DO NOT SKIP THIS.***

## Build and test

	make                        # ./dexter, release
	make -s -f etc/dev.mk test  # both suites under ASan/UBSan, then the smoke check
	make -s -f etc/dev.mk lint  # reminders about the change at hand, on stderr

Success is silent: `make -s -f etc/dev.mk test` prints nothing and exits 0.
Failure prints diagnostics, so keep suites and recipes that way.

***ALWAYS run `make -s -f etc/dev.mk lint` before a new commit*** and act on
what it prints. It reads the unstaged diff (HEAD's own patch on a clean tree)
and names the lines the compiler cannot judge: an `Arena a` (that name is the
permanent arena, a scratch copy is `scratch`) and a new function taking
`Arena *` that returns no arena data (it takes `Arena scratch` by value
instead). It exits 0 whatever it finds, so its output, not its exit status,
is the signal.

Tests validate the code and must never dictate how it is written: a valid change
that breaks a test means the test is wrong.
