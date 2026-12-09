vim9script
# dexter: the navigation glue. Nothing here is loaded until a command, a <Plug>
# mapping or 'tagfunc' calls it, so Vim's startup pays nothing for it. A query
# passes the buffer's file as --path so dexter can walk up from it to the index.

def Cmd(): string
  return get(g:, 'dexter_cmd', 'dexter')
enddef

# the file a query belongs to: the current buffer, or the quickfix entry under
# the cursor when the query is typed in the quickfix window, which has no file
# of its own
def File(): string
  var entries = getqflist()
  if &buftype == 'quickfix' && line('.') <= len(entries)
    var name = bufname(entries[line('.') - 1].bufnr)
    return name == '' ? '' : fnamemodify(name, ':p')
  endif
  return expand('%:p')
enddef

# build a command. --root (g:dexter_root) overrides --path on the dexter side.
def Argv(args: list<string>, path: string): list<string>
  var cmd = [Cmd(), args[0]]
  var root = get(g:, 'dexter_root', '')
  if root != ''
    cmd += ['--root', root]
  endif
  if path != ''
    cmd += ['--path', path]
  endif
  return cmd + args[1 :]
enddef

# the name a query runs on when none is given: the word under the cursor, or in
# the quickfix window the name of the entry under it, since the cursor there
# rests on the entry's file name and not on the listed line. The recorded column
# is 1-based and points at the name in that line
def Word(): string
  var entries = getqflist()
  var i = line('.') - 1
  if &buftype == 'quickfix' && i >= 0 && i < len(entries)
    return matchstr(strpart(entries[i].text, entries[i].col - 1), '^\k\+')
  endif
  return expand('<cword>')
enddef

# run dexter; return stdout and the exit status
def Run(args: list<string>, path: string): dict<any>
  if !executable(Cmd())
    echomsg 'dexter: not found (g:dexter_cmd)'
    return {out: [], status: 127}
  endif
  if path == ''
    echomsg 'dexter: no file to locate the root from'
    return {out: [], status: 127}
  endif
  var out: any = systemlist(Argv(args, path))
  if empty(out)  # silence is an empty string here, not an empty list
    out = []
  endif
  return {out: out, status: v:shell_error}
enddef

# a hit is `<abs path>:<line>:<col>: <text>`, 1-based. Anything else is a dexter
# diagnostic, since systemlist() hands us stderr merged into stdout: keeping
# them out of the quickfix list is why entries are built by hand, not with 'efm'.
def Hits(lines: list<string>): list<dict<any>>
  var items: list<dict<any>> = []
  for line in lines
    var m = matchlist(line, '^\(.\{-}\):\(\d\+\):\(\d\+\): \(.*\)$')
    if empty(m)
      echomsg line
    else
      items->add({filename: m[1], lnum: str2nr(m[2]), col: str2nr(m[3]),
        text: m[4], valid: 1})
    endif
  endfor
  return items
enddef

# the foreground sync of a query; `-q` is silent on success
def Sync(path: string)
  if path == '' || !executable(Cmd())
    return
  endif
  var root = get(g:, 'dexter_root', '')
  echomsg 'dexter: indexing ' .. (root == '' ? path : root)
  for line in Run(['sync', '-q'], path).out
    echomsg line
  endfor
enddef

# a project with no index exits 1 (no index for ROOT), so the first query in a
# fresh checkout syncs once and asks again
def Query(args: list<string>, path: string): dict<any>
  var r = Run(args, path)
  if r.status == 1 && get(g:, 'dexter_sync', 1)
    Sync(path)
    r = Run(args, path)
  endif
  return r
enddef

# BufWritePost: index in the background and forget it. The current buffer is the
# file just written, so no argument is needed and no output is read.
export def SyncBg()
  if !get(g:, 'dexter_sync', 1) || !executable(Cmd())
    return
  endif
  var path = expand('%:p')
  if path == ''
    return
  endif
  job_start(Argv(['sync', '-q'], path), {out_io: 'null', err_io: 'null'})
enddef

# macros, types and enum constants, from the file dexter sync writes; source
# only when the cached file changed. A miss is silent: no index yet means the
# first save or query will build it.
export def Highlight()
  var path = expand('%:p')
  if path == '' || !executable(Cmd()) || !exists('g:syntax_on')
    return
  endif
  var r = Run(['vim-highlight'], path)
  if r.status != 0 || empty(r.out)
    return
  endif
  var file = r.out[0]
  var ftime = getftime(file)
  if ftime < 0 || get(b:, 'dexter_hl_mtime', -1) == ftime
    return
  endif
  # clear first so a name that left the index stops matching; link to the C
  # groups rather than writing to them, which also holds Vim's own keywords
  silent! syntax clear dexterDefine dexterType dexterConstant
  hi def link dexterDefine cDefine
  hi def link dexterType cType
  hi def link dexterConstant Constant
  execute 'source ' .. fnameescape(file)
  b:dexter_hl_mtime = ftime
enddef

# :DexterSync
export def SyncHere()
  var path = File()
  if path == ''
    echomsg 'dexter: no file to locate the root from'
    return
  endif
  Sync(path)
enddef

# :DexterDef goes through 'tagfunc' as Ctrl+] does, so Vim opens the file the
# definition is in; an empty NAME would make `:tag` pop the tag stack, so the
# word under the cursor is spelled out here
export def DefCmd(name: string)
  var n = name == '' ? Word() : name
  if n == ''
    echomsg 'dexter: no name under the cursor'
    return
  endif
  execute 'tag ' .. fnameescape(n)
enddef

# the 'tagfunc' for Ctrl+]: null or no hit means "no definition",
# which lets a plain 'tags' file answer instead; a `:tag /pattern` regex search
# is ctags' job, so that falls through untouched.
export def Def(pattern: string, flags: string, info: dict<any>): any
  if flags =~# 'r'
    return null
  endif
  var name = pattern == '' ? expand('<cword>') : pattern
  if name == ''
    echomsg 'dexter: no name under the cursor'
    return null
  endif
  # a tagfunc in the quickfix window has no file of its own: the entry under the
  # cursor names one
  var buf = &buftype == 'quickfix' ? '' : get(info, 'buf_ffname', '')
  var path = buf != '' ? fnamemodify(buf, ':p') : File()
  var items: list<dict<any>> = []
  for h in Hits(Query(['def', name], path).out)
    items->add({name: name, filename: h.filename, kind: 'd',
      cmd: 'call cursor(' .. h.lnum .. ', ' .. h.col .. ')'})
  endfor
  if empty(items)
    echomsg 'dexter: no definition for ' .. name
    return null
  endif
  return items
enddef

# :DexterRefs and :DexterCallers: the hits are the quickfix list. With no hits
# the previous list stays, so a mistyped name does not lose the last one.
def Qf(cmd: string, name: string)
  var n = name == '' ? Word() : name
  if n == ''
    echomsg 'dexter: no name under the cursor'
    return
  endif
  var hits = Hits(Query([cmd, n], File()).out)
  if empty(hits)
    echomsg 'dexter: no hits for ' .. n
    return
  endif
  setqflist([], 'r', {items: hits, title: 'dexter ' .. cmd .. ' ' .. n})
  copen
  echomsg 'dexter: ' .. len(hits) .. ' hits for ' .. n
enddef

export def Refs(name: string)
  Qf('refs', name)
enddef

export def Callers(name: string)
  Qf('callers', name)
enddef
