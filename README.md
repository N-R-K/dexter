# Dexter

Dexter is a code indexer that uses [tree-sitter][] for parsing.
Comes with a vim plugin (the primary use-case). Queries support jump to
definition, show all references, assignments and call sites. The vim
plugin is also capable of highlighting types, macros and constants
providing a richer semantic syntax highlighting.

Dexter supports auto-refreshing the index on query, a long-lived session
to do incremental reindexing of only the files that changed, including
an in-memory cache to avoid unnecessary disk IO. Fast, multi-threaded by
default. `git` aware, avoids indexing ignored files.

Currently only supports C and C++.

## Quickstart

Index a project once (after [installing](#installation)), then navigate
in vim or from a terminal:

```console
$ dexter init ~/src/dexter
indexed src/core.c
...
files=15 indexed=15 skipped=0 removed=0 errors=0
```

The index is saved inside a `.dexter/` directory created in the project root.
Consider adding it in your global gitignore.

```vim
" …or from inside vim, with the project root as the argument:
:DexterInit ~/src/dexter
```

Open any C/C++ file under the indexed root in vim and press `Ctrl+]` on a
symbol, or use `:DexterRefs`, `:DexterAssign` and `:DexterCallers`. No
further setup: queries auto-refresh the index when sources change.

Nothing is mapped by default except `Ctrl+]` (via `'tagfunc'`), so bind
refs, assign and callers yourself with the `<Plug>` mappings:

```vim
nmap <leader>r <Plug>(dexter-refs)
nmap <leader>c <Plug>(dexter-callers)
nmap <leader>a <Plug>(dexter-assign)
```

The ambient behaviours, `Ctrl+]` riding `'tagfunc'` and keyword
highlighting on buffer enter, are on by default but can be turned off,
all of them or one at a time:

```vim
call g:DexterOptionsSet({'enable_defaults': 0})  " all ambient behaviour off
call g:DexterOptionsSet({'bind_tagfunc': 0})     " only Ctrl-] back to stock tags
```

The plugin must be loaded before calls to `g:DexterOptionsSet`.
`packadd dexter` first, or use the `User DexterSetup` autocmd.
See `:help dexter-options` for all the knobs.

## Dependencies

- a C11 compiler and `make`
- POSIX platform with `inotify` support
- `libtree-sitter` development files (headers and library, found via
  `pkg-config` at build time)
- C and C++ grammars (`libtree-sitter-c` and `libtree-sitter-cpp`) discoverable
  by the runtime linker: the grammars are loaded at runtime, not linked in, and
  a missing grammar skips its language (loudly) unless it is the
  only one needed, which fails indexing
- `git` (optional): inside a git repository dexter discovers sources with
  `git ls-files`, otherwise it walks the filesystem
- vim 9.2 or later, for the vim plugin.

## Building

```console
$ make
```

Options follow the usual variables: `PREFIX` (default `/usr/local`),
`DESTDIR` for staged installs, `CC`/`CFLAGS`/`LDFLAGS`.

## Installation

Build and install the CLI:

```console
$ make
$ make install   # binary + manpage, under $PREFIX
```

Installing the vim plugin using vim's default package location:

```
$ make install-vim VIM_INSTALL_DIR="$HOME/.vim/pack/dexter/start/dexter"
```

In vim, run `:helptags` on the installed `doc/` directory once so `:help dexter`
works:

```vim
:helptags ~/.vim/pack/dexter/start/dexter/doc
```

Alternatively, use [vim-plug][] to manage both the plugin and CLI (assumes
`~/.local/bin` is in `$PATH`):

```vim
Plug 'N-R-K/dexter', { 'rtp': 'editors/vim', 'do': 'make PREFIX=$HOME/.local install' }
```

## Documentation

- `man dexter`: full CLI reference.
- `:help dexter`: full vim plugin reference.

## Benchmarks

Against cscope 15.9 on [prospero][] (commit `3c751a5`, 242 C/C++ files),
using `DEXTER_NTHREADS=8`:

| Row | dexter | cscope 15.9 |
| --- | --- | --- |
| Cold init/build, wall time (index size) | 0.80 s (15 MB) | 1.38 s (30 MB) |
| Session `def Arena` | 0.14 ms (11 hits) | 0.17 ms (19 hits) |
| Session `refs Arena` | 3.6 ms (6,117 hits) | 11.5 ms (5,892 hits) |
| Session `callers os_oom` | 0.31 ms (14 hits) | 0.054 ms (14 hits) |
| Edit → `def` of a new symbol (33 KB file) | 23 ms | stale in the live session (0 hits); rebuild 1.39 s |

Dexter is either faster or competitive in every case here, with the added
benefit of incremental indexing and auto-refresh, which avoids stale
queries and unnecessary full index rebuilds when only a handful of files
changed.

## License

Unlicense: see [UNLICENSE](UNLICENSE). Public-domain software: copy,
modify, publish, and distribute, with or without attribution.


[tree-sitter]: https://tree-sitter.github.io/tree-sitter/
[vim-plug]: https://github.com/junegunn/vim-plug
[prospero]: https://github.com/skeeto/prospero
