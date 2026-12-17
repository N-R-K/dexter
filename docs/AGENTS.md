# dexter docs

Index for this directory. Read the file whose branch matches the task; the
root `AGENTS.md` carries the always-loaded map to all of them. Each meaning
has one home here — this index points, it does not restate:

| File | Holds | Reach for it when |
| --- | --- | --- |
| [architecture.md](architecture.md) | Current architecture: the unity build, the startup handoff, the `os_*` seam contracts, threading, language loading, what is deferred, the test suites, open questions | Touching the platform seam, startup, module split, or adding an `os_*` primitive |
| [segments.md](segments.md) | What the index holds and how it is kept: record kinds and scopes, extraction limits, the segment layout's limits, the refresh model, the query read path and `--at` resolution | Touching parse.c, segment.c, sync.c or query.c, or asking why the index answered the way it did |
| [session.md](session.md) | The session protocol and its rules: framing, freshness, arena lifetimes, failure policy — the server half; the client half is [vim-plugin.md](vim-plugin.md) | Touching session.c or the wire protocol, or debugging a live session |
| [adr/INDEX.md](adr/INDEX.md) | Architecture Decision Records: numbered permanent decisions (rejections and choices), one file each | Recording a decision, or checking why something is rejected |
| [vim-plugin.md](vim-plugin.md) | The Vim plugin internals: how the `editors/vim/` glue calls the CLI, the highlight-cache mechanism, Vim ground facts, the Vim smoke test (the user surface — commands, options, mappings — is owned by `editors/vim/doc/dexter.txt`, `:help dexter`) | The task touches `editors/vim/` internals, `tests/vim-smoke.*`, or `vim-highlight` from the Vim side |

## Keeping these docs true

- **Same change, same commit.** A change to code, layout, a command, the
  segment format or a file name updates the doc that owns it — and this
  index and the root code map if a pointer moved — in the same change.
- **Move, never copy.** A meaning lives in exactly one file; elsewhere,
  link to it with the branch that should trigger the reach. A restated
  lookup (a Makefile recipe, a prototype) rots; point at the source of
  truth and keep only the unwritten convention or the reason here.
- **Delete stale lines.** When a line stops being true, remove it rather
  than adding a caveat beside it. If a doc or a pointer misled you, fix it
  before finishing — that is part of the task, not a follow-up.
- **Done means:** every behaviour, file and command the change touched is
  accounted for by its owning doc, or the change states that no doc moved.

## Pitfalls, docs-local

One-line, imperative, positive — the target behaviour, no war story.
Repeated *code* mistakes go to "Pitfalls & local norms" in the root
`AGENTS.md`, their always-loaded home; doc-specific repeats land here:

- Point at the owning file for a fact the environment already answers
  (a build recipe, a symbol's location); prose copies are caches that rot.
- Add a new doc by adding its row above in the same change, with the
  branches that should trigger reading it — an unindexed file is invisible.
- Mark emphasis in `etc/dexter.1` with the GNU line macros (`.B`, `.I`,
  `.BR`, `.IR`, `.BI`, `.RB`, e.g.), one per source line; no `\f` escapes.
