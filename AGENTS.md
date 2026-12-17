# dexter

dexter is a one-shot CLI that indexes C/C++ sources with tree-sitter and
answers definition, occurrence and caller queries. It replaces cscope +
quickr_cscope + `.semHighlight.vim` for Vim C navigation.

Design context, reached by need. These three pointers are always loaded so
the branch is recognised without opening `docs/`; [docs/AGENTS.md](docs/AGENTS.md)
is the index that owns the fuller trigger table when editing docs:

- Seam, startup or module split: [docs/architecture.md](docs/architecture.md)
  (unity build, `os_*` contracts, deferred work, test suites).
- Changing a decided behaviour, or asking why: [docs/segments.md](docs/segments.md)
  (the index: format, extraction limits, query semantics), [docs/session.md](docs/session.md)
  (the session protocol) or [docs/architecture.md](docs/architecture.md) (threading, language loading, open questions).
- Task touches Vim: [docs/vim-plugin.md](docs/vim-plugin.md) (internals:
  `editors/vim/` glue, highlight cache, smoke test; user surface in
  `editors/vim/doc/dexter.txt`) — disclosed, never loaded for core work.

Style: C11 / NRK conventions. Load the nrk-style skill for any new code, and
before adding an interface, function or data type. ***DO NOT SKIP THIS.***
Reviewers load it too, and flag style violations in the review.

## Code map

One translation unit per binary, one internal header: `src/dexter.c` is the
included umbrella (base types, `src/dexter.h` for shared types and non-core cross-module declarations,
`#include` chain, `dexter_run`), never compiled alone. Start from the task,
not the file name:

| Task | Start here |
| --- | --- |
| Command, flag, usage text, dispatch | `src/dexter.c` (`dexter_run`), `src/dexter.h` (non-core cross-module declarations), then `src/query.c` or `src/sync.c` |
| `Str`, `Arena`, `Out`, vec/bag, options, byte codecs | `src/core.c` (`str_trim`) |
| Path joins, parents, `..` resolution | `src/utils.c` (`path_*`, `path_common_score`) |
| Index record, segment format | `src/segment.c` (`Rec`, `SEG_FORMAT`, `segment_load`, `segment_bsearch`, `segment_name_off`, `segment_scope_str`, `segment_data_ok`) |
| Heap sort, sorted-`StrVec` search (`strs_lower_bound`, `strs_bsearch`, `strs_sortuniq`) | `src/sort.c` (`sort`, `sort_str`) |
| Extraction, tree-sitter boundary, grammar/language loading | `src/parse.c` (`parse_source`, `parse_init_langs`, `EXTS`/`lang_of`) |
| Discovery, `init`, refresh-before-query, dirty refresh, locking, threads, highlight cache | `src/sync.c` (`sync_refresh`, `sync_refresh_dirty`) |
| Session loop, watch drain, protocol framing | `src/session.c` (`cmd_session`) |
| `def` / `refs` / `callers` answers, `--at` resolution, hit ordering | `src/query.c` |
| POSIX syscalls (`os_read`, inotify watches), `main`, the startup 1.5 GiB arena, `os_oom` | `src/main_posix.c` (includes `src/watcher_inotify.c`) — the only platform files |
| Unit tests over a fake platform | `tests/test.c` + `tests/harness.c` |
| Real POSIX seam and end-to-end CLI behaviour | `tests/posix-test.c` |
| Vim commands, mappings, highlight sourcing | `editors/vim/` — read `editors/vim/doc/dexter.txt` (user surface) and [docs/vim-plugin.md](docs/vim-plugin.md) (internals) first |
| User-facing docs (README advertisement/onboarding, manpage, Vim help) | `README.md`, `etc/dexter.1`, `editors/vim/doc/dexter.txt` — manpage owns CLI, Vim help owns plugin surface |

## Build and test

	make   # ./dexter, release
	make -sf etc/dev.mk unit   # fake-platform suite only, the fast edit loop; gate is below
	make -sf etc/dev.mk -j4 test lint analyze   # full gate: all test suites + CLI/Vim smoke, diff reminders, strict static analysis

Success is silent: the tests print nothing and exit 0.
Failure prints diagnostics, so keep suites and recipes that way.

***ALWAYS run the full gate before a new commit*** and act on
what it prints. `lint` reads the unstaged diff (HEAD's own patch on a clean tree)
and names the NRK arena pitfalls the compiler cannot judge (see the
nrk-style skill); `analyze` runs strict alongside it: gcc `-fanalyzer` and
clang-tidy (config `etc/.clang-tidy`) over `src/main_posix.c`, `-Werror` in
dev.mk only, never production. The script exits 0 whatever it finds, but
`analyze` fails on analyzer findings and on a missing clang-tidy, so its exit
status is the signal too.

Tests validate the code and must never dictate how it is written: a valid change
that breaks a test means the test is wrong.

## Pitfalls & local norms

Local norms only — generic NRK rules (arena lifetimes and naming,
scratch-by-value, `str_to_cstr` at boundaries, the libc-free `os_*` seam)
live in the nrk-style skill, loaded for any new code, and dexter's seam
contracts in [docs/architecture.md](docs/architecture.md); restating them
here makes two copies to drift. One line each, imperative, stating the
target behaviour. This section is self-improving: when a change fixes a
*local* mistake a future agent would plausibly repeat, add its one-liner
here in the same change — the fix is not done until the repeat is
prevented. Doc-specific repeats go to [docs/AGENTS.md](docs/AGENTS.md).

- Put declarations (types and prototypes) in one `declarations` block at the
  top of a module; let every definition follow it. Cross-module declarations
  live in `src/dexter.h` instead (core.c's own building blocks are declared
  in core.c, first in the chain); subsystem-local ones get no declaration.
  (nrk-style does not settle this; dexter does.)
- Prefer the fake platform in `tests/test.c`; reach for `posix-test.c` only
  for what only real syscalls show (kinds, `lstat`, I/O errors, listing).
- Never memmove a buffer a just-returned `Str` slice aliases; advance an
  offset instead and compact only once the slice is dead.
- An `Arena` copied by value is a snapshot, not a stream: once a copy
  lives in a struct, allocate only through that copy, never through the
  original local (two fronts, one range, silent overwrite).
- `OUT_PENDING` is 0: a zero-filled `FileOutcome` array reads as fully
  queued, so mark unqueued outcomes non-pending before queueing workers.
- Inline a helper or flag with a single caller. KISS.
- CAST only where width narrows or sign actually changes; an identity cast after
  a range check (e.g. `ssize_t` to `Size`) is noise.
- Discovery paths disagree on kinds (git lists links, walk doesn't); absorb
  that at the `lstat` stat gate: a non-regular source is `OUT_SKIPPED`,
  never an error that bricks queries.
- `segment_head` bounds `rec_count` against the record bytes, so parse it on
  the whole segment, never a front-only slice; to cache a head, carry it and
  re-slice `head.path` into the cached front bytes.
- Load the `git-commit` skill before writing any commit message.

## Keeping the docs true

Docs are a cache of the code, kept honest by the change that makes them
stale: update the owning doc, code-map row and index pointer in the same
change; move a meaning rather than copying it, and delete the stale line
rather than caveating it. If a pointer or map row misled you, fix it before
finishing. Done means every touched file, behaviour and command is
accounted for above or in its owning doc.

## ADRs

When a change settles a permanent, hard-to-reverse decision a future
reader would otherwise relitigate, offer an ADR ([docs/adr/INDEX.md](docs/adr/INDEX.md))
and let the user accept or refuse it. Offer sparingly: an ADR is a
permanent entry in the git repo. Keep it minimal and factual — status,
context, decision, consequences; reasons, no advocacy.
