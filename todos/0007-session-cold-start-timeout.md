# First query on a cold session cancels at 256 ms; retries fail busy for up to 60 s

Filed: 2026-12-13

Where: `SessionQuery`, `Await`, `FillText` in
`editors/vim/autoload/dexter.vim` (256 ms budget in `SessionQuery` and
`FillText`; 60 s drain deadline in `Await`).

Repro/evidence: the first reply of a fresh session pays spawn plus the
startup refresh, which routinely exceeds 256 ms — `tests/vim-smoke.vim`
polls `:DexterRefs` in a retry loop for up to 20 s ("the first query in a
fresh session … normally blows the 256 ms read budget, cancelling into
the drain"), and the delaying shim in `tests/vim-smoke.sh` pins the
cancel → "session busy" → drain-recovery sequence. A user doing the same
`Ctrl+]` on a cold or large project gets "session slow, query cancelled",
then "session busy" on every retry until the stale reply drains (up to
60 s), with no knob and no way to stop/restart the session short of
quitting Vim.

Note the asymmetry: `Highlight` already special-cases the first reply
(`sess.replies == 0` waits without bound); queries do not.

Investigate options: (a) first-reply or larger budget for the cold query,
(b) a `timeout_ms` option through `dexter#OptionsSet` (the key must also
join `OptionsSet`'s valid-key list or it is rejected as unknown), (c) queue one
retry to run after the drain instead of failing fast as busy,
(d) expose stop/restart over the existing `DropSession`/`StopAll`.

Unknowns: typical cold refresh times on large trees; whether the busy
fail-fast is ever the wanted behaviour (it protects the drained stream
framing, which any retry design must preserve).

Test needed: extend the slow-session smoke section — a first query
against a delayed session either answers or recovers by the chosen
mechanism without a manual second `Ctrl+]`.
