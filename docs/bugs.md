# bugs

Open bugs, filed for later work. The remaining entry carries its
repro, root cause, a fix sketch, and the test that must land with the
fix. Filed 2026-12-12 from the `src/session.c` audit.

## 3. `refresh` replies `.\tok` when ensure/lock failed

- **Where:** `src/session.c:434`–447 (`session_locked_dirty`),
  `src/session.c:479`–481 (`session_apply`), `src/session.c:775`.
- **Repro:** Replace `.dexter` with a regular file mid-session, then
  send `refresh`. `sync_ensure` fails, nothing is refreshed, and the
  client still receives `.\tok`.
- **Cause:** `session_locked_dirty` returns void and swallows
  prepare/lock failure; `session_apply` returns 0 on the dirty path
  (its contract comment at `src/session.c:461` promises nonzero only
  for full-refresh failure); `cmd_session` maps 0 to `.\tok`.
- **Fix sketch:** Return a bool from `session_locked_dirty` covering
  ensure/lock failure only — per-file worker errors must stay
  stderr-only with an ok reply, as `tests/test.c:1644` expects — and
  propagate it through `session_apply`.
- **Test needed:** A fake-platform knob to fail `os_lock` or
  `sync_ensure` (the fake `os_lock` at `tests/test.c:288` cannot fail
  today), asserting the `refresh failed` reply.
