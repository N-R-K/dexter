vim9script
# dexter: commands and <Plug> mappings only. No key is mapped by default;
# the surface is documented in docs/vim-plugin.md in the dexter tree. Every
# function lives in autoload/, so loading this file costs nothing.
if exists('g:loaded_dexter')
  finish
endif
g:loaded_dexter = 1

if !exists('g:dexter_cmd')
  g:dexter_cmd = 'dexter'
endif

command! -nargs=? DexterDef dexter#DefCmd(<q-args>)
command! -nargs=? DexterRefs dexter#Refs(<q-args>)
command! -nargs=? DexterCallers dexter#Callers(<q-args>)
command! -nargs=? DexterInit dexter#Init(<q-args>)

nnoremap <silent> <Plug>(dexter-def) <C-]>
nnoremap <silent> <Plug>(dexter-refs) <Cmd>DexterRefs<CR>
nnoremap <silent> <Plug>(dexter-callers) <Cmd>DexterCallers<CR>

augroup dexter
  autocmd!
  # a reload rebuilds the syntax, so forget the mtime and let BufEnter source
  # the keywords again
  autocmd BufReadPost *.c,*.h,*.cc,*.cpp,*.cxx,*.hh,*.hpp,*.hxx unlet! b:dexter_hl_mtime
  # source the cached macro/type/enum keywords when a C/C++ buffer is entered:
  # the query refreshes them itself, and the miss is silent until `dexter init`
  autocmd BufEnter *.c,*.h,*.cc,*.cpp,*.cxx,*.hh,*.hpp,*.hxx dexter#Highlight()
  # the string form resolves the autoload function on first use
  autocmd FileType c,cpp setlocal tagfunc=dexter#Def
  # the quickfix window has no file of its own: its entries name theirs, so a
  # definition can be asked for from the list as well as from a source buffer
  autocmd FileType qf setlocal tagfunc=dexter#Def
  # tell every live session to quit on exit; StopAll also kills as the
  # no-wait fallback, since Vim is leaving regardless
  autocmd VimLeavePre * dexter#StopAll()
augroup END
