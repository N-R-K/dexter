# Verify dexter highlight survives buffer/project switches; mtime guard may skip re-sourcing after groups are cleared by other means

Filed: 2026-12-13

Where: `dexter#Highlight` (`Highlight`) in `editors/vim/autoload/dexter.vim`
(the `syntax clear dexterDefine dexterType dexterConstant` + source, and
the `b:dexter_hl_mtime` guard); the `BufReadPost` unlet in
`editors/vim/plugin/dexter.vim`.

Original suspicion (cross-project bleed) does not hold as stated: Vim
syntax items are per-buffer, so sourcing project B's cache in B's buffer
does not clear project A's groups, and an A buffer that was unloaded in
the meantime re-sources on return because `BufReadPost` unlets
`b:dexter_hl_mtime`. Verify this on a current Vim before touching code
(smoke: edit A → B → A with A still loaded, and with A unloaded).

The live suspect is narrower: anything that clears the dexter groups in a
buffer *without* a reload — a colorscheme change, `:syntax clear`, a
user's own syntax script — after which `Highlight` early-returns on
`BufEnter` (cache mtime unchanged) and the dexter highlighting stays gone
until the buffer is reloaded or the cache mtime changes.

Decide: accept (reselecting needs a reload), or make `Highlight`
re-source when the dexter groups are absent in the current buffer
(e.g. probe with `hlexists()`/an item listing) regardless of mtime.
Interplay with ticket 0006 (async highlight): a completion-driven design
must not reintroduce a cross-project overwrite.

Unknown: whether `hlexists('dexterDefine')` distinguishes "group defined
but empty" from "cleared" reliably enough to drive re-sourcing.

Test needed: two-project smoke fixture for the A → B → A cases above,
plus a case where the groups are cleared externally between `BufEnter`s
and the chosen behaviour (restore or not) is pinned.
