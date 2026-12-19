# Avoid recursion in parsing

Filed: 2026-12-19

Goal: the tree walk in `src/parse.c` recurses over tree-sitter tree depth
with no bound, so a source file with deeply nested constructs exhausts the
stack and crashes dexter during `init` or a query refresh. Replace the
recursion with an explicit worklist so walk depth is bounded by arena
memory, not the C stack.

Where: `src/parse.c` — `parse_walk` and its cluster (`walk_children`,
`handle_call`, `handle_assign`), plus the self-recursive `walk_targs` and
`node_has_error`; state lives in `ParseCtx`. The directory walk
(`walk_list` in `src/sync.c`) is a separate, practically bounded recursion
and out of scope here.

Evidence (measured 2026-12-19, 8 MiB stack): nested parens, nested calls
or nested blocks in a function body index fine at 32k depth and segfault
at 48k (~200 B/level, two frames per level); with a 64 MiB stack, 256k
depth succeeds, confirming stack exhaustion. A 48k-component
`a::a::…` qualified chain survived — `node_has_error`/`walk_targs` frames
are smaller, so their threshold is higher but finite. Real code nests
~100 deep at most; crashing needs ~40 KB of deliberate nesting in one
expression (adversarial or generated code).

Test needed: the existing extraction suites (`tests/test.c`, posix
end-to-end) must pass unchanged — record order is observable — plus a
deep case (e.g. ~100k nested parens) asserting `parse_source` completes
and shallow records are still extracted.
