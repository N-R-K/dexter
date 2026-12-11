vim9script
# dexter: the navigation glue. Nothing here is loaded until a command, a <Plug>
# mapping or 'tagfunc' calls it, so Vim's startup pays nothing for it. A query
# passes the buffer's file as --path so dexter can walk up from it to `.dexter`.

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

# the cursor as LINE:COL in byte coordinates, matching the stored records:
# dexter resolves a name under the cursor to its scoped definition with it
def At(): string
  return line('.') .. ':' .. col('.')
enddef

# build a command. The buffer's file rides along as --path, so dexter finds the
# nearest `.dexter` above it whatever Vim's cwd is.
def Argv(args: list<string>, path: string): list<string>
  var cmd = [Cmd(), args[0]]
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

# run dexter; return stdout and the exit status. Every query refreshes the index
# itself before it answers, so a source edit needs no save hook here.
def Run(args: list<string>, path: string): dict<any>
  if !executable(Cmd())
    echomsg 'dexter: not found (g:dexter_cmd)'
    return {out: [], status: 127}
  endif
  if path == ''
    echomsg 'dexter: no file to find the index from'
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

# macros, types and enum constants, from the file the query refreshes; source
# only when the cached file changed. A miss is silent: no index yet means the
# user has not run `dexter init`.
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

# what a miss returns: v:null lets a plain 'tags' file answer, but with no
# tags file Vim raises E433 and then E426 -- two errors and a hit-enter
# prompt on Ctrl+]. An empty list there is the single E426, and no echomsg
# rides on a named miss either: over the E426 it is the second line that
# prompts at the default 'cmdheight'
def NoHit(): any
  return empty(tagfiles()) ? [] : null
enddef


# open the quickfix window, then hand the focus back to the window the
# jump landed in: 'copen' leaves the cursor in the quickfix window, and
# the definition just jumped to is where the cursor belongs
def OpenQf(win: number)
  copen
  call win_gotoid(win)
enddef

# the 'tagfunc' for Ctrl+]: a miss falls back to `[` Ctrl-I below -- a
# library prototype sits in a header the index never saw -- and then to a
# plain 'tags' file when there is one (NoHit); a `:tag /pattern` regex
# search is ctags' job, so that falls through untouched as well.
export def Def(pattern: string, flags: string, info: dict<any>): any
  if flags =~# 'r'
    return NoHit()
  endif
  var name = pattern == '' ? expand('<cword>') : pattern
  if name == ''
    echomsg 'dexter: no name under the cursor'
    return NoHit()
  endif
  # a tagfunc in the quickfix window has no file of its own: the entry under the
  # cursor names one
  var buf = &buftype == 'quickfix' ? '' : get(info, 'buf_ffname', '')
  var path = buf != '' ? fnamemodify(buf, ':p') : File()
  # only a name taken from the cursor in a source buffer carries its location:
  # Ctrl+] passes the word as the pattern with a 'c' flag, a `:tag NAME`
  # pattern and the quickfix window have none to give
  var args = ['def', name]
  if (pattern == '' || flags =~# 'c') && &buftype !=# 'quickfix'
    args = ['def', '--at', At(), name]
  endif
  var hits = Hits(Run(args, path).out)
  var items: list<dict<any>> = []
  for h in hits
    items->add({name: name, filename: h.filename, kind: 'd',
      cmd: 'call cursor(' .. h.lnum .. ', ' .. h.col .. ')'})
  endfor
  if len(items) > 1
    # several definitions: Vim lands on the first as usual, and the rest
    # open in the quickfix list too. The list is filled here, but opening
    # its window changes window, which 'tagfunc' forbids (E1299 once it
    # returns), so the open waits for a 0ms timer and runs after the jump
    # has landed. taglist() and completion never reach here: their 'r'
    # flag returned NoHit above.
    setqflist([], 'r', {items: hits, title: 'dexter def ' .. name})
    var win = win_getid()
    timer_start(0, (_) => OpenQf(win))
  endif
  if empty(items)
    # the fallback is `[` Ctrl-I itself, run as :ijump so the name is the
    # one asked for rather than the word under the cursor: save the buffer
    # and view, run it, and return where it lands -- unless that is this
    # file, where a match is a use, not a definition, and stays a miss.
    # The search throws on a miss and on opening a file from an uneditable
    # buffer (E37 with 'nohidden'); either way the miss stands, never an
    # error out of the tagfunc. The quickfix window has no source buffer
    # to search from, so it keeps the plain miss.
    if name =~# '^\k\+$' && path != '' && &buftype !=# 'quickfix'
      var savebuf = bufnr('%')
      var saveview = winsaveview()
      try
        execute 'ijump /\C\<' .. escape(name, '/\') .. '\>/'
      catch
        try
          execute 'buffer ' .. savebuf
          call winrestview(saveview)
        catch
        endtry
        return NoHit()
      endtry
      var landed = expand('%:p')
      var at = [line('.'), col('.')]
      try
        execute 'buffer ' .. savebuf
        call winrestview(saveview)
      catch
      endtry
      if landed !=# '' && landed !=# path
        items->add({name: name, filename: landed, kind: 'd',
          cmd: 'call cursor(' .. at[0] .. ', ' .. at[1] .. ')'})
        return items
      endif
    endif
    return NoHit()
  endif
  return items
enddef

# :DexterRefs and :DexterCallers: the hits are the quickfix list. With no hits
# the previous list stays, so a mistyped name does not lose the last one.
def Qf(cmd: string, name: string)
  var from_word = name == ''
  var n = from_word ? Word() : name
  if n == ''
    echomsg 'dexter: no name under the cursor'
    return
  endif
  # refs from the word under the cursor resolve by location; callers and a
  # name typed in the quickfix window stay name-wide
  var args = [cmd, n]
  if from_word && cmd == 'refs' && &buftype !=# 'quickfix'
    args = [cmd, '--at', At(), n]
  endif
  var hits = Hits(Run(args, File()).out)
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
