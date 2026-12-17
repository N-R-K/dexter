# dexter architecture

`dexter init [ROOT]` discovers the C/C++ sources under ROOT (default cwd),
parses each with tree-sitter, and writes one index segment per file beneath
`ROOT/.dexter`. `dexter def`, `refs` and `callers` find the nearest `.dexter`
above `--path` (default cwd), refresh that index, and print the records whose
attribute the command selects: definitions, every occurrence, or call sites.
`dexter vim-highlight [--path PATH]` prints the path of the cached highlight
file. `dexter session [--path PATH] [ROOT]` is the long-lived form of the
three queries (plus `highlight`, which answers with the highlight-cache
path): it greets with its protocol version and the resolved root, then
serves one already-initialized root over stdin/stdout and refreshes only
what its directory watches report changed, instead of paying a full stat
pass per query (the protocol and the lifetime rules are in
[session.md](session.md)). The Vim glue that consumes these commands lives
in `editors/vim/` and is documented in [vim-plugin.md](vim-plugin.md)
(internals; the user surface is in `editors/vim/doc/dexter.txt`); it is
disclosed there so a core change need not load it. The index those commands
drive — records, storage, refresh, query semantics — is in
[segments.md](segments.md).

## Unity build

One translation unit per binary, every internal symbol `static`.
`src/dexter.h` holds shared types/constants and the prototypes for
everything not defined in `core.c`, grouped by defining file (core.c's
building blocks need no declaration there: core.c is first in the chain,
so its definitions precede every use; subsystem-local symbols get no
declaration anywhere: define-before-use in their own file); it is
included exactly once by `src/dexter.c` after the prelude, so it carries no
include guard — the include-once invariant is stated in its top comment, and
a second inclusion would fail loudly with redefinitions. It names no
tree-sitter types: `Grammar` is opaque there, and only `parse.c` casts it to
the real language type at its two `ts_parser_set_language` sites. One
internal header is a deliberate deviation from the usual no-internal-headers
unity layout, for this umbrella only. `src/dexter.c` is the umbrella — base
types, `dexter.h`, the `#include` chain and `dexter_run` — and is included,
never compiled alone. `src/main_posix.c`
includes it and `watcher_inotify.c` (the inotify backend); `tests/test.c`
includes it plus its own fake `os_*` and
`tests/harness.c`; `tests/posix-test.c` includes `main_posix.c` under
`#define main dexter_main`, plus the harness. The parts, by ownership:
`core.c` (strings, arena, `Out`, vec, options, byte codecs),
`utils.c` (`path_*`), `segment.c` (the `Rec` record, the on-disk format),
`sort.c` (the heap sort and sorted-`StrVec` searches), `parse.c` (the
tree-sitter boundary), `sync.c` (`init`,
the refresh-before-query update, which also writes the highlight cache, and
the session's dirty refresh),
`query.c` (the read path: `def`, `refs`, `callers`, `vim-highlight`, and the
session's TSV answers — one-shot and session share `lookup_prepared`) and
`session.c` (the session loop).

**The core never touches libc.** `src/dexter.c` includes only `<stdbool.h>`,
`<stddef.h>` and `<stdint.h>`: no stdio, stdlib, string, errno or POSIX. All
system access goes through the seam below, so a new platform is one
`main_<platform>.c` and the core stays testable. The one exception is
`parse.c`: it includes `<tree_sitter/api.h>` and links only core
libtree-sitter (plus `-ldl` for the runtime grammar load and `-pthread` for
the workers), whose parser and tree sit on tree-sitter's own libc `malloc`
and are freed before `parse_source` returns. The grammars are loaded through
the seam (`os_symbol` in `main_posix.c`, driven by `parse_init_langs`), so no
`dlfcn` enters the core either. Tree-sitter is not arena-friendly: its
allocator is four global function pointers with no context pointer, settable
only before any other API call and only while no live objects share it, and
no safe per-parse arena shim exists because its core reallocates. So
application code never sees a `TS*` type — only the needed facts are copied
into arena-owned records before the parser objects are destroyed.

## Startup handoff

`main` builds one `AppCtx` and hands it to `dexter_run`:

| Field | Meaning |
| --- | --- |
| `mem` | the platform's arena over one 1.5 GiB anonymous mapping; copy it by value for scratch |
| `work` | the arena commands allocate from: `== mem` for one-shot commands (set by `dexter_run`); in a session, the remainder after the `perm` and pool carves, rewound per request |
| `perm` | session only: the retained carve (sizes in [session.md](session.md#arena-lifetimes)), front kept current in the context; disjoint from the pool and `work`, so neither stream can overwrite the other |
| `out`, `err` | buffered stdout/stderr, allocated from `mem` and recreated by each `dexter_run` |
| `args` | `argv[1..]`, borrowed from the platform |
| `cwd` | absolute path, borrowed; `s == NULL` if `getcwd` failed |
| `ncpu` | logical processors, at least 1 |
| `env` | raw environment values, borrowed; `env.DEXTER_NTHREADS` has `s == NULL` when unset |

A session carves the mapping into three disjoint ranges — `perm`, the
`SegsStore` front-cache pool, then `work`; the pool's `Arena` and rewind
point live in `Session.segs`, and the sizes and the safety rules are in
[session.md](session.md#arena-lifetimes).

One environment value is read: `DEXTER_NTHREADS`, handed raw in `ctx.env`
and parsed by `sync.c` (unset/garbage/≤ 0 means `ncpu`; see [Threading](#threading)). The CLI
operands and `cwd` are otherwise all the context there is, and `sync.c`
resolves `ROOT`, `--path` and the `.dexter` marker against `ctx->cwd`. The
1.5 GiB mapping has no `MAP_NORESERVE` (it only changes
commit accounting); pages cost memory when touched. In `DEBUG`, `main` unmaps
the block after `dexter_run` returns so the leak checker sees a clean process;
otherwise there is no teardown — the OS reclaims the process. `os_oom()` is the
one non-local exit: the platform writes one line to fd 2 and `_exit(1)`.
Everything else reports failure in the returned value. In a session that
exit is the client's cue to restart the session; the on-disk index stays
consistent because segment writes are temp file + rename.

## The `os_*` seam

`struct Os` is opaque to the core and empty today: every primitive is a
stateless syscall except the directory watches, whose backend state lives
in the caller's arena behind an opaque `iptr` handle (`OsWatcher.watch`) —
the core never sees a wd, an fd, a mask or a raw backend event, so an
inotify, kqueue or IOCP backend all fit the same five primitives. A test
platform defines its own.

Every primitive returns a small struct holding the payload plus an `OsError`:
`err_ok(err)` is success, and a failure carries a static, lower-case clause in
`text` and a `code` saying what kind of refusal it was (no errno, no
out-parameters, no allocation). `OS_ERR_MISSING` is the one the core acts on —
sync drops the segment of a source that is gone; everything else is
`OS_ERR_FAIL`, plus `OS_ERR_WOULDBLOCK` for `os_read` on a nonblocking fd
with nothing ready. Success leaves the error `{0}`. The payload is not meaningful on
failure: `os_listing` keeps the entries it had already pushed and the caller
ignores them. A file handle is `iptr` (`intptr_t`): a descriptor on POSIX, a
pointer-sized HANDLE on Windows, and `Out` holds the same type. A resolved
symbol's address (`OsSymbol.sym`) is an `iptr` too: the seam never names a
function type, and the one cast back to a `GrammarFn *` lives in `parse.c`.

A path arrives as `Arena scratch` **by value**: the platform copies it into a
NUL-terminated string that dies with the copy, so the caller's arena is never
grown by a call that returns no data. Primitives that return arena data take
`Arena *a` instead. Pass the arena as it is *at the call*: a copy taken before
other allocations starts behind the arena's live front, and the platform then
writes the path over live data. The watches spell the rule out:
`os_watch_open`/`os_watch_add` take `Arena *` because their state must
outlive the call, `os_watch_drain` takes `Arena *` because its event paths
are results the caller consumes before rewinding that arena, and
`os_watch_remove` takes scratch by value because it retains nothing.

| Primitive | Contract |
| --- | --- |
| `os_read_file(os, a, path)` | the whole regular file into `a`; a file larger than the arena's free space is an error, never `os_oom()`; opening a FIFO cannot block |
| `os_stat(os, path, flags, scratch)` | `lstat` semantics with size, `mtime_ns` and kind by default, so a symlink is `OS_OTHER`; `OS_STAT_FOLLOW` uses `stat` and reports the target |
| `os_listing(os, a, path)` | one level; `"."`/`".."` skipped; names copied into `a`; filesystem order, no sorting; an error after some entries leaves the partial data arena-owned and ignored |
| `os_create(os, path, scratch)` | `0600`, truncating, never follows a symlink |
| `os_write(os, fd, buf, len)` | all the bytes or an error; retries `EINTR` |
| `os_close(os, fd)` | `close`, with its error reported |
| `os_rename(os, from, to, scratch)` | replaces the target |
| `os_unlink(os, path, scratch)` | removes one name |
| `os_mkdir(os, path, scratch)` | one level, `0700`; an existing directory is success, anything else at the path is an error |
| `os_spawn(os, a, argv, nargs)` | `execvp`, no shell; stdout captured into `a`, stderr discarded |
| `os_lock(os, path, scratch)` | blocking exclusive `flock` retrying interruptions, so a second updater waits in the kernel; the returned fd holds it until `os_close` |
| `os_symbol(os, a, lib, symbol)` | appends the platform extension (`.so` on POSIX) to `lib`, loads it by bare soname and resolves `symbol`; the address returns as an `iptr` `sym`, the library is never closed, and a failure's text is copied into `a` |
| `os_parallel(os, ws, n, fn)` | runs `fn(ws+i)` for `i` in `[0, n)`: `ws+0` on the caller, the rest on new threads (a slot that cannot start is skipped; the shared queue still covers it); returns when all end; `n == 1` runs `fn(ws)` alone |
| `os_read(os, fd, buf, len)` | up to `len` bytes from `fd` into `buf`, allocating nothing; interruptions retry inside; a nonblocking fd with nothing ready reports `OS_ERR_WOULDBLOCK`; zero length with no error is EOF (`s` slices `buf`) |
| `os_watch_open(os, a)` | creates a backend; its state is allocated in `a`, which must outlive the watcher |
| `os_watch_add(os, watch, dir, a)` | watches changes to entries directly inside `dir` (non-recursive); idempotent, and re-adding a renamed directory updates its registry path; exhausting the kernel's watch limit is an error |
| `os_watch_remove(os, watch, dir, scratch)` | drops `dir`'s watch; an already-gone watch is success |
| `os_watch_drain(os, watch, evs, max, a)` | nonblocking; at most `max` normalized `WatchEvent`s (`flags` are the `WATCH_*` bits) with absolute paths in `a`; excess stays pending for the next drain — nothing is lost silently — and a kernel overflow surfaces as one `WATCH_OVERFLOW` event with an empty path |
| `os_watch_close(os, watch)` | releases the backend handle |

The core does the rest over `os_listing`: the recursion, the source-extension
filter and the hidden-directory skip. `os_spawn` serves source discovery alone — the
optional `git ls-files -co` fast path, with the listing walk as the fallback —
and `os_lock` the index's `lock` file, held across a whole refresh (query reads
run after it is released, safe because segment writes are temp file + rename).
`os_stat` is not used to classify the `.dexter` marker: the core checks that
the name exists and then opens paths beneath it, so a symlinked marker works
as its target does.

## Threading

`os_parallel` is the whole model: `[0, n)` workers, `ws+0` on the caller, a
slot that cannot start is skipped (the shared queue still covers it), and it
returns when all workers have ended. No futex, mutex, condvar or backoff: the
file list is complete before the first thread starts (one serial stat pass
over the name-sorted files, then queued indices sorted by size descending),
so the queue is an atomic counter in the job struct — each worker
fetch-adds and exits past the end, and size-descending order keeps one large
file from starting last and finishing alone. (pathdup's futex hand-off was
rejected for the same reason: the list is known up front and each file owns
its output.) The counter is a `Size` driven by GNU `__atomic_fetch_add`;
abstracting it behind backends (GNU builtins vs C11 `<stdatomic.h>`) is later
work.

At the parallel point the remaining scratch (`scratch.end - scratch.beg`) is
carved into `n` equal slices, one per worker, reset per file; `n = 1` gets
the whole remainder, less the ~88 B/file the stat/outcome arrays add over the
caller's slice. `n` starts at `min(requested, queued files)` and is reduced
while a slice would fall below 128 MiB. The request comes from
`DEXTER_NTHREADS` (parsed by `sync.c`): unset/empty/garbage/≤ 0 means
`ncpu`; a valid value is respected even above `ncpu` (then capped by queued
count and the slice floor); `1` forces the serial path.

Nothing is shared but the counter: whoever draws a file writes that file's
segment (temp + rename) plus its outcome slot; after the join the caller
replays indexed/removed/error lines and counts in name order, so output is
byte-identical to the serial loop (the only loss is live progress lines).
`parse_source` makes and frees its own `TSParser` and `ts_set_allocator` is
never called, so tree-sitter stays on thread-safe libc `malloc`. Per-file
failures are outcome slots, not `exit()`, so the same code serves a later
daemon; a parked pool would be a separate seam. The fake platform runs
`os_parallel` serially; `posix-test` exercises the real pthreads, and
`posix-test-tsan` runs the same suite under ThreadSanitizer.

Accepted limit: the slice floor is a floor only — a source needing more
than 128 MiB of arena (about 44 MB at the measured density of ~3.0× source
size after the last-scope memo, survivor-dup removal and segmented bags;
sqlite3.c, at 9.6 MB of source, peaks at ~27.7 MiB) will `os_oom()`-die
under parallelism where serial succeeds. `DEXTER_NTHREADS=1` is the
workaround.

## Language loading

System libraries, nothing vendored: link only core `libtree-sitter` (plus
`-ldl`); the grammars are loaded at runtime, never linked, and no grammar
headers are needed — `libtree-sitter` has no find-by-name call; the only
runtime query is `ts_parser_set_language` rejecting an ABI outside
`[TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION,
TREE_SITTER_LANGUAGE_VERSION]`.

Detection is an extension table (`EXTS` in `src/parse.c`, the single source
`lang_of` and init both drive off): `.c`/`.h` → C (`.h` defaults to C; it
still mostly parses), `.cc`/`.cpp`/`.cxx`/`.hh`/`.hpp`/`.hxx` → C++. Both
languages extract.

Loading goes through one generic platform primitive, `os_symbol`: it appends
the platform extension (`.so`; a macOS platform would say `.dylib` there and
nowhere else), `dlopen`s the bare soname (`libtree-sitter-<lang>.so`, found
via the normal search path — a literal `$LIBDIR` is never read, and dexter
reads no environment for library paths), `dlsym`s `tree_sitter_<lang>`, and
returns the address as an `iptr`. Nothing is ever `dlclose`d: a one-shot
process exit reclaims it.

`parse_init_langs` drives the load: it scans the discovered files, and for
each language present with a row in `LANG_LIBS[lang]` (indexed by language:
`{lib, symbol}`) resolves the grammar via `os_symbol`, ABI-validates it once
with a throwaway parser, and stores the `GrammarFn *` in the caller's zeroed
table, read-only afterwards — which is what the workers receive. A missing
or incompatible grammar skips its language loudly — one stderr line naming
the language and library, that language's files dropped from the index (the
sweep removes their segments, so no stale answers) — while other languages
proceed. Only when files were discovered and no needed language loaded is it
fatal (exit 1, before any file is stored): a missing grammar must not kill
indexing for languages that work. A distro that does not package a grammar
is answered by vendoring that grammar's `parser.c`, not by changing code.

## Deferred

| Thing | Lands in |
| --- | --- |
| `os_open`/`os_pread` (partial segment reads) | later; the queries read whole segments with `os_read_file` for now (`os_read` exists since the session, for its stdin) |
| incremental highlight regeneration | later; `highlight` regenerates whole after any change — see [session.md](session.md) |
| kqueue/IOCP watch backends | later; the five watch primitives are backend-neutral, so each is one more `main_<platform>.c` |
| `os_exit` (a fatal path that must flush first) | with that path |
| `dexter assign`; naming the *calling function* of a call site in `callers` output | later, and declined respectively; the scope field landed (`SEG_FORMAT=3`, `--at` resolution) — see [Open questions](#open-questions) |

## Open questions

- `assign`: the `PA_ASSIGN` mask bit exists; the command's output shape does
  not.
- C++ specifics: `--at` narrowing to a class scope for methods (method
  bodies are scoped to the method name today), and parsing `.h` files as
  C++ when they contain C++ rather than always as C.
- Session protocol growth: fixed positional fields are the v1 shape;
  `key=value` is the possible later change if the field set grows. The
  pairing handshake between the Vim plugin branch and the CLI (what a
  plugin should refuse to run against, beyond protocol version 1) is
  likewise undecided.

## Conventions

Style is the nrk-style skill (arena lifetimes, `str_to_cstr` at the platform
boundary, the seam shape). The one local norm it leaves open — the
`declarations` block at the top of a module — lives in
[src/AGENTS.md](../src/AGENTS.md) ("Pitfalls & local norms"), its one home;
neither file restates the other.

## Tests

`tests/harness.c` is included after the code under test: `CHECK`, `CHECK_ROW`,
`check_str`, `fresh_arena`, and `test_result`, which every `main` ends on.
Counts are printed only when something failed.

| Suite | Covers |
| --- | --- |
| `tests/test.c` | `Str`, `Arena` allocation, `vec_push`, `Out`, the percent codec, the usage text and the C extraction, plus the session loop (protocol framing, dirty refresh at O(changed) stats, retained-arena stability, the segment-front cache and its invalidation) over a fake platform with scripted stdin and watch events |
| `tests/posix-test.c` | the real seam in a Makefile-created temporary directory passed as `argv[1]` and removed by the Makefile whatever the binary's exit (including `os_read` and the watch primitives), plus end-to-end `init`, refresh-before-query `def`/`refs`/`callers`/`vim-highlight`, the blocking `lock` wait, and a forked `session` answered across a live source edit, so `make -j test` is safe |
| `tests/posix-test-tsan` | `tests/posix-test.c` under ThreadSanitizer (`-fsanitize=thread`); the race check for the parallel refresh, in the `test` target alongside the plain suites |

The Vim smoke suite (`vim-test`, part of `test`) and the manual `etc/vim.sh`
runner are Vim-side, so they are documented with the glue in
[vim-plugin.md](vim-plugin.md#tests).
