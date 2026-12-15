# Design log

## Goal

Replace cscope + quickr_cscope + `.semHighlight.vim` for C navigation and
highlight in Vim. Required operations: go-to-definition (`Ctrl+]`), all
occurrences of a symbol (quickfix), callers of a function (quickfix), plus the
macro/type/enum highlight keywords the old setup emitted. Constraints: C11 +
NRK style, fast fresh indexing (multi-core), fast Vim
startup (lazy), small/simple Vim(9)script glue.

## Ground facts that shaped the design

- **tree-sitter:** the allocator is four global function pointers with no
  context pointer (`ts_set_allocator` before any other API call, and only
  replaceable when no live objects share it) — not arena-friendly, and no safe
  per-parse arena shim exists because the core reallocates. Parser, tree,
  query and cursor have explicit create/delete lifetimes; a `TSNode` is a 32B
  handle valid only while its tree lives. Tree-sitter gives syntax trees but
  no symbol index or xref: index, query and storage are ours to build. C++
  sources parse with their own grammar.
- **quicktags, rejected:** emits definitions/tags only — no references, no
  callers, no xref. Forking it would solve defs/highlight, not the required
  operations.
- **cscope's model** covers defs + calls/callers + occurrences (+ assignments)
  in one DB, which maps directly onto the required operations.

## Parsing boundary (decided)

A wrapper can hide tree-sitter's lifetimes and ergonomics; it cannot make it
arena-friendly. The accepted compromise: the parser uses libc `malloc`/`free`
internally, application code never sees `TS*` types, and only the needed
facts are copied into arena-owned records before the parser objects are
destroyed. Only static node-type/field strings cross the boundary.

Shipped in `src/parse.c`:
`static Parsed parse_source(GrammarFn *langs[], Arena *a, Str rel, Str src)`.
`parse_init_langs` (see Build & language loading) fills the caller-owned
`langs` table once, after discovery; `parse_source` picks the slot for the
path's language and returns the arena-owned name table and records directly
— no `Lang` argument, no out-parameter. Behaviour: create parser, set
language, full parse, walk nodes, copy names/kinds/lines into records, delete
tree and parser, return. A per-file parser create/destroy is fine for a
one-shot full parse; reuse is an optimisation, not an API concern.

## Extraction

The shipped record is the segment's `Rec` (see Segment format): a name
offset, a scope offset (-1 = none), line, column, a `kind` byte (`PK_*` in
`parse.c`: name, func, type, var, field, enum, macro, param — labels are not
extracted) and an `attr` byte (`PA_*`: def/decl for symbols, call/use/assign
for references; plain uses are references, not symbols).

`scope` is the enclosing function name for params, locals, calls, uses and
assigns; the tag/typedef name for struct members (an anonymous
`typedef struct {...} T;` scopes its members to `T`; named tags scope to the
tag); empty at file scope. Enum constants are ordinary identifiers and are
not scoped to their enum. For a reference, `(path, scope)` identifies the
enclosing function definition within a file — the `--at` resolution in Query
leans on that.

Extraction rules confirmed on real C:

- A function declarator without a body (prototype, including `static`) is
  `PA_DECL`; only a `function_definition` is `PA_DEF`.
- `extern` variables are `PA_DECL`; other declarations are `PA_DEF` (tentative
  at file scope, real for locals).
- Multiple declarators in one declaration and function-pointer typedefs are
  handled.
- `parse_error` is advisory, not fatal: real files report errors from
  `MISSING`/preprocessor quirks and still extract usefully.

Known limits, accepted for now:

- **Namespaces are merged by name.** Tags, typedef names, members and ordinary
  identifiers share one namespace, so `typedef struct Point {...} Point;`
  yields two `type` defs named `Point`. The record carries no
  tag/namespace distinction; the `kind` byte can gain values later without a
  layout change.
- **Member resolution is name-based.** `p->x`, `q.y`, `s->fn()` carry no
  struct inference (cscope-like), so field go-to-def can be ambiguous across
  structs.
- **Indirect calls** through a function-pointer variable are recorded as a
  call to that variable's name.
- **The preprocessor is not evaluated:** both branches of a conditional may
  contribute defs/refs.
- **Block scope is function-level:** shadowing within a function is not
  distinguished.

## Caching & storage (decided)

The index is a directory of per-file segments, queried by a one-shot CLI. No
sqlite, no global index, no global merge, and no cscope database-format or
protocol compatibility — only the end result matters. A long-lived daemon is
a later option; the store is chosen so the same files serve both.

### Layout

`ROOT/.dexter/`:

- `format` — the segment format (`SEG_FORMAT`) in hex; a mismatch with the
  binary wipes `seg/` and rebuilds.
- `lock` — `flock` target that serialises updates.
- `seg/<hash64(root-relative path)>.seg` — one segment per source file.
- `highlight` — the Vim keyword list; its generation contract is in
  [vim-plugin.md](vim-plugin.md#highlight-cache-vim-highlight).

There is no `root` file: `.dexter` itself is the repository marker and its
parent is the root. The name may be a real directory or a symlink to one, and
the index below it is used through ordinary path resolution; a dangling
symlink is an error rather than something init creates. Ownership is
deliberately not recorded, so two repositories sharing one symlink target get
no protection or namespacing.

A query finds the root by walking up from `--path` (or the cwd) to the nearest
directory holding `.dexter`, and fails with a hint to run `dexter init` when
there is none; there is no `.git`/`.hg`/`.svn` search and no fallback to the
starting directory. `dexter init [ROOT]` names the root explicitly (default
cwd, used literally after lexical canonicalization), creates `.dexter/seg`
and indexes before it returns. Files indexed: `git ls-files -co
--exclude-standard -- '*.c' '*.h' '*.cc' '*.cpp' '*.cxx' '*.hh' '*.hpp' '*.hxx'`,
falling back to walking those extensions and
skipping dot-prefixed names where `git` is unavailable or fails (full
discovery on every invocation — see Init and refresh). Discovered
non-regular files (symlinks — including broken ones — FIFOs, etc.) are
skipped in both discovery paths and counted in `skipped=` where
discovery lists them (walk mode never lists a link, so it is not
counted), while genuine stat/read errors still fail a full refresh
(the dirty path warns and retains by design). `.dexter` is local
data, so it wants a user/global VCS ignore rule; dexter never edits an ignore
file itself.

### Segment format

An 80-byte header — magic `DXTRDEV1`, format version (i32, `SEG_FORMAT=3`),
codec (i32, 0 = none), then i64 lengths/counts: root-relative path length,
name count, record count, name-blob size, source size, source mtime in ns,
and u64 source-content hash and path hash — then the root-relative path, the
name blob (NUL-terminated names), one i32 offset per name, and fixed 16-byte
records `{i32 name offset, i32 scope offset (-1 = none), i32 line, u16 col,
u8 kind, u8 attr}`. The wire layout is unchanged, so there is no format
bump. The header keeps the path so a hash collision can be detected.

The per-name offsets are i32, which bounds one file's name blob at 2 GiB; a
file that ever breaks that is reported and skipped, and the refresh then
fails. Segments are
read whole with `os_read_file` and never `mmap`'d ([adr/0001](adr/0001-no-mmap-for-file-contents.md)); partial reads
(`os_open`/`os_pread`) stay deferred — see [architecture.md](architecture.md).
A query needs no
line text from the index: a hit's text is read from
the source file at query time (as cscope does), so no source text is
duplicated in the index.

Writes are temp file + `rename`, so a reader racing an update sees the old or
the new segment; every query runs its freshness pass under the `lock` before
reading (see Init and refresh). Known scaling limit of having no global
index: query cost grows with the number of source files.

`codec` is reserved for zstd, the best ratio/speed trade-off measured (lz4's
ratio was not worth the plumbing; xz is cold-storage only). If it is used,
the name table stays uncompressed (every query binary-searches it) and the
payload is block-framed so a one-hit query decodes one block.

### Invalidation

Each segment records its source file's size, mtime (ns) and content hash. The
hash is free at index time because parsing reads the bytes anyway; the
default gate is size+mtime, and hash-based checking is a later config option
that needs no reindex. Unsaved buffer content is never indexed — only files
on disk.

### Init and refresh (the only writer)

`dexter init` is the one explicit setup step; every query then runs the same
update before it reads anything (`def`, `refs`, `callers` and `vim-highlight`
share that path). An update takes the index `lock` with a blocking exclusive
`flock`, derives the file list (full discovery on every invocation), stats
each file, reparses only files whose size/mtime differ from their segment
header (or that have none), writes only those segments, sweeps segments whose
source file is gone, recreates a missing `highlight` and resets data left
by another format. A second updater blocks in the kernel and, once the lock
is free, runs its own freshness pass before answering: there is no busy exit
and no stale answer. A valid current-format index makes `init` report
`already initialized` without a source refresh; anything incomplete or
damaged is repaired by that same update, since the index is disposable cache
data. There is no global manifest — file→segment is `hash64(path)` — and the
sweep finds orphans by comparing the `seg/` `readdir` listing against the
expected segment filenames (`hash64(relpath).seg`) computed from the live
file list, without reading any segment, so there is nothing to keep
consistent and nothing to merge. A full rebuild is `rm -rf` of
`ROOT/.dexter`.

Routine refreshes are silent: only `init` reports what it indexed. A failed
update exits nonzero before any answer is printed.

### Query (`def`, `refs`, `callers`)

Every query first walks up from `--path` (the file it is about) or the
cwd to the nearest `.dexter`, refreshes that index (see above) and only then
reads. A missing marker or a failed refresh exits nonzero with a diagnostic
and no old or partial results, and the diagnostic points at `dexter init`.

`dexter refs NAME` walks `seg/` in `os_listing` order and reads each whole
segment with `os_read_file`, deliberately not a `pread` model: the segments
are small, a whole-file read is the shortest complete change, and
`os_open`/`os_pread` stay deferred. It binary-searches the segment's name
table for NAME, then linearly scans that segment's records for the name's
blob offset and prints `<absolute path>:<line>:<col>: <text>`, taking the
text from the source file (empty when the source is gone or shorter than the
record's line). Paths are absolute so a jump does not depend on the
cwd. Hits come out in listing and record order, unsorted, and an empty result
exits 0. A segment that fails `segment_head` is what the refresh repairs, so
the read path has no stale-segment advisory.

`def` and `callers` are the same read path over a mask on the record's `attr`
byte: `def` keeps `PA_DEF` only, with no fallback to `PA_DECL` prototypes
(ctags and cscope's "global definition" search do the same), `callers` keeps
`PA_CALL` only, and `refs` keeps everything. (`assign` would be the `PA_ASSIGN`
mask; it is not a command yet.) The segment is user-writable, so the byte is
bounded before it shifts. All three accept `--path PATH`: the walk-up starts
at PATH when it is a directory and at PATH's parent otherwise, and at the
process cwd when there is no `--path`.

`def` and `refs` also accept `--at LINE:COL` (1-based; the caller passes
its cursor when the name came from a cursor). The query first finds the record for
NAME at that location in the `--path` file's segment; if none has that name
there, `--at` is discarded and the answer is the name-wide one above (likewise
with no `--path`, which names no buffer file). Otherwise the definition scope
is strict precedence, not union: a definition in the cursor record's scope in
the same segment wins — so a same-named function in another file cannot
match — then a file-scope definition, else name-wide. A field use (`p.x`)
never resolves this way: the parser cannot know its struct, so a same-named
local must not claim it. `def` then reports only definitions in that scope;
`refs` restricts to that scope only when the scope is non-empty and its
definition is a local variable or parameter — a global's uses live in many
scopes and stay listed. `callers` takes no `--at` and stays name-wide, with
no annotation of the calling function in its output: naming the caller was
considered and declined (the scope is on the record; the output stays
name-wide).

For `def`, when `--path` names a file under the root, hits are ordered by
their longest common directory-prefix with the buffer file (leading path
components, a filename counting only on an identical path), stable within a
tier, so same-tree definitions come first and a same-named test double stays
listed only after them; the hit set is unchanged. Without `--path` the
listing order stands. `refs` and `callers` order is unaffected, and `--at`
scope resolution is unchanged.

### Rejected, with measurements

- **SQLite** (flat schema, index on name): build and dependency cost, a large
  file, and a schema to own and version, for queries that are three name
  lookups.
- **Single snapshot file** (sorted name index + postings): queries are fast,
  but every save re-derives the whole file. That is cscope's model and the
  source of its manual-feeling `cscope -b` rebuild.
- **Global name interning:** the duplicated name bytes across per-file
  segments measured only a few hundred KB — not worth a global structure.

## Threading (built)

The seam, modelled on quicktags (`src/ctags.cpp`; skeeto-style itself says
nothing about threads):

```c
// Run fn(ws+i) for i in [0, n): ws+0 on the caller, the rest on new
// threads; a slot that cannot start is skipped. Returns when all end.
static void os_parallel(Os *, Worker *ws, i32 n, void (*fn)(Worker *));
```

There is no `os_ncpu`: `AppCtx.ncpu` already carries `sysconf` from `main`.
`Worker` (defined in `sync.c`, its only consumer) holds that worker's slice
of the parent scratch arena. Only the per-file body of `sync_refresh` runs in
parallel; discovery, the stat pass, sweep and highlight writing stay serial.

The platform mapping is 1.5 GiB. At the parallel point the remaining scratch
(`scratch.end - scratch.beg`) is carved into `n` equal slices, one per worker,
reset per file; `n = 1` gets the whole remainder, less the ~88 B/file the
stat/outcome arrays add over the old `keep[]` byte. `n` starts at `min(requested, queued files)` and is reduced while a
slice would fall below 128 MiB. Requested comes from `DEXTER_NTHREADS`,
handed raw as `ctx.env.DEXTER_NTHREADS` and parsed strictly in the core:
unset, empty, garbage or ≤ 0 falls back to `ncpu`; a valid value is respected
even above `ncpu` (then capped by queued count and the slice floor);
`DEXTER_NTHREADS=1` forces the serial path.

The file list is complete before the first thread starts (one serial stat
pass over the name-sorted files, then queued indices sorted by size
descending), so the queue is an atomic counter in the job struct, not a
structure: each worker draws the next index with an atomic fetch-add and
exits when it passes the end. No worker ever waits, so no futex, mutex,
condvar or backoff appears in the design, and size-descending order keeps one
large file from starting last and finishing alone. (pathdup's futex hand-off
was rejected for the same reason: our list is known up front and each file
owns its output.) The counter is a plain `Size` driven by the GNU
`__atomic_fetch_add` builtin for now; abstracting it behind backends (GNU
builtins vs C11 `<stdatomic.h>`) is later work.

Nothing is shared but the counter: whoever draws a file writes that file's
segment (temp + rename) plus its outcome slot, and after the join the caller
replays indexed/removed/error lines and counts in name order, so output is
byte-identical to the serial loop (the only loss is live progress lines).
Each `parse_source` call makes and frees its own `TSParser`, and
`ts_set_allocator` is never called, so tree-sitter stays on thread-safe libc
`malloc`. Job state lives in a struct passed in (no statics) and per-file
failures are results in outcome slots rather than `exit()`, so the same code
serves a later daemon; a parked pool would be a separate seam. A worker that
cannot start is simply skipped: the shared counter means the caller and the
started workers still draw every file. Tests run the fake `os_parallel` serially,
exercise the real pthreads in `posix-test`, and race-check the whole suite
under ThreadSanitizer (`posix-test-tsan`).

Accepted limit: the slice floor is a floor only — a source needing more than
128 MiB of arena (about 44 MB at the measured density of ~3.0× source size
after the last-scope memo, survivor-dup removal and segmented bags;
sqlite3.c, at 9.6 MB of source, peaks at ~27.7 MiB) will `os_oom()`-die under
parallelism where serial succeeds. `DEXTER_NTHREADS=1` is the workaround.

## Build & language loading (decided)

System libraries, nothing vendored: link only core `libtree-sitter` (plus
`-ldl`); the grammars are loaded at runtime, unlinked. No grammar headers are
used or needed.

Detection is an extension table (`EXTS` in `src/parse.c`, the single source of
truth `lang_of` and init both drive off): `.c`/`.h` → C (`.h` defaults to C;
it still mostly parses), and `.cc`/`.cpp`/`.cxx`/`.hh`/`.hpp`/`.hxx` → C++.
Both languages extract. A qualified C++ name (`Widget::draw`) records twice
at its one site — the tail and the full span, the full record on the tail's
column — so `def draw` and `def Widget::draw` both land in the same place.
A qualified name carrying a grammar `ERROR` (the cpp grammar misparses
out-of-line conversion operators) extracts nothing. Template parameter
lists are not walked; an explicit class specialization takes its template's
name. Namespaces are not indexed.

`libtree-sitter` cannot discover anything — there is no find-by-name call, and
the only runtime query is `ts_parser_set_language` rejecting a grammar whose
ABI is outside `[TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION,
TREE_SITTER_LANGUAGE_VERSION]`.

Loading goes through one generic platform primitive,
`os_symbol(os, a, lib, symbol)`: it appends the platform extension (`.so` in
`main_posix.c`; a macOS platform would say `.dylib` there and nowhere else),
`dlopen`s the bare soname (`libtree-sitter-<lang>.so`, found via the normal
search path — a literal `$LIBDIR` is never read, and dexter reads no
environment for library paths), `dlsym`s the symbol (`tree_sitter_<lang>`), and returns its
address as an `iptr` in an `OsSymbol`. Nothing is ever `dlclose`d: a one-shot
process exit reclaims it. The seam knows nothing about grammars or languages
and `struct Os` holds no cache.

`parse_init_langs` in `src/parse.c` drives the load: it scans the discovered
files through the extension table, and for each language present with a row
in `LANG_LIBS[lang]` (indexed by language: `{lib, symbol}`) it resolves the
grammar via `os_symbol`, ABI-validates it once with a throwaway parser, and
stores the `GrammarFn *` in the caller's zeroed `GrammarFn *langs[LANG_COUNT]`
table, returning which languages loaded and each failure. The table is
read-only after init, which is what `os_parallel` workers receive. A missing
or incompatible grammar skips its language loudly — one stderr line naming
the language and library, that language's files dropped from the index (the
sweep removes their segments, so no stale answers) — while other languages
proceed. Only when files were discovered and no needed language loaded is
it fatal (exit 1, before any file is stored): a missing optional grammar,
or one stray `.cpp`, must not kill indexing for languages that work. A
distro that does not package a grammar is answered by vendoring that
grammar's `parser.c`, not by changing code.

## Session (built)

A one-shot query pays, per invocation: process spawn, `git ls-files`,
grammar reload, a full stat pass over the tree, and whole-segment reads to
validate the cache. `dexter session [--path PATH] [ROOT]` removes that
per-query O(repo) filesystem work. It serves one already-initialized root
over stdin/stdout (no `init` inside; the one-shot CLI is unchanged and
shares the core, segment format, lock and on-disk index). `--path` and a
positional ROOT are mutually exclusive: with `--path` the root is
re-resolved from the file, exactly as a one-shot query resolves it:

```
def       <name>  <path>  <at>      at = LINE:COL or empty; fields TAB-separated
refs      <name>  <path>  <at>
callers   <name>  <path>
highlight                           refresh like a query, then reply with the highlight-cache path
refresh                           force a full stat refresh now
quit                              exit 0 (EOF also exits 0)
```

The first line out is a greeting, `.\thello\t1\t<enc-root>`, sent before the
initial refresh: protocol version 1, with the root as resolved, so a client
spawning by `--path` learns the canonical root and a mismatched plugin can
refuse the pairing instead of failing cryptically. Responses then stream
hit lines `<enc-path>\t<line>\t<col>`, then a terminator line `.\tok` (or
`.\terror`); a request that fails before any hit sends `!\t<static clause>`
first. The `highlight` reply is one `<enc-path>` line naming
`ROOT/.dexter/highlight`, then the terminator. Nothing but protocol bytes may reach fd 1 —
refresh logging uses a silent sink, diagnostics go to stderr. String
fields are percent-encoded (unreserved `[0-9A-Za-z-_.~]` pass through,
every other byte is `%HH` uppercase): the set is exactly what a Vim client's
`uri_encode()` produces (`pct_plain` in src/core.c), and it makes tabs and
newlines inside a path unrepresentable as framing. Fixed positional fields
(empty = absent, trailing empties omittable) are the v1 shape;
**key=value fields are a possible later change** if the field set grows.
Hit text is not sent (the client never needed it, and dropping it drops
the per-hit source-file read `query_seg` does for the CLI). Lines are
capped at 8192 bytes plus newline; an overlong line is drained to its
newline and answered with an error, never truncated into a plausible
request. SIGPIPE is ignored so a dead client surfaces as the sticky
`Out` error and a clean exit.

Freshness is lazy: watches are registered on the root and every
directory holding sources *before* the initial full refresh, the queue
is drained once right after (covering changes during startup), and then
once per request, before the query is answered — never across the
blocking stdin read, and the flock is held only around the refresh it
guards. Changed/created files re-index through the existing workers
with the `sync_current` gate skipped (the event already proved the
change; small queues run serially rather than spawning threads per
save), and a file's new stat reaches the retained table only when its
segment was actually written, so failures retry at the next event.
Rename cookies are deliberately not paired: `MOVED_FROM` deletes,
`MOVED_TO` adds, so a renamed directory rescans its subtree under its
new paths (paths are segment keys). A new directory gets a watch first,
then a scan — a subtree walk, or in a git repo one whole-repo
`git ls-files` diffed against the table so ignored files never sneak
in. A dead directory drops its watch and queues its files as deletions.

Arena lifetimes are the central refactor. The startup mapping is carved
once: `perm` (128 MiB when at least 512 MiB remains, else a quarter)
holds everything retained — the session struct, the sorted file table
and stats, the grammar table, the input buffer, the watch backend's
state — at roughly 2 MiB per 10k files; the `SegsStore` front-cache pool
(64 MiB under the same threshold, else an eighth) sits between `perm` and
`work`; `work` is the remainder and is rewound per request. The three
ranges are disjoint, and the refresh asserts `perm` against `work`, which
is what makes the streams safe: allocations through a copied arena
that shares a front with a live stream overwrite it (two such bugs were
caught by tests while building this: a snapshot arena allocated through
after its owner moved on, and a reader that memmoved under its own
returned slice). Full refreshes diff-reuse the perm table — survivors
keep their path copies and stats slots, only inserts allocate — so
identical requests leave the perm front exactly where the first request
put it (the fake-platform test asserts this). Accepted leaks, all
bounded by churn rather than queries: deleted files and directories
leave their perm bytes behind, and a grown table array abandons its old
backing.

Failure policy is degrade, don't fail. Watch overflow, an exhausted
kernel watch limit, a failed drain, or no backend at all fall back to
the existing full stat refresh for that request (or the whole session),
with one stderr warning; the `refresh` verb is the manual escape hatch.
Per-request errors (bad fields, a failed refresh) reply and the loop
continues. `os_oom()` still exits the process — the client restarts the
session, and temp-file-plus-rename segment writes keep the disk index
consistent. Known limits: a directory that existed but held no sources and was no
ancestor of one at startup is unwatched until a full refresh discovers
files in it; a file created in such a directory during startup, after
discovery, likewise waits for the next full refresh (the initial
refresh reuses the watch-registration snapshot);
edits arriving over filesystems without local events (a remote NFS
mount) can be missed until `refresh` or an overflow; segment front matter is
cached in the session pool across queries (records are read whole-file
when a cached front contains the name; a cached front is not revalidated
between queries, so a segment that fails `segment_head` is never cached
and damage under an already-cached front surfaces on a records reload,
which evicts the front so later probes re-read) and `highlight` is
regenerated whole after any change, an O(all segments) cost accepted for
v1. The Vim client in `editors/vim/` drives the session (see
[vim-plugin.md](vim-plugin.md)).

## Open questions

- **`assign`:** the `PA_ASSIGN` mask bit exists; the command's output shape
  does not.
- **C++ specifics:** `--at` narrowing to a class scope for methods (method
  bodies are scoped to the method name today) and parsing `.h` files as C++
  when they contain C++ rather than always as C.

