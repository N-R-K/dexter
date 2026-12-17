vim9script
# refuse other Vims loudly at load instead of dying mid-parse in the
# autoload (9.2 is the tested floor; see "Ground facts" in the docs)
if v:version < 902
  echohl ErrorMsg
  echomsg 'dexter: requires Vim 9.2 or later'
  echohl None
  finish
endif
# dexter: commands and <Plug> mappings only. No key is mapped by default;
# the surface is documented in editors/vim/doc/dexter.txt (:help dexter).
# Every function lives in autoload/, so loading this file costs nothing.
if exists('g:loaded_dexter')
  finish
endif
g:loaded_dexter = 1

# options go through g:DexterOptionsSet() below; see :help dexter-options

# calling it loads the autoload on first use
def g:DexterOptionsSet(opts: dict<any>)
  dexter#OptionsSet(opts)
enddef

command! -nargs=? DexterDef dexter#DefCmd(<q-args>)
command! -nargs=? DexterRefs dexter#Refs(<q-args>)
command! -nargs=? DexterCallers dexter#Callers(<q-args>)
command! -nargs=? DexterAssign dexter#Assign(<q-args>)
command! -nargs=? -complete=dir DexterInit dexter#Init(<q-args>)

nnoremap <silent> <Plug>(dexter-def) <C-]>
nnoremap <silent> <Plug>(dexter-refs) <Cmd>DexterRefs<CR>
nnoremap <silent> <Plug>(dexter-callers) <Cmd>DexterCallers<CR>
nnoremap <silent> <Plug>(dexter-assign) <Cmd>DexterAssign<CR>

augroup dexter
  autocmd!
  # a reload rebuilds the syntax, so forget the recorded highlight state
  # and let BufEnter apply the keywords again
  autocmd BufReadPost *.c,*.h,*.cc,*.cpp,*.cxx,*.hh,*.hpp,*.hxx if dexter#Enabled('highlight_keywords') | unlet! b:dexter_hl_mtime b:dexter_hl_group | endif
  # apply the cached macro/type/enum keywords when a C/C++ buffer is entered:
  # the query refreshes them itself, and the miss is silent until `dexter init`;
  # the highlight_keywords gate and the .dexter guard live in Highlight()
  autocmd BufEnter *.c,*.h,*.cc,*.cpp,*.cxx,*.hh,*.hpp,*.hxx dexter#Highlight()
  # an in-place reload (L at the changed-file prompt, or 'autoread') fires
  # BufReadPost and rebuilds the syntax, clearing the keywords, but never
  # BufEnter; FileChangedShellPost lands after that rebuild, so ask again
  autocmd FileChangedShellPost *.c,*.h,*.cc,*.cpp,*.cxx,*.hh,*.hpp,*.hxx dexter#Highlight()
  # the string form resolves the autoload function on first use
  autocmd FileType c,cpp if dexter#Enabled('bind_tagfunc') | setlocal tagfunc=dexter#Def | endif
  # the quickfix window has no file of its own: its entries name theirs, so a
  # definition can be asked for from the list as well as from a source buffer
  autocmd FileType qf if dexter#Enabled('bind_tagfunc') | setlocal tagfunc=dexter#Def | endif
  # tell every live session to quit on exit; StopAll also kills as the
  # no-wait fallback, since Vim is leaving regardless
  autocmd VimLeavePre * dexter#StopAll()
augroup END

# let auto-loaded installs (e.g. packadd from a plugin manager) set options
# once the plugin is in: fire only if a User DexterSetup autocmd exists
if exists('#User#DexterSetup')
  doautocmd User DexterSetup
endif
