#!/bin/sh
# Run Vim with the plugin from etc/vim on the runtimepath and g:dexter_cmd at
# this checkout's own ./dexter, so the glue can be tried on a real file without
# installing either: `etc/vim.sh src/query.c`. Arguments pass through, and
# 'loadplugins' plus filetype detection are forced so the plugin also works
# when the wrapper is handed -u NONE.
#
# The keys are IDEA.md's, the ones the old cscope setup had (<c-\>a assigned
# nothing then and `dexter assign` is not in the CLI yet); the definition keeps
# Ctrl+], through 'tagfunc'. Vim 9.2 reads `<c-\>` as the Ctrl-Bslash key the
# kitty or modifyOtherKeys protocol reports, which a plain terminal does not
# send: it sends the raw byte, which does not reach the notation's mapping, so
# both forms are mapped.
#
# The mappings come after the vimrc, with -c: Vim lists a mapping made in --cmd
# but never fires it in a terminal, so --cmd carries only what the plugin needs
# before it loads. -c also lets <Leader> follow a 'mapleader' set by the vimrc.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
make -s -C "$root" dexter

cbs=$(printf '\034')

exec vim --cmd "set runtimepath^=$here/vim" \
	--cmd "let g:dexter_cmd='$root/dexter'" \
	--cmd 'set loadplugins | filetype on' \
	-c 'nnoremap <silent> <c-\>s <Plug>(dexter-refs)|nnoremap <silent> <c-\>c <Plug>(dexter-callers)' \
	-c "nnoremap <silent> ${cbs}s <Plug>(dexter-refs)|nnoremap <silent> ${cbs}c <Plug>(dexter-callers)" \
	"$@"
