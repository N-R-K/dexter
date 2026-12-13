# Quickfix handling: refs/callers replace the user's list, always open, stale on miss

Filed: 2026-12-13

Where: `Qf` (the `setqflist([], 'r', …)` + `copen`), `Def`'s multi-hit
timer open via `OpenQf`, and `FillText`'s budget cut-off, all in
`editors/vim/autoload/dexter.vim`. Current behaviour is described in
`docs/vim-plugin.md` "How the glue calls the CLI" and "Misses".

What happens today, by example:

1. Clobber + focus theft. The user has `:make` or grep results in the
   quickfix list, then runs `:DexterRefs alpha` from a source buffer.
   `Qf` replaces that list outright (`setqflist` action `'r'`, title
   `dexter refs alpha`) and `copen`s — focus ends in the quickfix window
   at the default `'quickfix'` height. The previous list is not merged
   or stacked by the glue. (Unlike multi-def `Ctrl+]`, which hands focus
   back to the definition window via `OpenQf`.)
2. Stale-on-miss. `:DexterRefs alpha` fills 6 hits; then a typo'd
   `:DexterRefs alpah` echomsg's "dexter: no hits for alpah" (transient)
   and deliberately keeps the old list so a mistyped name does not lose
   the last good one. But the window still shows those 6 hits under the
   old title — indistinguishable at a glance from results for `alpah`,
   and empty text rows (below) look the same either way.
3. Multi-def jump-and-open. `Ctrl+]` on a name with two definitions lands
   on the first (standard `'tagfunc'` behaviour) *and* opens the quickfix
   window listing both, from a 0 ms timer (opening inside `'tagfunc'`
   would raise E1299). There is no `:tjump`-style pick-first prompt and
   no opt-out from the auto-open.
4. Blank hit text. Hits past the 256 ms `FillText` budget keep empty
   `text` — valid coordinates, blank lines in the list, unmarked as
   truncated. (The 32 MiB `readfile()` cap applies only on the disk path;
   a loaded buffer is filled via `getbufline()` regardless of size.)

Decide: accept as documented, or add configuration (through
`dexter#OptionsSet` — new keys must join its valid-key list or they are
rejected as unknown) — e.g. location list instead of quickfix, don't
open the window, open without taking focus — and/or mark truncated hit
text and stale-on-miss lists explicitly (title or a placeholder entry).

Unknown: whether `setqflist` action `'r'` preserves the replaced list in
the quickfix history (`:colder`/`:cnewer`), which decides how costly
case 1 actually is.

Test needed: per chosen behaviour, extend the refs/callers smoke cases
in `tests/vim-smoke.vim` (hit coords/text are pinned there; list titles
currently are not).
