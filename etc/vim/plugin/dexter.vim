vim9script
# dexter: commands and <Plug> mappings only. No key is mapped by default: see
# :help dexter for the example mappings. Every function lives in autoload/, so
# loading this file costs nothing.
if exists('g:loaded_dexter')
  finish
endif
g:loaded_dexter = 1

if !exists('g:dexter_cmd')
  g:dexter_cmd = 'dexter'
endif
if !exists('g:dexter_sync')
  g:dexter_sync = 1
endif
if !exists('g:dexter_root')
  g:dexter_root = ''
endif

command! -nargs=? DexterDef dexter#DefCmd(<q-args>)
command! -nargs=? DexterRefs dexter#Refs(<q-args>)
command! -nargs=? DexterCallers dexter#Callers(<q-args>)
command! -nargs=0 DexterSync dexter#SyncHere()

nnoremap <silent> <Plug>(dexter-def) <C-]>
nnoremap <silent> <Plug>(dexter-refs) <Cmd>DexterRefs<CR>
nnoremap <silent> <Plug>(dexter-callers) <Cmd>DexterCallers<CR>

augroup dexter
  autocmd!
  if get(g:, 'dexter_sync', 1)
    autocmd BufWritePost *.c,*.h,*.cc,*.cpp,*.cxx,*.hh,*.hpp,*.hxx dexter#SyncBg()
  endif
  # a reload rebuilds the syntax, so forget the mtime and let BufEnter source
  # the keywords again
  autocmd BufReadPost *.c,*.h,*.cc,*.cpp,*.cxx,*.hh,*.hpp,*.hxx unlet! b:dexter_hl_mtime
  # source the cached macro/type/enum keywords when a C/C++ buffer is entered;
  # independent of g:dexter_sync, and silent until an index exists
  autocmd BufEnter *.c,*.h,*.cc,*.cpp,*.cxx,*.hh,*.hpp,*.hxx dexter#Highlight()
  # the string form resolves the autoload function on first use
  autocmd FileType c,cpp setlocal tagfunc=dexter#Def
  # the quickfix window has no file of its own: its entries name theirs, so a
  # definition can be asked for from the list as well as from a source buffer
  autocmd FileType qf setlocal tagfunc=dexter#Def
augroup END
