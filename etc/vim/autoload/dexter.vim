vim9script
# dexter: the navigation glue. Nothing here is loaded until a command, a <Plug>
# mapping or 'tagfunc' calls it, so Vim's startup pays nothing for it. Every
# call runs with the process cwd at the buffer's directory, so dexter's own
# root walk-up finds the index `dexter sync` built, wherever Vim was started.

def Cmd(): string
  return get(g:, 'dexter_cmd', 'dexter')
enddef

# the directory dexter resolves the project root from
def Dir(path: string): string
  return path == '' ? '' : fnamemodify(path, ':h')
enddef

# dexter takes --root after the command; empty leaves its own walk-up from the
# process cwd alone, which is the root `dexter sync` itself used
def Argv(args: list<string>): list<string>
  var root = get(g:, 'dexter_root', '')
  return root == '' ? [Cmd()] + args : [Cmd(), args[0], '--root', root] + args[1 :]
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

# the file a query belongs to: the current buffer, or the quickfix entry under
# the cursor when the query is typed in the quickfix window, which has no
# directory of its own
def File(): string
  var entries = getqflist()
  if &buftype == 'quickfix' && line('.') <= len(entries)
    return bufname(entries[line('.') - 1].bufnr)
  endif
  return expand('%:p')
enddef

# run dexter in `dir`, return stdout and the exit status. The cwd is
# window-local and restored, so a tagfunc leaves the user where he was.
def Run(args: list<string>, dir: string): dict<any>
  if !executable(Cmd())
    echomsg 'dexter: not found (g:dexter_cmd)'
    return {out: [], status: 127}
  endif
  if dir == ''
    echomsg 'dexter: no file to locate the root from'
    return {out: [], status: 127}
  endif
  if !isdirectory(dir)  # a buffer whose directory is gone: :lcd would throw
    echomsg 'dexter: no such directory: ' .. dir
    return {out: [], status: 127}
  endif
  var here = getcwd()
  try
    execute 'lcd ' .. fnameescape(dir)
    var out: any = systemlist(Argv(args))
    if empty(out)  # silence is an empty string here, not an empty list
      out = []
    endif
    return {out: out, status: v:shell_error}
  finally
    execute 'lcd ' .. fnameescape(here)
  endtry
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
def Sync(dir: string)
  if dir == '' || !executable(Cmd())
    return
  endif
  var root = get(g:, 'dexter_root', '')
  echomsg 'dexter: indexing ' .. (root == '' ? dir : root)
  for line in Run(['sync', '-q'], dir).out
    echomsg line
  endfor
enddef

# a project with no index exits 1 (no index for ROOT), so the first query in a
# fresh checkout syncs once and asks again
def Query(args: list<string>, dir: string): dict<any>
  var r = Run(args, dir)
  if r.status == 1 && get(g:, 'dexter_sync', 1)
    Sync(dir)
    r = Run(args, dir)
  endif
  return r
enddef

# BufWritePost: index in the background and forget it. The current buffer is the
# file just written, so no argument is needed and no output is read.
export def SyncBg()
  if !get(g:, 'dexter_sync', 1) || !executable(Cmd())
    return
  endif
  var dir = Dir(expand('%:p'))
  if dir != '' && isdirectory(dir)
    job_start(Argv(['sync', '-q']), {cwd: dir, out_io: 'null', err_io: 'null'})
  endif
enddef

# :DexterSync
export def SyncHere()
  var dir = Dir(File())
  if dir == ''
    echomsg 'dexter: no file to locate the root from'
    return
  endif
  Sync(dir)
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
  var dir = Dir(buf != '' ? buf : File())
  var items: list<dict<any>> = []
  for h in Hits(Query(['def', name], dir).out)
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
  var hits = Hits(Query([cmd, n], Dir(File())).out)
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
