# dexter

dexter is a one-shot CLI that indexes C/C++ sources with tree-sitter and
answers definition, occurrence and caller queries. It replaces cscope +
quickr_cscope + `.semHighlight.vim` for Vim C navigation.

Design context, reached by need. These pointers are always loaded so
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
- Reading or editing `src/`: [src/AGENTS.md](src/AGENTS.md) — `nrk-style`
  governs the code there: load the skill before reading or writing
  code there. Loaded on entry to `src/`.
- Reading or writing C in `tests/`: [tests/AGENTS.md](tests/AGENTS.md) — same rule,
  C only (`vim-smoke.*` is shell/Vim). Loaded on entry to `tests/`.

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
| `def` / `refs` / `assign` / `callers` answers, `--at` resolution, hit ordering | `src/query.c` |
| POSIX syscalls (`os_read`, inotify watches), `main`, the startup 1.5 GiB arena, `os_oom` | `src/main_posix.c` (includes `src/watcher_inotify.c`) — the only platform files |
| Unit tests over a fake platform | `tests/test.c` + `tests/harness.c` |
| Real POSIX seam and end-to-end CLI behaviour | `tests/posix-test.c` |
| Vim commands, mappings, highlight sourcing | `editors/vim/` — read `editors/vim/doc/dexter.txt` (user surface) and [docs/vim-plugin.md](docs/vim-plugin.md) (internals) first |
| User-facing docs (README advertisement/onboarding, manpage, Vim help) | `README.md`, `etc/dexter.1`, `editors/vim/doc/dexter.txt` — manpage owns CLI, Vim help owns plugin surface |

## Build and test

	make   # ./dexter, release
	make -sf etc/dev.mk test-lite   # fake-platform suite only, the fast edit loop; gate is below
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

Cross-tree norms only — each tree's code repeats live with that tree:
`src/` in [src/AGENTS.md](src/AGENTS.md), `tests/` in
[tests/AGENTS.md](tests/AGENTS.md), docs in [docs/AGENTS.md](docs/AGENTS.md).
One line each, imperative and positive, stating the target behaviour,
no war story. This section is
self-improving: when a change fixes a repeatable mistake, add its
one-liner to the owning file in the same change — the fix is not done
until the repeat is prevented.

- Load the `git-commit` skill before writing any commit message.

## Keeping the docs true

Docs are a cache of the code, kept honest by the change that makes them
stale. These rules govern every doc in the project — `docs/`, README,
manpage and Vim help alike:

- **Same change, same commit.** A change to code, layout, a command, the
  segment format or a file name updates the doc that owns it — and the
  index pointer and code-map row if a pointer moved — in the same change.
- **Move, never copy.** A meaning lives in exactly one file; elsewhere,
  link to it with the branch that should trigger the reach. A restated
  lookup (a Makefile recipe, a prototype) rots; point at the source of
  truth and keep only the unwritten convention or the reason.
- **Delete stale lines.** When a line stops being true, remove it rather
  than adding a caveat beside it. If a pointer or map row misled you, fix
  it before finishing — that is part of the change, not a follow-up.
- **Done means:** every behaviour, file and command the change touched is
  accounted for by its owning doc, the code map above, or the change
  states that no doc moved.

## ADRs

When a change settles a permanent, hard-to-reverse decision a future
reader would otherwise relitigate, offer an ADR ([docs/adr/INDEX.md](docs/adr/INDEX.md))
and let the user accept or refuse it. Offer sparingly: an ADR is a
permanent entry in the git repo. Keep it minimal and factual — status,
context, decision, consequences; reasons, no advocacy.
