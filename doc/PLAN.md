# Plan (ground facts / parsing + extraction schema)

## Goal (from IDEA)

Replace cscope + quickr_cscope + `.semHighlight.vim` for C navigation/highlight in Vim.
Required operations (must keep): go-to-definition (`Ctrl+]`), all occurrences of a symbol (quickfix), callers of a function (quickfix). Current script also emits `cDefine`/`cType` highlight keywords from `cscope.out`.

Constraints: C11 + NRK style, fast fresh indexing (multi-core), fast Vim startup (lazy), small/simple Vim(9)script glue.

## Verified ground facts

- Repo is only `IDEA.md` (`e7e348c init`). Env: Vim 9.2 present; no cscope/ctags/quicktags/nvim installed.
- **tree-sitter (lib + tree-sitter-c built locally, probes run):**
  - Allocator: `ts_set_allocator(malloc,calloc,realloc,free)` = 4 fn ptrs, **no context pointer**, global mutable state (`ts_current_*`). Doc: set before any other API call; replace only when no live objects or allocators share state. Not NRK-arena/context friendly (and no safe per-parse arena shim because core uses realloc/free semantics).
  - Lifetimes: explicit create/delete (`TSParser`/`TSTree`/query/cursor). `TSNode` is a 32B handle into tree (no alloc, valid only while tree lives). Not arena-owned.
  - C parsing works (small sample parsed cleanly; defs/calls walkable). `parser.c` for C is generated (118k LOC) + ~19k LOC runtime. Parse speed (this box, release): ~5.9ms/25KB, ~11.8ms/52KB, but 641ms for the 3.8MB generated `parser.c` (pathological large file). C++-style sources parse with errors under C grammar (expected).
  - Fit: gives syntax trees, but **no symbol index / xref DB**; index/query/storage still our problem. Vim 9 has no native tree-sitter runtime, so integration is an external CLI anyway.
- **quicktags (read/built attempt):** public-domain ~16k LOC ctags-compatible C/C++/Fortran tagger; NRK-adjacent arena style but C++ subset. Emits **definitions/tags only** — no reference tags, no callers, no xref (spec `EX-6`; no xref/json output). Forking solves defs/highlight, not callers/occurrences.
- **cscope model:** covers defs + calls/callers + symbol occurrences (+ assignments) in one DB — maps directly to the 3 required bindings; ctags/quicktags do not.
- **Vim (9.2, Alpine, +job +channel +vim9script), probed for the glue:** no `jobwait()`, so `job_start()` is asynchronous only. `systemlist()` takes no `cwd` argument, merges a child's stderr into stdout, runs a **List** argument as argv with no shell, reports the status in `v:shell_error`, and hands back `''` rather than `[]` when the command prints nothing. A `tagfunc` entry's `cmd` may be any Ex command — `call cursor(l, c)` lands exactly on that line and column — returning `v:null` falls back to the standard `'tags'` lookup, and window-local `:lcd` with a restore in `finally` is safe inside one. `job_start()` accepts `{'cwd': dir}`.

Implication: the real choice is a cscope-like C indexer (defs+refs+callers, C-only, NRK-native) vs a tree-sitter-backed indexer (better parse fidelity, but non-NRK allocator/global lifetime + big generated grammar/runtime, and we still build index/query). tree-sitter is viable only if confined behind a boundary and treated as an internal impl detail.

## Parsing boundary (decided/prototyped)

A wrapper **can** hide tree-sitter lifetime/ergonomics; it **cannot** make it arena/ctx-allocator friendly. Acceptable compromise (confirmed): let the parser use libc malloc/free internally; application code never sees TS* types; copy only needed facts into arena-owned structs, then destroy parser objects.

Prototype (compiled & ran): one TS-free function, no thread-locals, `Os*` threaded (unused for now), no `ts_` names in app code:

```c
bool parse_source(Os *os, Arena *a, Lang lang, Str path, Str src, ParseResult *out);
/* out = arena-owned symbol/reference records; no dangling pointers */
```

Shipped in `src/parse.c`: `static Parsed parse_source(GrammarFn *langs[], Arena *a,
Str rel, Str src)`. `parse_init_langs` (see Build & language loading) fills the
caller-owned `langs` table once, after discovery; `parse_source` picks the slot
for the path's language and returns the arena-owned name table and records
directly, so there is no `Lang` argument and no out-parameter.

Behavior: create parser + set language -> full parse of buffer -> walk nodes -> copy name bytes/kinds/lines into arena-owned records -> delete tree/parser -> return. Only static node-type/field strings cross the boundary. `GrammarFn *` (the function type is named, the pointer is written explicitly) selects the grammar; more langs = a `LANG_LIBS[lang]` row plus extraction, same API. A per-file parser create/destroy is fine for now (one-shot full parse); reuse is an optimization, not an API concern.

Demo (small C sample): `parse_error=0 syms=5 refs=3` (add/mul/main/x/y + calls add/mul/printf).

Known prototype shortcuts (throwaway): naive collection layout (replace later); rough C extraction (globals/locals/params/macros/typedef edge cases incomplete); no def/ref resolution; no caller index; reads whole file into memory; demo `main` uses libc.

## Extraction schema (validated on real C)

Candidate record shape kept as arena-owned POD facts (containers/layout still open). Throwaway prototype captured on branch `prototype/extraction-schema` (out of main, as primary source; needs a locally built tree-sitter + tree-sitter-c to compile).
```c
Sym { name, path, scope, line, col, kind, role }
Ref { name, path, scope, line, col, kind }
```

- `kind` (Sym): func, type, var, field, enum, macro, param (labels not yet).
- `role` (Sym): def, decl. Plain uses are Refs, not Syms.
- `kind` (Ref): call, use, assign.
- `scope`: enclosing function name for params/locals/calls/uses/assigns; struct/union/typedef name for members; empty for file-scope globals, tags, typedefs, macros. For a Ref it is the function containing the reference; `(path, scope)` identifies the enclosing function definition within a file.

Why these fields answer the 3 ops:
- **go-to-def:** choose `Sym` with `role=def` by name, disambiguate locals/params/members by `(path, scope)`.
- **all occurrences:** union of Syms (def+decl) and Refs with the same name (cscope is name-based; kind/scope can filter later).
- **callers:** Refs with `kind=call` grouped by `(path, scope)`; resolve `scope` to the enclosing function def.

Validated by querying a ~290KB real C file (0.16s with naive extraction):
- `clamp`, `imin`: single def + all call sites + distinct caller functions.
- `control`: prototype `decl` at 3531 vs definition `def` at 3808, plus calls and callers.
- macros `countof`, `S`: def + call sites + callers (macro invocations parse as `call_expression`).
- enum constant `ST_GROUND`: def + uses.
- fields `attr` disambiguated as `Cell.attr` vs `Pen.attr`, `wrapnext` as `Cursor.wrapnext` vs `Anchor.wrapnext` once anonymous `typedef struct {...} T;` fields are scoped to `T`.

Extraction rules confirmed while validating:
- A function declarator without a body (prototype, incl. `static`) is `role=decl`; only `function_definition` is `role=def`.
- Anonymous `typedef struct {...} T;` members get `scope=T`; named tags scope to the tag.
- Enum constants are ordinary identifiers: do **not** scope them to an enum/typedef.
- `extern` variables are `decl`; other declarations are `def` (tentative at file scope, real for locals).
- Multiple declarators in one declaration and function-pointer typedefs are handled.
- `parse_error` is advisory, not fatal: real files reported errors from `MISSING`/preprocessor quirks and still extracted usefully.

Schema/extraction open issues (decide next):
- **C namespaces:** tags vs typedef names vs members vs ordinary identifiers are merged by name. `typedef struct Point {...} Point;` yields two `type` defs named `Point` (tag + typedef). May need a namespace/tag distinction on Sym/Ref and to note `struct/union/enum` keyword context on type uses.
- **Member resolution:** `p->x`, `q.y`, `s->fn()` are name-based; no struct type inference, so field go-to-def can be ambiguous across structs (cscope-like). Optionally capture the qualifier for heuristics.
- **Indirect calls:** `cb(...)` via a function-pointer variable is recorded as a call to `cb`; DB must resolve whether the callee name is a func/var/macro.
- **Preprocessor:** conditionals are not evaluated; both branches may contribute defs/refs and system-header macros can yield `MISSING`/`ERROR`. Decide whether to filter branches or accept name-based union.
- **Labels:** `goto`/label symbols not extracted yet.
- **Block scope:** `scope` is function-level, so shadowing within a function is not distinguished.
- Schema is per-file; cross-file identity/merge is DB work (not a parse-schema concern).

## Memory (measured; ~290KB dense C file, 18.7k records)

- Peak RSS was ~17.4MB parsing alone vs ~20.6MB with extraction: the tree-sitter
tree dominates and is freed before `parse_source` returns. Its cost tracks node
count, not file bytes (a same-size file peaked at ~7.3MB where this one hit ~17MB).
- After the call the extraction arena held 3.7MB, roughly: ~1.3MB of actual
records (Sym 72B, Ref 64B), ~1.5MB thrown away by the prototype's naive
grow-by-doubling (abandoned blocks), ~0.3MB the name-dedup mark set, and only
~78KB of name text (18,671 occurrences, but just 954 unique names ≈ 7.4KB).
- So names are not the per-file problem: interning saves ~71KB here. It pays off
in a persistent multi-file index (shared name table + name ids), while per-record
size pays off now: file id / scope id instead of `Str`, `u8` kind/role, `u32`
line/col, and pre-sizing instead of doubling (≈4x smaller records).

## Caching & storage (decided)

Index = a directory of per-file segments, queried by a one-shot CLI. No sqlite, no
global index, no global merge, and no cscope database-format or protocol
compatibility (only the end result matters). A long-lived daemon is a later option;
the store is chosen so the same files serve both.

### Layout

`ROOT/.dexter/`:

- `format` — the segment format (`SEG_FORMAT`) in hex; a mismatch with the binary
  wipes `seg/` and rebuilds.
- `lock` — `flock` target that serialises updates.
- `seg/<hash64(root-relative path)>.seg` — one segment per source file.
- `highlight.vim` — the Vim keyword list (see below).

There is no `root` file: `.dexter` itself is the repository marker and its parent
is the root. The name may be a real directory or a symlink to one, and the index
below it is used through ordinary path resolution; a dangling symlink is an error
rather than something init creates. Ownership is deliberately not recorded, so two
repositories sharing one symlink target get no protection or namespacing.

A query finds the root by walking up from `--path` (or the cwd) to the nearest
directory holding `.dexter` and fails with a hint to run `dexter init` when there
is none; there is no `.git`/`.hg`/`.svn` search and no fallback to the starting
directory. `dexter init [ROOT]` names the root explicitly (default cwd, used
literally after lexical canonicalization), creates `.dexter/seg` and indexes
before it returns. Files indexed = `git ls-files -co --exclude-standard '*.c'
'*.h'` (prospero: 13 files/0.1MB, shiba: 30, where those trees hold 94 and 1086
`.c/.h` on disk). Non-VCS dirs: walk `*.c/*.h` skipping hidden dirs.

`.dexter` is local data, so it wants a user/global VCS ignore rule; dexter never
edits an ignore file itself.

### Segment format

Header {magic, format version, codec (0 = none), root-relative path, size, mtime in
ns, content hash, record count, unique-name count, name-blob size, offsets of name
table and records}, then a sorted name table (NUL-terminated names blob + one i32
offset per name), then fixed 16-byte records {i32 name offset, i32 scope offset
(-1 = none), u32 line, u16 col, u8 kind, u8 attr} (`SEG_FORMAT=3`; the scope is
the enclosing function name for params/locals/calls/uses/assigns, the
tag/typedef name for struct members — an anonymous struct/union body keeps the
enclosing scope — empty at file scope). The header's lengths are i64; the
per-name offsets are i32,
which bounds one file's name blob at 2 GiB (sqlite3.c's whole amalgamation needs
232 KB), and a file that ever breaks that is reported and skipped, not fatal.
`attr` is the symbol role (def/decl) for symbols and the ref kind (call/use/assign)
for references. Paths are stored root-relative and made absolute at query time;
the file-name hash is over the same path, and the header keeps the path so a
collision can be detected.

Segment bytes are the budget: measured 6.0MB for 11.5MB of source and 439k records,
median segment 2KB, largest 1.83MB — about half the source size. A query needs no
line text: the line text for quickfix/tag lists is read from the source file at query
time (as cscope does), so no source text is duplicated in the index.

Segments are read with `pread`, never `mmap`. A query reads each segment's header
plus name table in one small read (median segment 2KB) and `pread`s only the
matching record ranges (not yet: the queries read whole segments, see "Query
(`def`, `refs`, `callers`)"). Writes are temp file + `rename`, so a reader racing
an update sees the old or the new segment; every query takes the `lock` and runs
its own freshness pass before reading. Known scaling limit of having no global
index: query cost grows with the number of source files (name tables total ~0.5MB
for the 93 files here; ~5MB and a few ms for 1000 files).

`codec` is reserved for zstd (measured: zstd -3 = 3.15x, 1.9MB total, 0.11s to
compress the whole tree, 3.0ms to decode the largest segment; lz4's 1.79x is not
worth the plumbing; xz -9's 5.46x costs 1.7s and is cold-storage only). If it is
used, the name table stays uncompressed (every query binary-searches it) and the
payload is block-framed so a one-hit query decodes one block.

### Invalidation

Each segment records its source file's size, mtime (ns) and content hash. The hash is
free at index time because parsing reads the bytes anyway. The default gate is
size+mtime; hash-based checking is a later config option that needs no reindex.
Unsaved buffer content is never indexed — only files on disk.

### Init and refresh (the only writer)

`dexter init` is the one explicit setup step; every query then runs the same
update before it reads anything (`def`, `refs`, `callers` and `vim-highlight`
share that path). An update takes the index `lock` with a blocking exclusive
`flock`, derives the file list (full discovery on every invocation), stats each
file, reparses only files whose size/mtime differ from their segment header (or
that have none), writes only those segments, sweeps segments whose source file is
gone, recreates a missing `highlight.vim` and resets data left by another format.
A second updater blocks in the kernel and, once the lock is free, runs its own
freshness pass before answering: there is no busy exit and no stale answer. A
valid current-format index makes `init` report `already initialized` without a
source refresh; anything incomplete or damaged is repaired by that same update,
since the index is disposable cache data. There is no global manifest —
file→segment is `hash64(path)` and orphans are found by `readdir`, so there is
nothing to keep consistent and nothing to merge. A full rebuild is `rm -rf` of
`ROOT/.dexter`.

Routine refreshes are silent: only `init` reports what it indexed. A failed
update exits nonzero before any answer is printed.

### Query (`def`, `refs`, `callers`)

Every query first walks up from `--path` (the buffer's file in Vim) or the cwd to
the nearest `.dexter`, refreshes that index (see above) and only then reads. A
missing marker or a failed refresh exits nonzero with a diagnostic and no old or
partial results, and the diagnostic points at `dexter init`.

`dexter refs NAME` then walks `seg/` in `os_listing` order and reads each whole
segment with `os_read_file`, deliberately not the `pread` model above: the
median segment is 2 KB and the whole tree is ~6 MB, so a whole-file read is the
shortest complete change and `os_open`/`os_pread` stay deferred. It
binary-searches the segment's name table for NAME, then linearly scans that
segment's records for the name's blob offset and prints
`<absolute path>:<line>:<col>: <text>`, taking the text from the source file
(empty when the source is gone or shorter than the record's line). Paths are
absolute so a quickfix jump does not depend on the cwd. Hits come out in listing
and record order, unsorted, and an empty result exits 0. A segment that fails
`segment_head` is what the refresh repairs, so the read path has no stale-segment
advisory any more.

`def` and `callers` are the same read path over a mask on the record's `attr`
byte: `def` keeps `PA_DEF` only, with no fallback to `PA_DECL` prototypes
(ctags and cscope's "global definition" search do the same), `callers` keeps
`PA_CALL` only, and `refs` keeps everything. The segment is user-writable, so
the byte is bounded before it shifts. All three accept `--path PATH`: the
walk-up starts at PATH when it is a directory and at PATH's parent otherwise,
and at the process cwd when there is no `--path`. `--root` is gone. `assign`
is the fourth op and is not there yet; the record already carries `PA_ASSIGN`.

`def` and `refs` also accept `--at LINE:COL` (1-based; the Vim glue passes the
cursor when the name came from it). The query first finds the record for NAME
at that location in the `--path` file's segment; if none has that name there,
`--at` is discarded and the answer is the name-wide one above (likewise with
no `--path`, which names no buffer file). Otherwise the definition scope is
strict precedence, not union: a definition in the cursor record's scope in the
same segment wins — so a same-named function in another file cannot match —
then a file-scope definition, else name-wide. A field use (`p.x`) never
resolves this way: the parser cannot know its struct, so a same-named local
must not claim it. `def` then reports only
definitions in that scope; `refs` restricts to that scope only when the scope
is non-empty and its definition is a local variable or parameter — a global's
uses live in many scopes and stay listed. `callers` takes no `--at` and stays
name-wide, with no annotation of the calling function in its output.

For `def`, when `--path` names a file under the root, hits are ordered by
their longest common directory-prefix with the buffer file (leading path
components, a filename counting only on an identical path), stable within a
tier, so same-tree definitions come first and a same-named test double
stays listed only after them; the hit set is unchanged. Without `--path`
the listing order is as today. `refs` and `callers` order is unaffected,
and `--at` scope resolution is unchanged.

### Vim highlight (`vim-highlight`)

`dexter vim-highlight [--path PATH]` takes no NAME, refreshes the index like the
other queries and prints the absolute path `ROOT/.dexter/highlight.vim`, next to
the segments. The update is the only writer and rewrites it atomically (temp +
rename) when a segment was indexed or removed, the format was reset, or the file
is missing; an unchanged refresh leaves its mtime alone, so Vim sees no change.
An absent marker or a failed refresh exits 1 with a diagnostic like the other
queries, before the path is printed. Another project's query never touches it,
and `rm -rf` of `.dexter` removes it too.

The file holds `syn keyword` lines for definitions only (`attr == PA_DEF`):
`PK_MACRO` -> `dexterDefine`, `PK_TYPE` -> `dexterType` (typedefs and
struct/union/enum tags) and `PK_ENUM` -> `dexterConstant`; the glue links those
to `cDefine`, `cType` and `Constant` and clears them before each source, so a
renamed name stops matching. Names are sorted, deduplicated and chunked at
512 per line; an empty group is omitted, and no names at all makes a zero-byte
file. The Vim glue sources it on `BufEnter` for C/C++ buffers only when
`getftime()` differs from `b:dexter_hl_mtime`; a miss is silent, since the fix is
running `dexter init` in the project, not indexing from Vim. There is no
validation: the plugin `:source`s a user-owned cache, so a tampered file can run
Vimscript (`:sandbox source` cannot be used: Vim rejects `:syntax` with E48 in a
sandbox). A ~22k-name, 434 KB list sources in ~13 ms; this repo yields roughly
1.3k `cDefine` and 0.3k `cType` names.

### Rejected, with measurements

- **SQLite** (flat schema, index on name): 0.79s to build, 42MB (≈15MB normalised),
  1ms rare-name query, 23ms for a 22k-hit name. Rejected for the dependency, the
  size, and a schema to own and version, for queries that are three name lookups.
- **Single snapshot file** (sorted name index + postings): ~12MB, ~2ms queries, but
  every save re-derives the whole file (~0.3s merge + 12MB rewrite). That is
  cscope's model and the source of its manual-feeling `cscope -b` rebuild.
- **Global name interning**: 22,093 project-wide unique names vs 33,621 per-segment
  entries; the duplicated name bytes are a few hundred KB, not worth a global
  structure.

### Deferred

zstd compression. Hash-based staleness checking. A parked thread pool, if job rate ever
demands one (see above). Vim-side, the daemon is what is left; the
`tagfunc`/quickfix glue, the buffer-relative discovery and the highlight list
landed in `etc/vim/`.

- **Namespace on the record:** the scope field landed with `SEG_FORMAT=3`
  (see Segment format and Query), but the record still carries no
  tag/namespace distinction — a tag and a typedef of the same name stay merged,
  and the `kind` byte can gain values later without a layout change.
- **Grammar loading:** landed — grammars are `dlopen`'d at runtime through
  the `os_symbol` seam and ABI-validated once in `parse_init_langs` (see
  Build & language loading); only core `libtree-sitter` is linked.

## Threading (decided)

Seam, from quicktags (its `src/ctags.cpp`; skeeto-style itself says nothing
about threads):

```c
static i32  os_ncpu(Os *);   // logical processors, at least 1
// Run fn(ws+i) for i in [0, n): ws+0 on the caller, the rest on new
// threads, or on the caller if one cannot start. Returns when all end.
static void os_parallel(Os *, Worker *ws, i32 n, void (*fn)(Worker *));
```

`Worker` holds that thread's own scratch arena (reset per file), its counters
and its log. `n = min(os_ncpu(os), nfiles)`, and nothing is spawned when there
is nothing to do.

The file list is complete before the first thread starts (one serial stat pass,
sorted by size descending), so the queue is an atomic counter, not a structure:
each worker draws `i = __atomic_fetch_add(&j->next, 1, ...)` and exits when
`i >= nfiles`. More files than threads needs nothing extra, and no worker ever
waits, so no futex, mutex, condvar or backoff appears in the design.
Size-descending order keeps one large file from starting last and finishing
alone.

Nothing is shared but the counter: whoever draws a file writes that file's
segment (temp + rename), and per-worker counters and logs are summed after the
join, so output does not depend on scheduling. Each worker keeps its own
`TSParser` and tree, and `ts_set_allocator` is never called, so tree-sitter
stays on thread-safe libc `malloc`.

Job state lives in a struct passed in (no statics) and failures are results
rather than `exit()`, so the same code serves a later daemon; a parked pool
would be a separate seam. Tests run the workers one after another, without
threads.

Rejected: pathdup's futex hand-off, slave free-list and blocking master, which
fit a dynamic producer feeding shared results; our list is known up front and
each file owns its own output.

## Build & language loading (decided)

System libraries, nothing vendored: link only core `libtree-sitter` (plus
`-ldl`); the grammars are loaded at runtime, unlinked. No grammar headers are
used or needed.

Detection is an extension table (`EXTS` in `src/parse.c`, the single source of
truth `lang_of` and init both drive off): `.c`/`.h` → C, the C++ extensions →
C++, anything else skipped. `.h` defaults to C; it still mostly parses.

`libtree-sitter` cannot discover anything — there is no find-by-name call, and
the only runtime query is `ts_parser_set_language` rejecting a grammar whose
ABI is outside `[TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION,
TREE_SITTER_LANGUAGE_VERSION]`.

Loading goes through one generic platform primitive,
`os_symbol(os, a, lib, symbol)`: it appends the platform extension (`.so` in
`main_posix.c`; a macOS platform would say `.dylib` there and nowhere else),
`dlopen`s the bare soname (`libtree-sitter-<lang>.so`, found via the normal
search path — a literal `$LIBDIR` is never read, and dexter still reads no
environment), `dlsym`s the symbol (`tree_sitter_<lang>`), and returns its
address as an `iptr` in an `OsSymbol`. Nothing is ever `dlclose`d: a one-shot
process exit reclaims it. The seam knows nothing about grammars or languages
and `struct Os` holds no cache.

`parse_init_langs` in `src/parse.c` drives the load: it scans the discovered
files through the extension table, and for each language present with a row
in `LANG_LIBS[lang]` (indexed by language: `{lib, symbol}`, filled only once
extraction for that language exists — today only C) it resolves the grammar
via `os_symbol`, ABI-validates it once with a throwaway parser, and stores
the `GrammarFn *` in the caller's zeroed `GrammarFn *langs[LANG_COUNT]`
table. The table is read-only after init, which is what `os_parallel`
workers will receive. A missing or incompatible grammar is a loud fatal
(`dexter: cannot load grammar: …`, exit 1) from `sync_refresh` before any
file is stored, never a silently empty index. C++ stays
selected-but-unextracted: enabling it later is writing its extraction and
filling its `LANG_LIBS` row, nothing in the loader changes. A distro that
does not package a grammar is answered by vendoring that grammar's
`parser.c`, not by changing code.

## Not investigated (next decisions)

- **Query model:** the three answers are one read path over the record's `attr` mask (see "Query (`def`, `refs`, `callers`)"); `assign` is one more mask bit; naming the calling function in `callers` output was declined (the scope is on the record, the output stays name-wide) and member/namespace resolution still needs namespace/type information; exact output shape for quickfix.
- **C++ specifics:** the extraction schema was validated on C; qualified names, classes
  and templates will test the query side.
