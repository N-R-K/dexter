# Vim highlight waits synchronously on BufEnter; make it async

Filed: 2026-12-13

Where: `dexter#Highlight` (`Highlight`) and `Await` in
`editors/vim/autoload/dexter.vim`; the `BufEnter` autocmd in
`editors/vim/plugin/dexter.vim`.

Evidence (yes, it is not async): `Highlight()` sends the session
`highlight` verb, then polls in `Await`'s `sleep 5m` loop. Channel
callbacks and timers fire during the sleep (see "Ground facts" in
`docs/vim-plugin.md`), but editor input is blocked for the duration. The
first reply of a session waits without bound (`sess.replies == 0` →
budget 0, paying the startup refresh); later replies may stall every
`BufEnter` up to the 256 ms budget. While a session is awaiting or
draining, `Highlight()` silently returns, so highlighting is skipped
until the next `BufEnter`.

Investigate: completion-driven highlighting — send the verb, return
immediately, and source the cache when the reply terminator lands
(`SessionLine` in `highlight` mode), deferred via `timer_start(0, …)` the
way `OpenQf` already defers the quickfix open past `'tagfunc'`. Repeated
`BufEnter`s while one highlight is in flight should coalesce, not queue.
Interplay with ticket 0008 (cross-project bleed): a late completion for
project A landing after the user moved to project B must not source A's
keywords over B's.

Unknowns: whether applying `:syntax` from a timer callback is safe in
every context the `BufEnter` path reaches today; what `VimLeavePre`
(`StopAll`) must cancel.

Test needed: with the delaying shim from `tests/vim-smoke.sh`, `BufEnter`
returns promptly and the keywords appear after the delay with no further
`BufEnter`.
