# dexter index: what it stores and how

How the index is built, kept fresh and read — the load to carry when working
on `parse.c`, `segment.c`, `sync.c` or `query.c`. The on-disk layout and wire
format below are the contract; where `segment.c` and this file disagree,
`segment.c` wins and this file is wrong.

## Records and extraction

The record is the segment's `Rec`: a name offset, a scope offset (-1 = none),
line, column, a `kind` byte (the `PK_*` values in `src/dexter.h`: name, func,
type, var, field, enum, macro, param — labels are not extracted) and an
`attr` byte (`PA_*` there too: def/decl for symbols, call/use/assign for
references; plain uses are references, not symbols).

`scope` is the enclosing function name for params, locals, calls, uses and
assigns; the tag/typedef name for struct members (an anonymous
`typedef struct {...} T;` scopes its members to `T`); empty at file scope.
Enum constants are ordinary identifiers, not scoped to their enum. For a
reference, `(path, scope)` identifies the enclosing function definition in
that file — `--at` resolution leans on that.

Extraction rules confirmed on real C:

- A function declarator without a body (prototype, including `static`) is
  `PA_DECL`; only a `function_definition` is `PA_DEF`.
- `extern` variables are `PA_DECL`; other declarations are `PA_DEF`
  (tentative at file scope, real for locals).
- Multiple declarators in one declaration and function-pointer typedefs are
  handled.
- An assignment record names the immediate object or field stored into:
  `x = ..`, `x += ..` and `x++` assign `x`; `s.x = ..` assigns field `x`
  (`s` is a use); a dereference or subscript write (`*p = ..`, `p[0] = ..`)
  is a use of its base, never an assignment to it. A parenthesized left
  side is not unwrapped (`(x) = ..` stays a use), and neither is an
  initializer (`int x = 5;` is a definition, not an assignment).
- `parse_error` is advisory, not fatal.

Known limits, accepted:

- Namespaces are merged by name: tags, typedefs, members and ordinary
  identifiers share one namespace, so `typedef struct Point {...} Point;`
  yields two `type` defs named `Point`. The `kind` byte can gain values
  later without a layout change.
- Member resolution is name-based: `p->x` has no struct inference
  (cscope-like), so field go-to-def can be ambiguous across structs.
- Indirect calls through a function-pointer variable are recorded as calls
  to that variable's name.
- The preprocessor is not evaluated; both branches of a conditional may
  contribute defs/refs.
- Block scope is function-level; shadowing within a function is not
  distinguished.

C++: a qualified name (`Widget::draw`) records twice at its one site — the
tail and the full span, the full record on the tail's column — so `def draw`
and `def Widget::draw` land in the same place. A qualified name carrying a
grammar `ERROR` (the cpp grammar misparses out-of-line conversion operators)
extracts nothing. Template parameter lists are not walked; an explicit
specialization takes its template's name. Namespaces are not indexed.

## On-disk layout

`ROOT/.dexter/`:

- `format` — the segment format (`SEG_FORMAT`) in hex; a mismatch with the
  binary wipes `seg/` and rebuilds.
- `lock` — the `flock` target serialising updates.
- `seg/<hash64(root-relative path)>.seg` — one segment per source file, the
  hash as 16 uppercase hex digits. Readers take only regular files with that
  canonical name; the sweep still removes any other regular `*.seg`.
- `highlight` — the Vim keyword list; its contract is in
  [vim-plugin.md](vim-plugin.md#highlight-cache-vim-highlight).

`.dexter` itself is the repository marker, and its parent is the root. It may
be a symlink — a dangling one is an error, not something `init` creates.
Ownership is not recorded; two repositories sharing one symlinked target get
no protection or namespacing.

A query finds the root by walking up from `--path` (or the cwd) to the
nearest `.dexter`, and fails with a hint to run `dexter init` when there is
none; there is no `.git`/`.hg`/`.svn` search and no fallback to the starting
directory. `dexter init [ROOT]` names the root (default cwd, used literally
after lexical canonicalization), creates `.dexter/seg`, and indexes before it
returns. Files indexed: `git ls-files -co --exclude-standard -- '*.c' '*.h'
'*.cc' '*.cpp' '*.cxx' '*.hh' '*.hpp' '*.hxx'`, falling back to walking those
extensions and skipping dot-prefixed names when `git` is unavailable or
fails. Discovered non-regular files (symlinks — including broken ones —
FIFOs, etc.) are skipped in both discovery paths and counted in `skipped=`
where discovery lists them (walk mode never lists a link, so it is not
counted); genuine stat/read errors fail a full refresh. `.dexter` is local
data — the user's global VCS ignore rule is the answer; dexter never edits
an ignore file.

## The segment

An 80-byte header — magic `DXTRSEGC` (8-byte field), format version
(i32, `SEG_FORMAT=0`), codec (i32, 0 = none), then i64 lengths/counts
(path length, name count,
record count, name-blob size, source size, source mtime ns, u64 source
content hash and path hash) — then the root-relative path, the name blob
(NUL-terminated names), one i32 offset per name, and fixed 16-byte records
`{i32 name offset, i32 scope offset (-1 = none), i32 line, u16 col, u8 kind,
u8 attr}`, written sorted by `(name offset, line, col, kind, attr)`. That
order is a load-bearing invariant: `segment_data_ok` validates it and the
read path binary-searches it. The header keeps the path so a hash collision
can be detected —
the refresh compares the recorded path and path hash against the file's. The
wire layout's source of truth is `src/segment.c`, not this file.

Per-name offsets are i32, bounding one file's name blob at 2 GiB; a file
that breaks that is reported and skipped, and the refresh then fails.
Segments are read whole with `os_read_file`, never `mmap`'d
([adr/0001](adr/0001-no-mmap-for-file-contents.md)); partial reads
(`os_open`/`os_pread`) stay deferred. A query needs no line text from the
index: a hit's text is read from the source file at query time, so no source
text is duplicated.

`codec` is reserved for zstd (the measured ratio/speed winner; lz4's ratio
was not worth the plumbing, xz is cold-storage only). If it is used, the
name table stays uncompressed (every query binary-searches it) and the
payload is block-framed so a one-hit query decodes one block.

Writes are temp file + `rename`: a racing reader sees the old or the new
segment. Each segment records its source's size, mtime (ns) and content
hash. The hash is free at index time (parsing reads the bytes anyway); the
default freshness gate is size+mtime, and hash-based checking is a possible
later option that needs no reindex. Unsaved buffer content is never indexed.

There is no global manifest — file→segment is `hash64(path)`; the sweep
finds orphans by comparing the `seg/` listing against expected filenames
computed from the live file list, without reading any segment. Known
scaling limit: query cost grows with the number of source files.

## Refresh (the only writer)

`dexter init` is the one explicit setup step; every query then runs the same
update before reading (`def`, `refs`, `assign`, `callers` and
`vim-highlight` share the path). An update takes the index `lock` with a
blocking exclusive `flock`, derives the file list (full discovery each
invocation), stats each file,
reparses only files whose size/mtime differ from their segment header (or
that have none), writes only those segments, sweeps segments whose source is
gone, recreates a missing `highlight`, and resets data left by another
format. A second updater blocks in the kernel and, once the lock frees, runs
its own freshness pass before answering — no busy exit, no stale answer. A
valid current-format index makes `init` report `already initialized` without
a source refresh; anything incomplete or damaged is repaired by the same
update (the index is disposable cache data). A full rebuild is `rm -rf
ROOT/.dexter`.

Routine refreshes are silent; only `init` reports counts. A failed update
exits nonzero before any answer is printed.

## Reading

Every query walks up from `--path` (the file it is about; the walk starts at
its parent, or at cwd with no `--path`) to the nearest `.dexter`, refreshes,
then reads. A missing marker or a failed refresh exits nonzero with a
diagnostic and no partial results; the diagnostic points at `dexter init`.

A query reads each segment whole with `os_read_file` (not pread): segments
are small and a whole-file read is the shortest complete change. It
binary-searches the name table for the name, binary-searches the records to
the first record of that name's contiguous run, and emits that run. Hits
print `<absolute path>:<line>:<col>:
<text>` with text from the source file (empty when the source is gone or
shorter than the record's line). Paths are absolute. Hits come out in
listing and record order, unsorted; an empty result exits 0. A segment that
fails `segment_head` is what the refresh repairs, so the read path has no
stale-segment advisory.

`def`, `assign` and `callers` are the same read path with an `attr` mask:
`def` keeps `PA_DEF` only, with no fallback to `PA_DECL` prototypes (ctags
and cscope's "global definition" search do the same); `callers` keeps
`PA_CALL` only; `assign` keeps `PA_ASSIGN` only; `refs` keeps everything.
The segment is user-writable, so the byte is bounded before it shifts.
All four accept `--path`: the walk starts at PATH when a directory, at
PATH's parent otherwise, and at cwd with no `--path`.

`def`, `refs` and `assign` accept `--at LINE:COL` (1-based; the caller
passes its cursor when the name came from one). The query first finds the
record for
NAME at that location in the `--path` file's segment; if none has that name
there, `--at` is discarded and the answer is the name-wide one. Otherwise
the definition scope is strict precedence, not union: a definition in the
cursor record's scope in the same segment wins — a same-named function in
another file cannot match — then a file-scope definition, else name-wide. A
field use (`p.x`) never resolves this way: the parser cannot know its
struct, so a same-named local must not claim it. `def` then reports only
definitions in that scope; `refs` and `assign` restrict to that scope only
when the scope is non-empty and its definition is a local variable or
parameter — a global's uses live in many scopes and stay listed, and an
assign record carries the enclosing function, never the empty file scope,
so strict scoping would answer nothing for a global's writes. `callers`
takes no
`--at` and stays name-wide, with no annotation of the calling function (the
scope is on the record; the output stays name-wide).

For `def`, when `--path` names a file under the root, hits are ordered by
their longest common directory-prefix with the buffer file (leading path
components, a filename counting only on an identical path), stable within a
tier, so same-tree definitions come first and a same-named test double stays
listed after them; the hit set is unchanged. Without `--path` the listing
order stands. `refs`, `callers` and `assign` order is unaffected, and
`--at` scope
resolution is unchanged.
