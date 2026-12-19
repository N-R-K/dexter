# src

`nrk-style` governs all code here: load the skill before reading or
writing code here. Reviewers: load it too and flag violations.

## Pitfalls & local norms

Format, routing and the self-improving rule: root
[AGENTS.md](../AGENTS.md) "Pitfalls & local norms".

- Put declarations (types and prototypes) in one `declarations` block at the
  top of a module; let every definition follow it. Cross-module declarations
  live in `dexter.h` instead (core.c's own building blocks are declared
  in core.c, first in the chain); subsystem-local ones get no declaration.
  (nrk-style does not settle this; dexter does.)
- Advance an offset into a buffer while a just-returned `Str` slice aliases
  it; compact only once the slice is dead.
- An `Arena` copied by value is a snapshot, not a stream: once a copy
  lives in a struct, allocate only through that copy, never through the
  original local (two fronts, one range, silent overwrite).
- Absorb kind disagreement at the `lstat` stat gate (git lists links, walk
  doesn't): a non-regular discovered source is `OUT_SKIPPED`, never an
  error that bricks queries.
- `segment_head` bounds `rec_count` against the record bytes, so parse it on
  the whole segment, never a front-only slice; to cache a head, carry it and
  re-slice `head.path` into the cached front bytes.
- Revive refreshes every per-entry slice before `valid`: tombstone nodes
  persist in the trie, so a `front`/`defs`/`head` not overwritten
  resurrects the previous file's bytes.
