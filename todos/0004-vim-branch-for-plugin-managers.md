# Vim-only branch for plugin managers

Filed: 2026-12-12

Goal: a `vim` branch on the same remote whose root is only the plugin
tree, so plugin managers could clone a clean branch directly —
assumed forms `{'branch': 'vim'}`, pinned `vim-vX.Y.Z`, unverified
against a live manager (see Unknowns) — instead of cloning the
full-source repo and loading `editors/vim/` via a runtimepath option.
That runtimepath form works in plain Vim today (`tests/vim-smoke.sh`
loads `editors/vim/` that way); this branch is for the clean clone only.

Where: plugin source is `editors/vim/plugin/dexter.vim` and
`editors/vim/autoload/dexter.vim`; install requirements and the plugin
surface are owned by `editors/vim/doc/dexter.txt` (internals in
`docs/vim-plugin.md`); the version coupling is the
session protocol in `src/session.c` (`cmd_session`) and
`vim-highlight` (`cmd_vim_highlight` in `src/query.c`) reaching
`sync_maybe_highlight` in `src/sync.c` via `sync_refresh_disc`.

Prerequisite, blocking at filing: tagged releases and a release
checklist did not exist yet (no tags at filing); the checklist would
be added manually when the time came, with deliberately no separate
ticket for it. Update 2026-12-20: `v0.1.0` is tagged and the
checklist is `etc/release.md`, but this ticket is deferred past that
release by decision — no `vim` branch was cut for it. The full-source
tag naming scheme was unknown until the release process settled;
`vX.Y.Z` below is an assumed example.

Approach, decided at filing: orphan branch with incremental commits,
fast-forward pushes only (not `git subtree split`).

- First tagged release: create the orphan `vim` branch. Root commit
  holds `plugin/`, `autoload/` and `doc/` copied from that tag's `editors/vim/`,
  `UNLICENSE` from the repo root at that tag, and a branch-only README
  (its source of truth lives on the `vim` branch, not the
  full-source branch).
- Each later tagged release: one commit on `vim` copying the new
  `editors/vim/` tree, the commit message citing the source tag (e.g.
  `vim: sync plugin from vX.Y.Z`). Update `UNLICENSE`/README in the
  same commit only when they change. Tag the commit `vim-vX.Y.Z`:
  the `vX.Y.Z` tag points at the full-source commit, not at this
  branch's commit, so the duplicate namespace is needed for pinning.
- If `editors/vim/` is unchanged since the previous release: no empty
  commit; `vim-vX.Y.Z` tags the existing branch tip.
- Never force-push. Existing manager clones must update by
  fast-forward.

Branch README contents: the manager install forms (branch and tagged
pin), a short summary of the requirements in `editors/vim/doc/dexter.txt`,
and the pairing rule — `vim-vX.Y.Z` pairs with dexter `vX.Y.Z`, the
branch tip pairs with the latest tagged release, never with a dev
build. The fuller pairing investigation (a protocol version
handshake) is an open question tracked in `docs/architecture.md` (Open questions), not part of this
ticket.

Verification needed, per release: the branch's `plugin/`,
`autoload/` and `doc/` trees diff empty against the source tag's `editors/vim/`,
and the branch's `UNLICENSE` diffs empty against the tag's repo-root
`UNLICENSE`, before pushing (the orphan copy is manual; these are
its completeness checks), and the push is fast-forward. At first
creation only, confirm a fresh clone of `vim` loads as a
plugin-manager runtimepath root; whether `tests/vim-smoke.sh` can
target a branch root is unknown — today it targets `editors/vim/` on
the full-source branch. The source tag itself passing the test
suites is the release checklist's concern, not this ticket's.

Unknowns: where the release checklist will live and its format; the
full-source tag naming scheme; which manager forms beyond the
assumed `{'branch': 'vim'}` example belong in the README (none was
verified against a live manager at filing).
