# dexter architecture

`dexter init [ROOT]` discovers the C/C++ sources under ROOT (default cwd),
parses each with tree-sitter, and writes one index segment per file beneath
`ROOT/.dexter`. `dexter def`, `refs` and `callers` find the nearest `.dexter`
above `--path` (default cwd), refresh that index, and print the records whose
attribute the command selects: definitions, every occurrence, or call sites.
`dexter vim-highlight [--path PATH]` prints the path of the cached highlight
file the Vim glue sources. The glue ships in `etc/vim/`: `'tagfunc'` drives
`def` for `Ctrl+]`, `refs` and `callers` fill the quickfix list, and the buffer
path rides along as `--path`. The format, refresh model and threading decision
are in [PLAN.md](PLAN.md).

## Unity build

One translation unit per binary, no internal headers, every internal symbol
`static`. `src/dexter.c` is the umbrella — base types, the `#include` chain and
`dexter_run` — and is included, never compiled alone. `src/main_posix.c`
includes it; `tests/test.c` includes it plus its own fake `os_*` and
`tests/harness.c`; `tests/posix-test.c` includes `main_posix.c` under
`#define main dexter_main`, plus the harness. The parts, by ownership:
`core.c` (strings, arena, `Out`, vec, options, byte codecs, `strs_bsearch`),
`utils.c` (`path_*`), `segment.c` (the `Rec` record, its comparator and sort,
the on-disk format), `parse.c` (the tree-sitter boundary), `sync.c` (`init`
and the refresh-before-query update, which also writes the highlight cache)
and `query.c` (the read path: `def`, `refs`, `callers`, `vim-highlight`).

**The core never touches libc.** `src/dexter.c` includes only `<stdbool.h>`,
`<stddef.h>` and `<stdint.h>`: no stdio, stdlib, string, errno or POSIX. All
system access goes through the seam below, so a new platform is one
`main_<platform>.c` and the core stays testable. The one exception is
`parse.c`: it includes `<tree_sitter/api.h>` and links only core
libtree-sitter (plus `-ldl` for the runtime grammar load), whose parser and
tree sit on tree-sitter's own libc `malloc` and are freed before
`parse_source` returns. The grammars are loaded through the seam (`os_symbol`
in `main_posix.c`, driven by `parse_init_langs`), so no `dlfcn` enters the
core either.

## Startup handoff

`main` builds one `AppCtx` and hands it to `dexter_run`:

| Field | Meaning |
| --- | --- |
| `mem` | the platform's arena over one 1.5 GiB anonymous mapping; copy it by value for scratch |
| `out`, `err` | buffered stdout/stderr, allocated from `mem` and recreated by each `dexter_run` |
| `args` | `argv[1..]`, borrowed from the platform |
| `cwd` | absolute path, borrowed; `s == NULL` if `getcwd` failed |
| `ncpu` | logical processors, at least 1 |
| `env` | raw environment values, borrowed; `env.DEXTER_NTHREADS` has `s == NULL` when unset |

One environment value is read: `DEXTER_NTHREADS`, handed raw in `ctx.env`
and parsed by `sync.c` (unset/garbage/≤ 0 means `ncpu`; see PLAN.md). The CLI
operands and `cwd` are otherwise all the context there is, and `sync.c`
resolves `ROOT`, `--path` and the `.dexter` marker against `ctx->cwd`. The
1.5 GiB mapping has no `MAP_NORESERVE` (it only changes
commit accounting); pages cost memory when touched. In `DEBUG`, `main` unmaps
the block after `dexter_run` returns so the leak checker sees a clean process;
otherwise there is no teardown — the OS reclaims the process. `oom()` is the
one non-local exit: the platform writes one line to fd 2 and `_exit(1)`.
Everything else reports failure in the returned value.

## The `os_*` seam

`struct Os` is opaque to the core and empty today: every primitive is a
stateless syscall. It grows when a primitive needs platform state, and a test
platform defines its own.

Every primitive returns a small struct holding the payload plus an `OsError`:
`err_ok(err)` is success, and a failure carries a static, lower-case clause in
`text` and a `code` saying what kind of refusal it was (no errno, no
out-parameters, no allocation). `OS_ERR_MISSING` is the one the core acts on —
sync drops the segment of a source that is gone; everything else is
`OS_ERR_FAIL`. Success leaves the error `{0}`. The payload is not meaningful on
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
writes the path over live data.

| Primitive | Contract |
| --- | --- |
| `os_read_file(os, a, path)` | the whole regular file into `a`; a file larger than the arena's free space is an error, never `oom()`; opening a FIFO cannot block |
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

The core does the rest over `os_listing`: the recursion, the source-extension
filter and the hidden-directory skip. `os_spawn` serves source discovery alone — the
optional `git ls-files -co` fast path, with the listing walk as the fallback —
and `os_lock` the index's `lock` file, held across a whole refresh (query reads
run after it is released, safe because segment writes are temp file + rename).
`os_stat` is not used to classify the `.dexter` marker: the core checks that
the name exists and then opens paths beneath it, so a symlinked marker works
as its target does.

## Deferred

| Thing | Lands in |
| --- | --- |
| raw `os_open`/`os_read`/`os_pread` (partial segment reads) | later; the queries read whole segments with `os_read_file` for now |
| `os_exit` (a fatal path that must flush first) | with that path |
| `dexter assign`; naming the *calling function* of a call site in `callers` output | later, and declined respectively; the scope field landed (`SEG_FORMAT=3`, `--at` resolution) — see PLAN.md |

## Conventions

Style is the nrk-style skill — load it for any new code (see the root
`AGENTS.md`). What it does not settle here:

- Declarations (types and prototypes) sit in one `declarations` block at the
  top of a module; every definition follows it.
- `str_to_cstr` is the core's way across the platform boundary: counted
  strings convert there, never ad hoc at call sites.

## Tests

`tests/harness.c` is included after the code under test: `CHECK`, `CHECK_ROW`,
`check_str`, `fresh_arena`, and `test_result`, which every `main` ends on.
Counts are printed only when something failed.

| Suite | Covers |
| --- | --- |
| `tests/test.c` | `Str`, `Arena` allocation, `vec_push`, `Out`, the usage text and the C extraction, all over a fake platform |
| `tests/posix-test.c` | the real seam in a `mkdtemp` directory of its own, plus end-to-end `init`, refresh-before-query `def`/`refs`/`callers`/`vim-highlight` and the blocking `lock` wait, so `make -j test` is safe |

`tests/vim-smoke.sh` (the phony `vim-test`, part of `test`) runs the glue in a
headless Vim over a fixture project that ran `dexter init` once, and pins the
Vim behaviour it leans on (`systemlist()` merging stderr, `tagfunc` `cmd`
coordinates — see PLAN.md). Without `vim` it prints one note and exits 0.
`etc/vim.sh` does the same by hand for a real file, with this checkout's own
`./dexter` (building it if needed) and the old cscope setup's two keys.

Prefer the fake platform; reach for `posix-test` only for what only the real
syscalls show (kinds, `lstat`, I/O errors, listing).
