# `refresh` replies `.\tok` when ensure/lock failed

Filed: 2026-12-12 (from the `src/session.c` audit)

- **Where:** `src/session.c:243`–256 (`session_locked_dirty`),
  `src/session.c:265`–286 (`session_apply`, contract comment at `:266`),
  `src/session.c:568`–575 (`cmd_session` reply mapping).
- **Repro:** Replace `.dexter` with a regular file mid-session, then
  send `refresh`. `sync_ensure` fails, nothing is refreshed, and the
  client still receives `.\tok`.
- **Cause:** `session_locked_dirty` returns void and swallows
  prepare/lock failure; `session_apply` returns 0 on the dirty path
  (its contract comment promises nonzero only for full-refresh
  failure); `cmd_session` maps 0 to `.\tok`.
- **Fix sketch:** Return a bool from `session_locked_dirty` covering
  ensure/lock failure only — per-file worker errors must stay
  stderr-only with an ok reply, as the fake-platform read-failure case
  in `tests/test.c` expects — and propagate it through
  `session_apply`.
- **Test needed:** A fake-platform knob to fail `os_lock` or
  `sync_ensure` (the fake `os_lock` at `tests/test.c:289` cannot fail
  today), asserting the `refresh failed` reply.
