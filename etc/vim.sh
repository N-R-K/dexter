#!/bin/sh
# Run Vim with the plugin from editors/vim on the runtimepath and the executable
# option at this checkout's own ./dexter, so the glue can be tried on a real file without
# installing either: `etc/vim.sh src/query.c`. Arguments pass through, and
# 'loadplugins' plus filetype detection are forced so the plugin also works
# when the wrapper is handed -u NONE.
#
# The keys are the old cscope setup's: <c-\>s and <c-\>c for refs and
# callers, <c-\>a (cscope's assign key) for assign; the definition keeps
# Ctrl+], through 'tagfunc'. Vim 9.2 reads `<c-\>` as the Ctrl-Bslash key the
# kitty or modifyOtherKeys protocol reports, which a plain terminal does not
# send: it sends the raw byte, which does not reach the notation's mapping, so
# both forms are mapped.
#
# The executable is set in --cmd, right after the runtimepath: the first
# file's BufEnter fires before any -c runs, so a -c setter would be too late
# for it. The mappings come after the vimrc, with -c: Vim lists a mapping made
# in --cmd but never fires it in a terminal, and -c lets <Leader> follow a
# 'mapleader' set by the vimrc.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
make -s -C "$root" dexter

cbs=$(printf '\034')

exec vim --cmd "set runtimepath^=$root/editors/vim" \
	--cmd "call dexter#OptionsSet({'executable': '$root/dexter'})" \
	--cmd 'set loadplugins | filetype on' \
	-c 'nnoremap <silent> <c-\>s <Plug>(dexter-refs)|nnoremap <silent> <c-\>c <Plug>(dexter-callers)|nnoremap <silent> <c-\>a <Plug>(dexter-assign)' \
	-c "nnoremap <silent> ${cbs}s <Plug>(dexter-refs)|nnoremap <silent> ${cbs}c <Plug>(dexter-callers)|nnoremap <silent> ${cbs}a <Plug>(dexter-assign)" \
	"$@"
