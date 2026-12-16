# Dexter: Treesitter Based Code Indexer

Dexter is a code indexer using [tree-sitter][] for parsing.
Comes with a vim plugin (the primary use-case). Queries support jump
to definition, show all references, and call sites. The vim plugin is
also capable of highlighting types, macros and constants providing a
richer semantic syntax highlighting.

Dexter supports auto-refreshing the index on query, a long-lived session
to do incremental reindexing of only the files that changed, including
an in-memory cache to avoid unnecessary disk IO. Fast and multi-threaded by
default. `git` aware, avoids indexing ignored files.

Currently only supports C and C++.

## Quickstart

Index a project once (after [installing](#installation)), then navigate
in Vim or from a terminal:

```console
$ dexter init ~/src/dexter
indexed src/core.c
...
files=15 indexed=15 skipped=0 removed=0 errors=0
```

The index is saved inside a `.dexter/` directory created in the project root.
Consider adding it in your global gitignore.

```vim
" …or from inside Vim, with the project root as the argument:
:DexterInit ~/src/dexter
```

Open any C/C++ file under the indexed root in Vim and press `Ctrl+]` on a
symbol, or use `:DexterRefs` / `:DexterCallers`. No further setup: queries
auto-refresh the index when sources change.

Nothing is mapped by default except `Ctrl+]` (via `'tagfunc'`), so bind
refs and callers yourself with the `<Plug>` mappings:

```vim
nmap <leader>r <Plug>(dexter-refs)
nmap <leader>c <Plug>(dexter-callers)
```

The ambient behaviours, `Ctrl+]` riding `'tagfunc'` and keyword
highlighting on buffer enter, are on by default but can be turned off,
all of them or one at a time:

```vim
" The plugin must be loaded before this call. Interactively it
" already is; in vimrc, packadd dexter first, or use the
" User DexterSetup autocmd (see :help dexter-options):
call g:DexterOptionsSet({'enable_defaults': 0})  " all ambient behaviour off
call g:DexterOptionsSet({'bind_tagfunc': 0})     " only Ctrl-] back to stock tags
```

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
- Vim 9.2 or later, for the vim plugin.

## Building

```console
$ make
```

Options follow the usual variables: `PREFIX` (default `/usr/local`),
`DESTDIR` for staged installs, `CC`/`CFLAGS`/`LDFLAGS`.

## Installation

Build, then install both steps: the Vim plugin is a separate, explicit
install by design:

```console
$ make
$ make install   # binary + manpage, under $PREFIX
$ make install-vim VIM_INSTALL_DIR="$HOME/.config/vim/pack/dexter/start/dexter"
```

`make install-vim` refuses to run without `VIM_INSTALL_DIR`: there is no
default Vim package directory. It installs `plugin/`, `autoload/`, and
`doc/`. In Vim, run `:helptags` on the installed `doc/` directory once so
`:help dexter` works:

```vim
:helptags ~/.config/vim/pack/dexter/start/dexter/doc
```

## Documentation

- `man dexter`: full CLI reference.
- `:help dexter`: full Vim plugin reference.

## License

Unlicense: see [UNLICENSE](UNLICENSE). Public-domain software: copy,
modify, publish, and distribute, with or without attribution.


[tree-sitter]: https://tree-sitter.github.io/tree-sitter/
