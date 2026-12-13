# :DexterInit defaults to Vim's cwd, not the edited file's project

Filed: 2026-12-13

Where: `dexter#Init` (`Init`) in `editors/vim/autoload/dexter.vim`; the
`DexterInit` command in `editors/vim/plugin/dexter.vim` (no `-complete`);
the behaviour is stated in `docs/vim-plugin.md` "Surface, in brief".

Repro: launch Vim outside the file's project (e.g. from `$HOME` with the
project elsewhere, or after `:cd` away), open a file in the project, run
bare `:DexterInit`. It builds an index for Vim's cwd — possibly a huge
wrong tree, synchronously (`systemlist()` blocks the editor for the whole
build) — while queries on the file still miss with "no index above …
(run :DexterInit)" from `SessionQuery` (when cwd is not an ancestor of
the file; if cwd *is* an ancestor holding its own `.dexter`, queries
instead answer over the wrong tree). The doc states the cwd default
deliberately mirrors bare `dexter init`; the cost remains.

Decide/investigate:

- Default the root to the current file's directory (or its `RootFor`
  ancestor when one exists), falling back to cwd when there is no file
  (unnamed/scratch/quickfix buffer) — or keep cwd and only echo the
  resolved root before running so the mistake is visible first.
- Add `-complete=dir` to `DexterInit`; `Init` already unescapes
  completion-inserted backslashes, so the command side is the missing half.
- Keep the build synchronous, or run it as a job with completion reporting
  (today output is dumped line-by-line via `echomsg` after the fact).

Unknown: which default users expect — file directory vs nearest `.dexter`
root vs cwd parity with the CLI.

Test needed: smoke case — `:cd` to an unrelated directory, edit a file in a
fresh tree, bare `:DexterInit` builds that file's project and a following
query answers.
