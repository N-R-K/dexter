# todos

Deferred, actionable work items: one ticket per file. To work here, read this
file and `ls` the folder — filenames are the inventory; there is no index.

## Scope

Bugs and concrete deferred tasks (features, refactors, investigations) that
carry enough facts to start work without rediscovering context. Roadmap lines
in [docs/architecture.md](../docs/architecture.md)'s Deferred table and
undecided questions in [docs/architecture.md](../docs/architecture.md) ("Open questions") stay there; file a
ticket here when an item becomes concrete, and adjust the old line in the
same commit. Add a ticket only when the user asks for one.

## Numbering

Tickets are `NNNN-<short-description>.md`, permanently incremental and never
reused, even after deletion. The slug is a lowercase kebab-case short
description; the number guarantees uniqueness.

Next ticket: 0012

Increment that counter in the same commit that creates a ticket from it.

## Tickets

Mandated format is only `# <title>` and a `Filed: YYYY-MM-DD` line. Beyond
that: factual and minimal — everything a worker needs, nothing else. State
where (file:symbol; symbol names over line numbers, which rot), the repro or
goal/context, the known cause or evidence, a fix/approach sketch, and the
test needed. No repetition, no status/priority boilerplate, and mark
unknowns unknown rather than speculating.

File a ticket in the same commit as the change or audit that defers the work.
Tickets are open-only: delete the file in the same commit as the fix and test
that complete it.
