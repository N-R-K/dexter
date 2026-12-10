# dexter architecture

`dexter init [ROOT]` discovers the `.c`/`.h` sources under ROOT (default cwd),
parses each with tree-sitter into name and reference records, and writes one
index segment per file beneath `ROOT/.dexter`. `dexter def`, `refs` and
`callers` find the nearest `.dexter` above `--path` (default cwd), refresh that
index, and print the records whose attribute the command selects: definitions,
every occurrence, or call sites. `init` is the only setup command: `sync`, the
sync-only `-q`/`--quiet` flags and `--root` are gone. The Vim glue ships in
`etc/vim/` (`plugin/`, `autoload/`, `doc/`): `'tagfunc'` drives `def` for
`Ctrl+]`, `refs` and `callers` fill the quickfix list, and the buffer path rides
along as `--path`.
`dexter vim-highlight` prints the per-project file of macro, type and enum
keywords the Vim glue sources; `dexter assign` is still to come. The stages and
their decisions are in [PLAN.md](PLAN.md).

## Unity build

```
src/main_posix.c   -> src/dexter.c -> core.c, utils.c, segment.c, parse.c,
                                     sync.c, query.c
tests/test.c        -> src/dexter.c (same parts)  + its own fake os_* + tests/harness.c
tests/posix-test.c  -> src/main_posix.c            + tests/harness.c
```

One translation unit per binary, no internal headers, every internal symbol
`static`. `src/dexter.c` is the umbrella: base types, the `#include` chain and
`dexter_run`; the parts are `core.c` (strings, arena, `Out`, vec, options, byte
codecs, `strs_bsearch`), `utils.c` (`path_*`), `segment.c` (the `Rec` record, its
comparator and sort, the on-disk format), `parse.c` (the tree-sitter boundary),
`sync.c` (init and the refresh-before-query update, which also writes the
highlight cache) and `query.c` (the read path: `def`, `refs`, `callers`,
`vim-highlight`). It is included, never
compiled alone. A test binary is its own entry point: `tests/posix-test.c`
includes `main_posix.c` under
`#define main dexter_main`, and
`tests/test.c` provides its own `struct Os` and `os_*` so the core runs with no
syscalls.

**The core never touches libc.** `src/dexter.c` includes only `<stdbool.h>`,
`<stddef.h>` and `<stdint.h>`: no stdio, stdlib, string, errno or POSIX. All
system access goes through the seam below, so a new platform is one
`main_<platform>.c` and the core stays testable. The one exception is `parse.c`:
it includes `<tree_sitter/api.h>` and links only core libtree-sitter, whose
parser and tree sit on tree-sitter's own libc `malloc` and are freed before
`parse_source` returns. The grammars themselves are loaded at runtime through
the seam (`os_symbol` in `main_posix.c`, driven by `parse_init_langs`), so no
`dlfcn` enters the core either. No libc type or call leaks into the rest of
the core.

## Startup handoff

`main` builds one `AppCtx` and hands it to `dexter_run`:

| Field | Meaning |
| --- | --- |
| `mem` | the platform's arena over one 1 GiB anonymous mapping; copy it by value for scratch |
| `out`, `err` | buffered stdout/stderr, allocated from `mem` and recreated by each `dexter_run` |
| `args` | `argv[1..]`, borrowed from the platform |
| `cwd` | absolute path, borrowed; `s == NULL` if `getcwd` failed |
| `ncpu` | logical processors, at least 1 |

The CLI operands and the platform's `cwd` are all the context there is: no
environment value is read, and `sync.c` resolves `ROOT`, `--path` and the
`.dexter` marker against `ctx->cwd`.

The 1 GiB mapping has no `MAP_NORESERVE` (it only changes commit accounting);
pages cost memory when touched. In `DEBUG`, `main` unmaps the block after
`dexter_run` returns so the leak checker sees a clean process. There is no
teardown otherwise: the OS reclaims the process.

`oom()` is the one non-local exit: the platform writes one line to fd 2 and
`_exit(1)`. Everything else reports failure in the returned value.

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

Directories are one primitive on purpose: `os_listing` returns `{name, kind}` and
the **core** does the recursion, the `.c`/`.h` filter and the hidden-directory
skip.

`os_spawn` serves source discovery alone — the optional `git ls-files -co` fast
path, with the listing walk as the fallback — and `os_lock` the index's `lock`
file, held with the blocking exclusive flock across a whole refresh. `os_stat`
is not used to classify the `.dexter` marker: the core checks that the name
exists and then opens paths beneath it, so a symlinked marker works as its
target does.

## Deferred

| Thing | Lands in |
| --- | --- |
| `os_parallel`, `Worker`, `pthread` (threading) | sync stage |
| raw `os_open`/`os_read`/`os_pread` (partial segment reads) | query stage: the queries read whole segments with `os_read_file` for now |
| `os_exit` (a fatal path that must flush first) | with that path |
| `dexter assign`; naming the *calling function* of a call site in `callers` output | later; the scope field landed (`SEG_FORMAT=3`, `--at` resolution), the annotation was declined, see PLAN.md |

## Conventions

- Tabs indent, spaces align; every `if`/`for`/`while` body is braced; `static`
  and the return type on the line above the function name.
- Declarations (types and prototypes) sit in one `declarations` block at the top
  of a module; every definition follows it.
- `Size` (`ptrdiff_t`) for lengths, counts and indices; `CAST(T, x)` at API
  boundaries and for every narrowing or signed/unsigned change.
- `Str` is counted and not NUL-terminated; `S("...")`/`SC("...")` build
  literals, `s == NULL` means absent, and `str_to_cstr` is the platform's way
  across the boundary.
- `Arena` bump-allocates and never frees; pass `Arena *a` for results that
  outlive the call, `Arena scratch` by value for temporaries.
- Output goes through `Out` (`out_str`, `out_strv`, `out_i64`, `out_flush`),
  which keeps the first write error in a sticky `err`; `fd == -2` is a silent
  sink.
- No `atexit`, no signal handlers, no teardown beyond the `DEBUG` `munmap`.

## Tests

`tests/harness.c` is included after the code under test: `checks`/`failures`,
`CHECK`, `CHECK_ROW`, `check_str`, `fresh_arena` (one 1 MiB block filled with
`0x55`) and `test_result`, which every `main` ends on. Counts are printed only
when something failed.

| Suite | Covers |
| --- | --- |
| `tests/test.c` | `Str`, `Arena` allocation, `vec_push`, `Out`, the usage text and the C extraction, all over a fake platform |
| `tests/posix-test.c` | the real seam in a `mkdtemp` directory of its own, plus end-to-end `init`, refresh-before-query `def`/`refs`/`callers`/`vim-highlight` and the blocking `lock` wait, so `make -j test` is safe |

`tests/vim-smoke.sh` (the phony `vim-test`, part of `test`) runs the glue in a
headless Vim over a fixture project that ran `dexter init` once: the `FileType`
autocmd, `'tagfunc'` navigation, the `refs` and `callers` quickfix entries, the
commands and the `<Plug>` a user maps, a query typed in the quickfix window
itself, a diagnostic that is not a hit, and the refresh before a query —
including the highlight list re-sourced after a source edit, with no sync or
save hook anywhere. The highlight cache is sourced on `BufEnter` when its mtime
changed, so it also checks a macro, a type and an enum constant picking up their
dexter groups, and a reload sourcing them again. It pins Vim's own behaviour —
`systemlist()` merging stderr, `tagfunc` `cmd` coordinates — so a query change
that breaks the glue is caught here. Without `vim` it prints one note and exits
0: the core does not depend on it. `etc/vim.sh` does the same by hand for a real
file: it runs Vim with `etc/vim/` on the runtimepath, with `g:dexter_cmd` at this
checkout's own `./dexter` (building it if needed) and with the old cscope
setup's two keys, so
the glue can be tried without installing anything.

Prefer the fake platform; reach for `posix-test` only for what only the real
syscalls show (kinds, `lstat`, I/O errors, listing).
