# dexter Vim plugin

The glue in `editors/vim/` drives the dexter CLI from Vim: `Ctrl+]` to a
definition, occurrences and callers in the quickfix list, and macro/type/enum
highlighting. This file is the one home for everything Vim-side — how the
glue calls the CLI, the highlight-cache contract, the Vim behaviours the
glue is shaped around, and the Vim tests — so core work need not load it.
No user-facing Vim help ships yet; one will be written later, from the
surface below, and this file will then point at it rather than grow into it.

Requires Vim 9.2+, a `dexter` binary on `$PATH` (or the `executable` option —
see "Configuration" below), and one `dexter init` per project. On older Vim
the plugin refuses to load with one `dexter: requires Vim 9.2 or later`
message and registers nothing. A query in an
uninitialized project fails (a
`def` miss then falls back as below); the fix is `dexter init` there, not a
Vim-side index.

Install the plugin with `make install-vim VIM_INSTALL_DIR="$HOME/.config/vim/pack/dexter/start/dexter"`:
it copies `editors/vim/{plugin,autoload}/dexter.vim` into that package dir,
creating the `plugin/` and `autoload/` subdirs, and refuses to run while
`VIM_INSTALL_DIR` is unset. Plain `make install` installs only the `dexter`
binary. The Makefile target is the recipe of record.

## Surface, in brief

Nothing is mapped by default. Two ambient behaviours are **on by default** and
can be vetoed (see "Configuration"): `Ctrl+]` rides `'tagfunc'`, and
macro/type/enum highlighting is asked for on `BufEnter` (and after an
in-place reload, where no `BufEnter` follows) and applied when the
reply lands. The commands and
`<Plug>` mappings below are always registered, whatever the options — but
`:DexterDef` and `<Plug>(dexter-def)` work through `'tagfunc'`, so a
`bind_tagfunc` veto leaves them on stock tags behaviour, while
`:DexterRefs`, `:DexterCallers` and `:DexterInit` stay live regardless. The
surface, from `editors/vim/plugin/dexter.vim` (its source of truth until a user
doc exists): `:DexterDef`, `:DexterRefs`, `:DexterCallers` (optional NAME, else
the word under the cursor) and `<Plug>(dexter-def)`, `<Plug>(dexter-refs)`,
`<Plug>(dexter-callers)` wrapping them; `:DexterInit DIR` (no `<Plug>`
mapping). Several definitions: land on the first, open the quickfix window on
all unless `multi_def_qflist` is off (see "Misses" below for how, and its
`timer_start(0)`).

`:DexterInit DIR` builds the index synchronously through a one-shot
`dexter init DIR`. DIR is required — there is no cwd default: queries
resolve the root from the file, so initializing any directory that is
not an ancestor of the file leaves queries missing, and a bare
`:DexterInit` refuses rather than guess. The CLI's output is reported
as messages; on success the root's session is warmed and `Highlight()`
re-run for the current buffer, on failure nothing else happens. It is
the command the no-index hint names (`(run :DexterInit DIR)`).

### Configuration

Options are set by merging a dict, never by materializing defaults — an unset
key stays unset, which is what makes the tri-state rule below work:

```vim
call g:DexterOptionsSet({'bind_tagfunc': 0})
```

| Key | Meaning | Unset |
| --- | --- | --- |
| `enable_defaults` | master switch for the ambient features | on |
| `bind_tagfunc` | set `'tagfunc'` for C/C++ and quickfix buffers (`Ctrl+]` rides it) | inherit |
| `highlight_keywords` | ask for the highlight cache on `BufEnter` | inherit |
| `multi_def_qflist` | open the quickfix window on a multi-definition jump | inherit |
| `executable` | the `dexter` binary to run | `'dexter'` |

Values may be bool (`v:true`/`v:false`), number (`1`/`0`) or string (truthy
unless `''` or `'0'`). The feature keys inherit tri-state style — a specific
key wins, then the master, then on:

| `enable_defaults` | `bind_tagfunc` | `'tagfunc'` bound |
| --- | --- | --- |
| unset | unset | yes |
| `0` | unset | no |
| `0` | `true` | yes |
| unset | `0` | no |

`highlight_keywords` and `multi_def_qflist` follow the same rule: with
`multi_def_qflist` false a multi-definition `Ctrl+]` jumps to the first
definition without opening the list — `:copen` still reaches it. Calls
merge into the store: a
later call overwrites the keys it names and leaves the rest, and a key set to
`v:null` is deleted — reverted to inherit/default — rather than set to null.
An unknown key is not stored: `OptionsSet` echomsg's `dexter: unknown option
KEY (valid: …)` naming the five valid keys, so a typo is visible instead of
silently doing nothing.

`g:DexterOptionsSet` is callable once the plugin is loaded (after
`:packadd`, or from a plugin manager's post-load hook); the first call loads
the autoload, so it costs nothing before that. For installs that load the
plugin automatically, define a `User` autocmd first — the plugin fires it, if
one exists, at the end of `plugin/dexter.vim`:

```vim
augroup dexter-setup
  autocmd!
  autocmd User DexterSetup call g:DexterOptionsSet({'bind_tagfunc': 0})
augroup END
```

`dexter#OptionsSet({...})` is the same setter spelled through the autoload
directly, for a vimrc that sets options before any packadd.

Worked examples: only tagfunc off (stock `Ctrl+]`, highlighting on) —
`{'bind_tagfunc': 0}`; all ambient behaviour off (`:DexterRefs`,
`:DexterCallers` and `:DexterInit` live; `:DexterDef` rides `'tagfunc'`, so
it goes with it) — `{'enable_defaults': 0}`; a binary not on `$PATH` —
`{'executable': '/path/to/dexter'}`.

Two mid-session edges: turning `bind_tagfunc` off does not unset `'tagfunc'`
in already-open buffers (the `FileType` autocmd has already fired; only a
re-trigger — reopen, `:setfiletype` — re-reads it), and turning
`highlight_keywords` off does not remove already-applied keywords (they stay
until the buffer is reloaded).

Migration: `g:dexter_cmd` is removed with no alias; use
`g:DexterOptionsSet({'executable': ...})`.

## How the glue calls the CLI

`editors/vim/plugin/dexter.vim` is commands, `<Plug>` mappings and autocmds only,
so loading it costs nothing; every function lives in
`editors/vim/autoload/dexter.vim`, loaded on first use. When `bind_tagfunc` is
effective the plugin sets `'tagfunc'` for C/C++ and quickfix filetypes; when
`highlight_keywords` is effective it asks for highlight keywords on
`BufEnter` and applies them on completion, but only for a file with a
`.dexter` above it (`Highlight()` checks both). `BufReadPost` forgets
`b:dexter_hl_mtime` and `b:dexter_hl_group`, and an in-place reload
re-asks on `FileChangedShellPost` (see "Highlight cache" below).

Every query goes to a long-lived `dexter session --path PATH` process over
a newline-mode channel (`out_mode: 'nl'`, stderr merged in via
`err_io: 'out'`), one per project root, spawned lazily on that root's first
use and respawned when dead (`VimLeavePre` tells them all to quit). The
glue's root hint is the nearest ancestor of the buffer's file holding a
`.dexter` directory — its mirror of dexter's own `--path` walk-up, whatever
Vim's cwd is — and indexes the session dict until the greeting lands: the
server greets with `.\thello\t1\tpct(root)` as its first line, the glue
checks the protocol version against its own and rekeys the session to the
greeted root, the root C resolved from `--path`. No ancestor means no
spawn: an echomsg points at `dexter init` and the query misses. The session
refreshes before it answers (watch events drained, else a stat walk), so a
source edit needs no save hook here.

The wire is one line each way (`src/session.c` is the server): after the
greeting, the request is `verb TAB pct(name) [TAB pct(path) [TAB LINE:COL]]`,
fields percent-encoded (`pct_plain` in src/core.c),
positional so an `--at` with no path rides an empty field; `def`/`refs` from
the cursor pass the byte `LINE:COL`, a name typed by hand, a quickfix-window
query and `callers` stay name-wide. `highlight` is the one fieldless verb:
it refreshes like a query and replies with one `pct(highlight-cache-path)`
line. The reply carries no source text: hit lines of
`pct(abs-path) TAB line TAB col` then a `.` terminator (`ok` or `error`); a
whole-error reply is one `!` diagnostic line plus the error terminator, and
a damaged scan ends in a bare error terminator after partial hits, which the
glue discards. Diagnostics echomsg as they arrive, and the session's own
stderr does too (it rides the same merged stream, recognised by its
`dexter: ` prefix). Plugin-authored errors echomsg under `ErrorMsg`, and
recoverable failures such as slow, busy, no file, no index, no name and
a missing DIR argument under `WarningMsg`,
through `Err()`/`Warn()` helpers that reset the highlight in a `finally`;
the forwarded session stderr stays plain, since the plugin does not own
its severities.

In the quickfix window there is no buffer file and the cursor rests on the
entry's file name. The commands (`:DexterDef`/`Refs`/`Callers` with no NAME)
therefore take both path and name from the entry under the cursor, so a list
can be browsed and its entries' callers asked for. `Ctrl+]` there is the
exception: `'tagfunc'` calls `dexter#Def` with Vim's pattern (or `<cword>`),
never the entry's text — only the path comes from the entry.

A query may block the editor for at most 256 ms. On expiry it cancels as a
miss — an echomsg, never a silent retry as a one-shot — and the session
switches to draining: the stale reply is discarded as it arrives until its
terminator reframes the stream, queries in the meantime fail fast as busy,
and 60 s without the terminator (or a dead job) kills the session for the
next query to respawn. Error replies and dead jobs miss the same way, so the
`'tagfunc'` fallback and the keep-the-old-list behaviour below are untouched;
a `refs`/`callers` miss keeps the previous list and says so, so a mistyped
name does not lose the last one. A clean miss (`ok`, no hits) says nothing of
its own (see "Misses").

Hit text is filled on the Vim side: a loaded buffer answers from
`getbufline()` (the in-memory copy, unsaved edits included), any other file
is `readfile()`d once per distinct file per query. Filling stops at the
256 ms budget; hits past it keep empty text (their coordinates are still
correct). `:DexterInit` is the one remaining one-shot call (`init` via
`systemlist()`); `Highlight()` also rides the session's `highlight` verb,
but completion-driven rather than polled: `BufEnter` sends the verb and
returns, and the cache is applied when the reply lands if that buffer is still
current (and still in the reply's project), otherwise on its next
`BufEnter`. A query issued while a highlight is in flight therefore misses
as busy; on a cold session it may race the startup-refresh highlight and
miss where `BufEnter` once blocked until warm. That race is accepted: a
retry once the session is warm answers normally.

### Misses and the `tagfunc` fallback

`dexter#Def` returns `cmd` entries (`call cursor(l, c)`) so Vim lands exactly
on the recorded line and column. On a miss it can fall back to the search
`[` Ctrl-I offers, run as `:ijump` for the name asked for: it follows the
current file's `#include` chain through `'path'` to the first match — a
library prototype in a header dexter never indexed. The fallback's gates: a
plain-keyword name (`^\k\+$`), a path, and a source buffer — never the
quickfix window, which has no source buffer to search from; a regex
`:tag /pat/` returns the plain miss before any of it. A match in the current
file is a use, not a definition, and stays a miss. Session failures
(timeout, busy, dead job, error reply) echomsg and return the same miss, so
every gate here applies to them unchanged.

Failing that, the miss returns no hit so a plain `'tags'` file can answer —
except when `tagfiles()` is empty, where Vim's fallback raises E433 then
E426 (two errors and a hit-enter prompt). There the miss returns an empty
list (the single E426), and `Def` adds no `echomsg` of its own on a named
miss — session diagnostics still show as they arrive — because at the
default `'cmdheight'` a second line prompts again.

Opening the quickfix window from inside `'tagfunc'` is forbidden (E1299 once
it returns — the open changes window), so with several definitions the list
is filled immediately and the window opens from a `timer_start(0, …)` after
the jump lands, handing focus back to the window the jump landed in. With
`multi_def_qflist` off that timer is never scheduled: the jump lands on the
first definition, no window opens, and the filled list is still there for
`:copen`. The refs/callers and multi-def lists alike are filled as a new
quickfix-stack entry — the previous list is pushed, not replaced — so
`:colder`/`:cnewer` move between a dexter list and the one before it (e.g.
`:make` results).

## Highlight cache (`vim-highlight`)

`dexter vim-highlight [--path PATH]` takes no NAME: it refreshes the index
like every query (the refresh in `src/sync.c` is the only writer) and prints
the absolute path of `ROOT/.dexter/highlight`. An absent marker or a
failed refresh exits 1 before the path is printed. The glue no longer runs
that one-shot: it asks the session's `highlight` verb instead, which
refreshes the same way and replies with the same path percent-encoded. The
file is rewritten
atomically (temp + rename) only when a segment was indexed or removed, the
format was reset, or it is missing; an unchanged refresh leaves its mtime
alone so Vim sees no change. Another project's query never touches it, and
`rm -rf` of `.dexter` removes it too.

The file holds one data line per group, `dexterDefine <names...>`,
`dexterType <names...>` or `dexterConstant <names...>` (full group name
first, single-space separated), for definitions only (`attr == PA_DEF`),
sorted and deduplicated; an empty group is omitted and no names at all makes
a zero-byte file:

| Record kind | Group | Linked to |
| --- | --- | --- |
| `PK_MACRO` | `dexterDefine` | `cDefine` |
| `PK_TYPE` (typedefs, struct/union/enum tags) | `dexterType` | `cType` |
| `PK_ENUM` | `dexterConstant` | `Constant` |

The glue clears those groups before each apply, so a renamed name stops
matching, and links with `hi def link` so Vim's own keywords survive. It
asks on `BufEnter` and, for an in-place reload, on
`FileChangedShellPost` -- a reload (`L` at the changed-file prompt, or
`'autoread'`) fires `BufReadPost`, rebuilds the syntax and so clears
the keywords, but never `BufEnter`; the `BufReadPost` has already
forgotten the recorded mtime/group, so the re-ask re-applies instead of
taking the unchanged-mtime fast path below. It applies the cache on
completion, for C/C++ buffers only, only when `highlight_keywords` is
effective and the file is in a
dexter project (a `.dexter` above it), and only when `getftime()` differs
from `b:dexter_hl_mtime` -- or, when it does not, when the probed group's
items are gone: a scoped `:syntax list` on `b:dexter_hl_group` (the first
of `dexterType`, `dexterDefine`, `dexterConstant` the cache applied
keywords for, recorded at apply time) finds no items, e.g. after an
external `:syntax clear` in the still-loaded buffer, and then it
re-applies despite the unchanged mtime. The completion applies only if
the buffer that asked is still current and still in the cache's project;
otherwise the next `BufEnter` of that buffer re-asks. Repeated
`BufEnter`s while one
highlight is in flight coalesce onto the latest buffer (one verb on the
wire), and a `BufEnter` during a query or a drain is remembered and sent
when that same session's reply terminator lands -- the query's, or the
drained reply's -- freeing it for the retry. A highlight in flight,
coalesced or remembered is lost if the session dies or the drain
deadline kills it before that terminator lands; the next `BufEnter`
re-asks on the respawned session. A veto or a file with no `.dexter` above it spawns
nothing and is silent; in a project with no cache yet the spawn creates it,
and a miss there is likewise silent.

The cache is data, never Ex: the plugin `readfile()`s it, validates the
tokens, and executes only its own constructed `:syntax keyword` commands for
the three dexter groups, so a tampered cache can at worst add keywords to
those groups. The fast path validates a whole group line with one char-class
regex (`[A-Za-z0-9_ ]`), so no `|`, `=`, quote or backslash can reach the Ex
parser; a line it rejects (a non-ASCII keyword, or a tampered one) falls back
to per-token ASCII-identifier filtering, dropping bad tokens rather than the
whole group. `:sandbox` is not part of it -- Vim rejects `:syntax` under E48.

## Ground facts Vim forces

Probed once, relied on ever since. If the smoke suite contradicts one, the
fact went stale — fix the list here in the same change (the E1299 window
rule is stated under "Misses" above, where it bites):

- `systemlist()` (the `init` one-shot) takes no `cwd`, merges stderr
  into stdout, runs a List argument as argv with no shell, reports status in
  `v:shell_error`, and returns `''` rather than `[]` when the command prints
  nothing.
- The session channel runs newline mode (`out_mode: 'nl'`) with stderr
  merged into it (`err_io: 'out'`): `out_cb` receives one line at a time,
  whatever its source, and no `ch_read*` call is ever made — replies are
  assembled in the session dict by the callback itself. Query waiting is a
  poll: `Await` sleeps 5 ms at a time and checks `job_status()` (never a
  closed channel) and the budget between slices; highlight does not poll,
  its reply is completion-driven in the callback. Timers and callbacks fire
  while Vim waits, `:sleep` included, and a `timer_start(0)` scheduled from
  a callback runs after it returns — the deferred highlight apply, like
  `OpenQf`'s quickfix open, relies on that to run `:syntax` outside
  `BufEnter`.
- `:source` runs any Ex command in the sourced text (a bare `call`, a spaced
  `|`), so the highlight cache is `readfile()`-parsed and only constructed
  `:syntax keyword` commands are executed; their tokens are validated to the
  `[A-Za-z0-9_ ]` / identifier char sets so no `|`, `=`, quote or backslash
  reaches the parser.
- A per-list `'quickfixtextfunc'` exists, but the snippet form
  `setqflist(items, 'r', {'quickfixtextfunc': ...})` errors E475 on Vim 9.2
  and rendering happens at draw time, unobservable headless; hit text is
  filled by hand instead (see "How the glue calls the CLI").
- A `'tagfunc'` entry's `cmd` may be any Ex command; returning `v:null`
  falls back to the standard `'tags'` lookup.
- The Vim 9.2 floor: `uri_encode()`/`uri_decode()` need patch 9.1.1669, and
  on 9.1.1652 `'tagfunc'` execution of a `call cursor(...)` cmd dies with
  E488 trailing `;"<TAB>d`; 9.2 is the tested floor.

## Pitfalls, Vim-local

`etc/vim.sh` puts its mappings in `-c` arguments — after the vimrc, so they
fire and `<leader>` follows `'mapleader'`; a mapping made in `--cmd`, before
the vimrc, is listed by `:verbose map` but a terminal never fires it. It
maps both the `<c-\>` notation and the raw byte it stands for, since
terminals differ in which they send for Ctrl-\.

## Tests

`tests/vim-smoke.sh` (the phony `vim-test-main`/`vim-test-slow` targets
behind `vim-test`, part of `make test`) runs the glue in a headless Vim
per shard -- main (the a.c narrative, options and weird path) and slow
(the delayed-session block) -- each over its own fixture tree that ran
`dexter init` once (the shards run concurrently under `make -j`),
pinning the behaviours above (`systemlist()` merging stderr, `tagfunc` `cmd`
coordinates, the miss/error shape, plus the session transport: warm answers,
an external edit, both hit-text paths, the quickfix-stack restore
(`:colder` returns to the previous list's title, `:cnewer` back to the
dexter one), and the slow-session cancel, busy
fail-fast and drain recovery behind a delaying shim, plus the async
highlight pins behind the same shim (`BufEnter` returns before the delayed
reply, the cache then lands with no further `BufEnter`, repeated
`BufEnter`s during the spawn delay coalesce onto the latest buffer, and
a late reply for one project leaves both the buffer switched to and the
proj2 buffer without `dexter_hl_mtime` once the shim's started marker
(written as its delay ends) plus a grace for the greeting/reply
round-trip have passed -- the marker proves the delayed spawn completed,
the grace is margin for its reply to land and be dropped -- its keywords
appearing on return to proj2), plus the
external-clear restore pin (a still-loaded buffer whose dexter groups
were cleared externally re-applies on the next `BufEnter` despite the
unchanged cache mtime), plus the reload-restore pin (an `L` reload of
the still-current buffer re-applies with no `BufEnter`, via
`FileChangedShellPost`), plus the planted-cache pin (a pipe-injection line
runs nothing -- a marker file stays absent -- while a valid line applies and
a non-ASCII token is dropped but its group's ASCII names still apply), plus
`:DexterInit` over
fresh trees: bare refusal, explicit DIRs (`'.'` and a relative escaped
name), already-initialized and the failure path, plus the option
toggles: tagfunc/highlight vetoes, master-off
with commands live, `multi_def_qflist` off (the multi-def jump lands on the
first definition, no quickfix window opens, the list is still filled),
bool/number/string forms, `v:null` revert, the silent
no-`.dexter` guard (a counting shim proves nothing spawned), a
percent-coded path round-trip (space, UTF-8 and a literal `%41` in the
directory name), and a second headless run proving `User DexterSetup`
fires at plugin load). Without `vim`
it prints one note and
exits 0. `etc/vim.sh FILE` runs the same glue by hand on a real file with
this checkout's own `./dexter` (building it if needed) and the old cscope
setup's two keys.
