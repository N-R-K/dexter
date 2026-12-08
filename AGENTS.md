# dexter

dexter is a one-shot CLI that indexes C sources with tree-sitter and answers
what Vim's C navigation needs: go to a definition, list every occurrence of a
name, and list its callers. It replaces cscope + quickr_cscope +
`.semHighlight.vim`.

Design context: [doc/AGENTS.md](doc/AGENTS.md) — the startup handoff, the `os_*`
seam, the unity-build map and what is deliberately deferred.
[doc/PLAN.md](doc/PLAN.md) is the design log behind the index format, the sync
model and threading.

Style: C11 / NRK conventions. Load the nrk-style skill for any new code, and
before adding an interface, function or data type. ***DO NOT SKIP THIS.***

## Build and test

	make                        # ./dexter, release
	make -s -f etc/dev.mk test  # both suites under ASan/UBSan, then the smoke check

Success is silent: `make -s -f etc/dev.mk test` prints nothing and exits 0.
Failure prints diagnostics, so keep suites and recipes that way.

Tests validate the code and must never dictate how it is written: a valid change
that breaks a test means the test is wrong.
