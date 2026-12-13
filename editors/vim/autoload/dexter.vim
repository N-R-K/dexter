vim9script
# dexter: the navigation glue. Nothing here is loaded until a command, a <Plug>
# mapping or 'tagfunc' calls it, so Vim's startup pays nothing for it. Queries
# go to a long-lived `dexter session` per project root (SessionQuery below);
# only :DexterInit stays a one-shot command.

# the options store: empty means unset, and a key is present only when set,
# so Enabled() can fall back to enable_defaults for absent keys (tri-state
# inherit) -- never materialize defaults here
export var options: dict<any> = {}

export def OptionsSet(opts: dict<any>)
  for [k, v] in opts->items()
    if v == null
      if has_key(options, k)
        remove(options, k)
      endif
    else
      options[k] = v
    endif
  endfor
enddef

export def Enabled(feature: string): bool
  var v: any = get(options, feature, get(options, 'enable_defaults', true))
  if type(v) == v:t_bool
    return v
  endif
  if type(v) == v:t_string
    return v != '' && v != '0'
  endif
  return v != 0
enddef

def Cmd(): string
  return get(options, 'executable', 'dexter')
enddef

# Vim's URI codec needs patch 9.1.1669 while the plugin supports 9.0+; this
# local codec matches the C side's pct_plain unreserved set
def PctEncode(s: string): string
  var out = ''
  var i = 0
  while i < len(s)
    var b = char2nr(strpart(s, i, 1))
    if (b >= 48 && b <= 57) || (b >= 65 && b <= 90) || (b >= 97 && b <= 122)
      || b == 45 || b == 95 || b == 46 || b == 126
      out ..= nr2char(b)
    else
      out ..= printf('%%%02X', b)
    endif
    i += 1
  endwhile
  return out
enddef

def PctDecode(s: string): string
  var out = ''
  var i = 0
  while i < len(s)
    var hex2 = strpart(s, i + 1, 2)
    if strpart(s, i, 1) == '%' && len(hex2) == 2 && hex2 =~# '^[0-9A-Fa-f][0-9A-Fa-f]$'
      out ..= nr2char(str2nr(hex2, 16))
      i += 3
    else
      out ..= strpart(s, i, 1)
      i += 1
    endif
  endwhile
  if &encoding == 'utf-8'
    # nr2char(byte) is a codepoint, not a byte; latin1 folds it back to the byte
    var fixed = iconv(out, 'utf-8', 'latin1')
    if fixed != '' || out == ''
      return fixed
    endif
  endif
  return out
enddef

# one live session per project root, keyed by root: job, channel, key, the
# greeted root, the in-flight reply state (awaiting, done, hits, replies),
# and the drain state of a cancelled query (draining, its 60 s deadline,
# its timer)
var sessions: dict<dict<any>> = {}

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

# the project root a file belongs to: nearest ancestor of the file's directory
# holding a `.dexter` entry, '' when none does. Dexter's own --path walk-up,
# mirrored so the session spawns at the root it will serve: like the C side
# it stops at any entry and lets the server reject a bad layout, rather than
# walking past a corrupt marker into an outer project
def RootFor(path: string): string
  if path == ''
    return ''
  endif
  var dir = fnamemodify(path, ':h')
  while true
    var marker = dir .. '/.dexter'
    if isdirectory(marker) || filereadable(marker) || getftype(marker) != ''
      return dir
    endif
    var parent = fnamemodify(dir, ':h')
    if parent == dir
      return ''
    endif
    dir = parent
  endwhile
  return ''
enddef

def StopDrainTimer(sess: dict<any>)
  if sess.drain_timer != 0
    try
      timer_stop(sess.drain_timer)
    catch
    endtry
    sess.drain_timer = 0
  endif
enddef

# one protocol line, delivered by the nl-mode channel callback whenever Vim
# pumps the channel, stderr merged into the same stream (err_io out). The
# order matters: diagnostics and the greeting are recognised even while a
# reply drains, so a greeting that lands mid-drain still rekeys the session
def SessionLine(sess: dict<any>, line: string)
  if strpart(line, 0, 8) == 'dexter: '
    if sess.awaiting
      sess.diag = true
    endif
    if sess.mode != 'highlight'
      echomsg line
    endif
    return
  endif
  if strpart(line, 0, 8) == ".\thello\t"
    var parts = split(line, "\t", 1)
    if len(parts) != 4 || parts[2] != '1'
      echomsg 'dexter: session protocol mismatch'
      sess.done = true
      sess.awaiting = false
      sess.draining = false
      StopDrainTimer(sess)
      try
        job_stop(sess.job, 'kill')
      catch
      endtry
      DropSession(sess.key)
      return
    endif
    var greeted = PctDecode(parts[3])
    var incumbent: dict<any> = get(sessions, greeted, {})
    if !empty(incumbent) && !(incumbent is sess)
      # another session already serves this root (a different hint
      # spelling spawned this one): alias our hint to it and kill the
      # newcomer, so the next lookup by hint finds the incumbent
      sessions[sess.key] = incumbent
      sess.done = true
      sess.awaiting = false
      try
        job_stop(sess.job, 'kill')
      catch
      endtry
      return
    endif
    # keep the hint key as an alias: lookups use RootFor hints, whose
    # spelling can differ from the greeted root ('./' components)
    sessions[greeted] = sess
    return
  endif
  if sess.draining
    if line == ".\tok" || line == ".\terror"
      sess.replies += 1
      sess.draining = false
      sess.drain_deadline = 0.0
      StopDrainTimer(sess)
    endif
    return
  endif
  if !sess.awaiting
    if strpart(line, 0, 2) == "!\t"
      echomsg 'dexter: ' .. strpart(line, 2)
    endif
    return
  endif
  if line == ".\tok"
    sess.ok = true
    sess.replies += 1
    sess.done = true
    sess.awaiting = false
  elseif line == ".\terror"
    sess.replies += 1
    if !sess.diag && sess.mode != 'highlight'
      echomsg 'dexter: session error'
    endif
    sess.done = true
    sess.awaiting = false
  elseif strpart(line, 0, 2) == "!\t"
    sess.diag = true
    if sess.mode != 'highlight'
      echomsg 'dexter: ' .. strpart(line, 2)
    endif
  elseif sess.mode == 'highlight'
    sess.hlpath = PctDecode(line)
  else
    var parts = split(line, "\t", 1)
    if len(parts) != 3
      echomsg 'dexter: bad session reply: ' .. line
      sess.diag = true
    else
      add(sess.hits, {filename: PctDecode(parts[0]), lnum: str2nr(parts[1]),
        col: str2nr(parts[2]), text: '', valid: 1})
    endif
  endif
enddef

def DropSession(root: string)
  var sess: dict<any> = get(sessions, root, {})
  if empty(sess)
    return
  endif
  StopDrainTimer(sess)
  for k in keys(sessions)
    if sessions[k] is sess
      remove(sessions, k)
    endif
  endfor
enddef

# the live session for rootkey, spawned lazily on its first use: the file
# rides along as --path and the server re-resolves the root from it, so the
# greeting may rekey the dict entry to the greeted root. A dead job is
# dropped and respawned once here; a spawn failure echomsg's and returns an
# empty dict, which the caller reads as a miss
def EnsureSession(rootkey: string, path: string): dict<any>
  var sess: dict<any> = get(sessions, rootkey, {})
  if !empty(sess) && job_status(sess.job) == 'run'
    return sess
  endif
  if !empty(sess)
    DropSession(rootkey)
  endif
  if !executable(Cmd())
    echomsg 'dexter: not found (executable option)'
    return {}
  endif
  var newsess: dict<any> = {job: null, ch: null, key: rootkey,
    awaiting: false, done: false, ok: false, diag: false,
    mode: '', hlpath: '', hits: [], replies: 0,
    draining: false, drain_deadline: 0.0, drain_timer: 0}
  var job: any = null
  try
    job = job_start([Cmd(), 'session', '--path', path], {in_mode: 'raw',
      out_mode: 'nl', err_io: 'out',
      out_cb: (ch, msg) => SessionLine(newsess, msg)})
  catch
    echomsg 'dexter: cannot start session: ' .. v:exception
    return {}
  endtry
  newsess.job = job
  newsess.ch = job_getchannel(job)
  sessions[rootkey] = newsess
  return newsess
enddef

# hit text, which the session reply does not carry: a loaded buffer answers
# from Vim's in-memory copy (un saved edits included, no disk read), any other
# file is read once per query. A vanished file reads as ''.
def FillText(hits: list<dict<any>>, started: list<number>)
  var cache: dict<any> = {}
  for h in hits
    # the 256 ms budget covers text fill too: past it the remaining hits
    # keep '' (their coordinates are still correct)
    if reltimefloat(reltime(started)) > 0.256
      return
    endif
    var path = h.filename
    var text = ''
    var b = bufnr(path)
    if b > 0 && bufloaded(b)
      var blines = getbufline(b, h.lnum)
      text = empty(blines) ? '' : blines[0]
    else
      if !has_key(cache, path)
        try
          # one huge readfile would block past the budget on its own
          cache[path] = getfsize(path) > (32 << 20) ? [] : readfile(path)
        catch
          cache[path] = []
        endtry
      endif
      var lines = cache[path]
      text = h.lnum > 0 && h.lnum <= len(lines) ? lines[h.lnum - 1] : ''
    endif
    h.text = text
  endfor
enddef

# the drain timer: the reply itself is consumed by SessionLine as it arrives;
# this only enforces the bound - past the 60 s deadline, or on a dead job,
# the session is killed and dropped, and the next query respawns it
def DrainTick(sess: dict<any>)
  if !sess.draining
    StopDrainTimer(sess)
    return
  endif
  if job_status(sess.job) != 'run'
    DropSession(sess.key)
    return
  endif
  if reltimefloat(reltime()) > sess.drain_deadline
    try
      job_stop(sess.job, 'kill')
    catch
    endtry
    DropSession(sess.key)
  endif
enddef

# poll for the awaited reply: SessionLine fills the session as lines arrive
# while Vim pumps the channel during the short sleeps. A budget of 0 waits
# without bound (Highlight's first reply, which pays the startup refresh);
# past a positive budget the query cancels and the session drains instead
def Await(sess: dict<any>, started: list<number>, budget: float, loud: bool): bool
  while !sess.done
    if budget > 0 && reltimefloat(reltime(started)) >= budget
      if loud
        echomsg 'dexter: session slow, query cancelled'
      endif
      sess.awaiting = false
      sess.draining = true
      sess.drain_deadline = reltimefloat(reltime()) + 60.0
      if sess.drain_timer == 0
        sess.drain_timer = timer_start(50, (_) => DrainTick(sess), {repeat: -1})
      endif
      return false
    endif
    if job_status(sess.job) != 'run'
      if loud
        echomsg 'dexter: session died'
      endif
      sess.awaiting = false
      DropSession(sess.key)
      return false
    endif
    sleep 5m
  endwhile
  return sess.ok
enddef

# one query over the session serving path's project. The request is one line:
# verb TAB pct(name) TAB pct(path) [TAB LINE:COL] -- the path always rides
# along (the root was found from it); the reply is hits, diagnostics, then
# a `.` terminator.
#
# The read budget is 256 ms, uniform across verbs: the editor never blocks
# longer. On expiry the query cancels as a miss and the session drains in
# the background (DrainTick); queries for a draining root fail fast. Every
# failure - no root, error terminator, dead job, timeout - echomsg's and
# misses, so 'tagfunc' fallback and the keep-the-old-list behaviour of
# refs/callers downstream are untouched. A clean miss (ok, no hits) says
# nothing of its own: over Def's E426 a second line would prompt again.
def SessionQuery(verb: string, name: string, path: string, at: string): dict<any>
  var miss: dict<any> = {hits: [], ok: false}
  if path == ''
    echomsg 'dexter: no file to find the index from'
    return miss
  endif
  var root = RootFor(path)
  if root == ''
    echomsg 'dexter: no index above ' .. path .. ' (run :DexterInit)'
    return miss
  endif
  var existing: dict<any> = get(sessions, root, {})
  if !empty(existing) && existing.draining
    echomsg 'dexter: session busy'
    return miss
  endif
  var sess = EnsureSession(root, path)
  if empty(sess)
    return miss
  endif
  if sess.awaiting
    echomsg 'dexter: session busy'
    return miss
  endif
  var req = verb .. "\t" .. PctEncode(name) .. "\t" .. PctEncode(path)
  if at != ''
    req ..= "\t" .. at
  endif
  req ..= "\n"
  sess.hits = []
  sess.done = false
  sess.ok = false
  sess.diag = false
  sess.mode = 'query'
  sess.hlpath = ''
  sess.awaiting = true
  var started = reltime()
  try
    ch_sendraw(sess.ch, req)
  catch
    echomsg 'dexter: session died'
    sess.awaiting = false
    DropSession(sess.key)
    return miss
  endtry
  if !Await(sess, started, 0.256, true)
    return miss
  endif
  FillText(sess.hits, started)
  return {hits: sess.hits, ok: true}
enddef

# Vim is leaving: stop the drain timers, tell every session to quit, and kill
# as the no-wait fallback - the process is going away regardless
export def StopAll()
  var uniq: list<dict<any>> = []
  for root in keys(sessions)
    var sess = sessions[root]
    var seen = false
    for u in uniq
      if u is sess
        seen = true
      endif
    endfor
    if !seen
      uniq->add(sess)
    endif
  endfor
  for sess in uniq
    StopDrainTimer(sess)
    try
      if sess.ch != null
        ch_sendraw(sess.ch, "quit\n")
      endif
    catch
    endtry
    try
      job_stop(sess.job, 'kill')
    catch
    endtry
  endfor
  sessions = {}
enddef

# macros, types and enum constants, from the file the query refreshes; source
# only when the cached file changed. A miss is silent: no index yet means the
# user has not run `dexter init`. Vetoed (highlight_keywords off) or outside a
# dexter project (no .dexter above the file) is silent too, and spawns nothing.
export def Highlight()
  if !Enabled('highlight_keywords')
    return
  endif
  var path = expand('%:p')
  if path == '' || !exists('g:syntax_on')
    return
  endif
  if !executable(Cmd())
    return
  endif
  var root = RootFor(path)
  if root == ''
    return
  endif
  var sess = EnsureSession(root, path)
  if empty(sess)
    return
  endif
  if sess.draining || sess.awaiting
    return
  endif
  sess.mode = 'highlight'
  sess.hlpath = ''
  sess.done = false
  sess.ok = false
  sess.diag = false
  sess.awaiting = true
  var started = reltime()
  try
    ch_sendraw(sess.ch, "highlight\n")
  catch
    sess.awaiting = false
    DropSession(sess.key)
    return
  endtry
  var budget = sess.replies == 0 ? 0.0 : 0.256
  if !Await(sess, started, budget, false)
    sess.mode = ''
    return
  endif
  sess.mode = ''
  var file = sess.hlpath
  var ftime = getftime(file)
  if file == '' || ftime < 0 || get(b:, 'dexter_hl_mtime', -1) == ftime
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
  var at = ''
  if (pattern == '' || flags =~# 'c') && &buftype !=# 'quickfix'
    at = At()
  endif
  var hits = SessionQuery('def', name, path, at).hits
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
      var atpos = [line('.'), col('.')]
      try
        execute 'buffer ' .. savebuf
        call winrestview(saveview)
      catch
      endtry
      if landed !=# '' && landed !=# path
        items->add({name: name, filename: landed, kind: 'd',
          cmd: 'call cursor(' .. atpos[0] .. ', ' .. atpos[1] .. ')'})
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
  var at = ''
  if from_word && cmd == 'refs' && &buftype !=# 'quickfix'
    at = At()
  endif
  var hits = SessionQuery(cmd, n, File(), at).hits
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

# :DexterInit [DIR]: build the index for DIR (default Vim's cwd, like bare
# `dexter init`) with a one-shot command, report what it said, and on
# success warm that root's session and refresh this buffer's highlight, so
# the next query answers warm instead of paying the spawn. The build is
# synchronous by choice: it is an explicit command, not a query, so the
# 256 ms budget does not apply to it
export def Init(dir: string)
  # a typed DIR may carry backslash escapes (completion inserts them for
  # spaces and brackets): unescape first. fnamemodify alone then
  # canonicalizes; expand() would glob-mangle a literal name like proj[1]
  var root = dir == '' ? getcwd() : fnamemodify(substitute(dir, '\\\(.\)', '\1', 'g'), ':p')
  if len(root) > 1 && root[-1] == '/'
    root = root[: len(root) - 2]
  endif
  if !executable(Cmd())
    echomsg 'dexter: not found (executable option)'
    return
  endif
  var out = systemlist([Cmd(), 'init', root])
  var status = v:shell_error
  for text in out
    echomsg strpart(text, 0, 8) == 'dexter: ' ? text : 'dexter: ' .. text
  endfor
  if status != 0
    return
  endif
  EnsureSession(root, root)
  Highlight()
enddef
