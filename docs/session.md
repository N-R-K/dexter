# dexter session

The server half of `dexter session [--path PATH] [ROOT]`: one long-lived
process serving an already-initialized root over stdin/stdout for its
lifetime. The client half is the Vim glue — see
[vim-plugin.md](vim-plugin.md). There is no `init` inside; the one-shot CLI
is unchanged and shares the core, segment format, lock and on-disk index.

`--path` and a positional ROOT are mutually exclusive; with `--path` the
root is re-resolved from the file exactly as a one-shot query resolves it.

## Protocol

- The first line out is the greeting `. <TAB> hello <TAB> 1 <TAB> <enc-root>`,
  sent before the initial refresh: protocol version 1, the root as resolved,
  so a client spawning by `--path` learns the canonical root; a mismatched
  plugin can refuse the pairing instead of failing cryptically.
- The one-shot commands pay, per invocation, a process spawn, `git
  ls-files`, a grammar reload, a full stat pass and whole-segment reads —
  the session exists to amortize those.
- Requests, one line each, TAB-separated fields:

  ```
  def       <name> <path> <at>    at = LINE:COL or empty; `callers` has no <at>
  refs      <name> <path> <at>
  assign    <name> <path> <at>
  callers   <name> <path>
  highlight                     refresh like a query, then reply with the highlight-cache path
  refresh                       force a full stat refresh now
  quit                          exit 0 (EOF also exits 0)
  ```

- String fields are percent-encoded (unreserved `[0-9A-Za-z-_.~]` pass
  through, every other byte `%HH` uppercase) — exactly what a Vim client's
  `uri_encode()` produces (`pct_plain` in src/core.c), and it makes tabs and
  newlines inside a path unrepresentable as framing. Fixed positional
  fields (empty = absent, trailing empties omittable) are the v1 shape;
  `key=value` fields are a possible later change (see Open questions in
  [architecture.md](architecture.md#open-questions)).
- Responses: hit lines `<enc-path> <TAB> <line> <TAB> <col>`, then a
  terminator `.` `<TAB>` `ok` or `.` `<TAB>` `error`. A request that fails
  before any hit sends `!<TAB><static clause>` first. The `highlight` reply
  is one `<enc-path>` line naming `ROOT/.dexter/highlight`, then the
  terminator.
- Hit text is not sent — the client never needed it, and dropping it drops
  the source-file read `seg_query` does for the CLI.
- Nothing but protocol bytes reaches fd 1: refresh logging uses a silent
  sink; diagnostics go to stderr.
- Lines are capped at 8192 bytes plus newline; an overlong line is drained
  to its newline and answered with an error, never truncated into a
  plausible request.
- SIGPIPE is ignored: a dead client surfaces as the sticky `Out` error and a
  clean exit.

## Freshness

Watches are registered on the root and every directory holding sources
*before* the initial full refresh; the queue is drained once right after
(covering changes during startup), then once per request before the query is
answered — never across the blocking stdin read, and the flock is held only
around the refresh it guards.

Changed/created files re-index through the existing workers with the
`sync_current` gate skipped (the event already proved the change; small
queues run serially rather than spawning threads per save), and a file's new
stat reaches the retained table only when its segment was actually written,
so failures retry at the next event.

Rename cookies are deliberately not paired: `MOVED_FROM` deletes, `MOVED_TO`
adds, so a renamed directory rescans its subtree under its new paths (paths
are segment keys). A new directory gets a watch first, then a scan — a
subtree walk, or in a git repo one whole-repo `git ls-files` diffed against
the table so ignored files never sneak in. A dead directory drops its watch
and queues its files as deletions.

## Arena lifetimes

The startup mapping is carved once: `perm` (128 MiB when at least 512 MiB
remains, else a quarter) holds everything retained — session struct, sorted
file table and stats, grammar table, input buffer, watch backend state — at
roughly 2 MiB per 10k files; the `SegsStore` front-and-plucked-defs cache
pool (64 MiB under the same threshold, else an eighth) sits between `perm`
and `work`; `work` is
the remainder and is rewound per request. The three ranges are disjoint; the
refresh asserts `perm` against `work`, which is what makes the streams safe:
allocations through a copied arena that shares a front with a live stream
overwrite it (two such bugs were caught by tests while building this: a
snapshot arena allocated through after its owner moved on, and a reader that
memmoved under its own returned slice). Full refreshes diff-reuse the perm
table — survivors keep their path copies and stats slots, only inserts
allocate — so identical requests leave the perm front exactly where the first
request put it (the fake-platform test asserts this).

Accepted leaks, bounded by churn rather than queries: deleted files and
directories leave their perm bytes behind; a grown table array abandons its
old backing.

## Failure policy

Degrade, don't fail. Watch overflow, an exhausted kernel watch limit, a
failed drain, or no backend at all fall back to the existing full stat
refresh for that request (or the whole session), with one stderr warning;
the `refresh` verb is the manual escape hatch. Per-request errors (bad
fields, a failed refresh) reply and the loop continues. `os_oom()` still
exits the process — the client restarts the session, and temp-file-plus-
rename segment writes keep the disk index consistent.

Known limits:

- A directory that existed but held no sources and was no ancestor of one at
  startup is unwatched until a full refresh discovers files in it; a file
  created in such a directory during startup, after discovery, likewise
  waits for the next full refresh (the initial refresh reuses the
  watch-registration snapshot).
- Edits arriving over filesystems without local events (a remote NFS mount)
  can be missed until `refresh` or an overflow.
- Segment front matter and its plucked `PA_DEF` records are cached in the
  session pool across queries: a segment's defs are plucked when a whole
  segment is read, and a `def` whose segment was plucked is answered from the retained
  slice without re-reading the segment. Cached entries are not revalidated
  between queries — a segment damaged or rewritten externally under a
  retained front/pluck serves stale defs until the `refresh` verb (which
  clears the store), a source-dirty invalidation, or a records-reload
  failure evicts it; `.dexter/seg/` is not watched (a future direction).
  A segment that fails `segment_head` is never cached. `refs`, `callers`
  and `assign` are unchanged: records are read whole-file when a cached
  front contains the name, and damage under a cached front surfaces on
  that reload, which evicts the front so later probes re-read.
- `highlight` is regenerated whole after any change — O(all segments),
  accepted for v1.
