vim9script
# The headless check of the glue, driven by vim-smoke.sh: every failure lands in
# v:errors, which goes to stderr before a non-zero exit. Success prints nothing.

def Coords(entries: list<dict<any>>): list<string>
  var out: list<string> = []
  for e in entries
    out->add(printf('%s:%d:%d', fnamemodify(bufname(e.bufnr), ':t'), e.lnum, e.col))
  endfor
  return out
enddef

filetype on
syntax on
g:dexter_cmd = $DEXTER_BIN
g:dexter_root = ''
var cache = $XDG_CACHE_HOME .. '/dexter'

try
  # the FileType autocmd wired Ctrl+] to dexter, and nothing is indexed yet
  execute 'edit ' .. fnameescape($DEXTER_PROJ .. '/src/a.c')
  var srcwin = win_getid()  # the quickfix window steals the cursor
  assert_equal('dexter#Def', &l:tagfunc, 'tagfunc')
  assert_equal([], glob(cache .. '/*/seg/*.seg', false, true), 'no index yet')

  # the first query syncs once and then answers: tag lands on the definition
  tag alpha
  assert_equal(3, line('.'), 'definition line')
  assert_equal(5, col('.'), 'definition column')
  var segs = glob(cache .. '/*/seg/*.seg', false, true)
  assert_equal(1, len(segs), 'index built')
  var seg = segs[0]

  # the cached highlight list: macros, types and enum constants. A reload is a
  # fresh syntax and BufEnter sources the list, so this checks the plugin's
  # wiring, not just the function.
  assert_true(len(glob(cache .. '/*/highlight.vim', false, true)) > 0, 'highlight cache written')
  edit!
  assert_equal('dexterDefine', synIDattr(synID(25, 9, 1), 'name'), 'macro use highlight')
  assert_equal('dexterType', synIDattr(synID(23, 13, 1), 'name'), 'type highlight')
  assert_equal('dexterConstant', synIDattr(synID(24, 14, 1), 'name'), 'enum highlight')
  # the mtime gate: an unchanged cache is not re-sourced, so an injected name
  # survives until the gate is forced open
  var hl_mtime = get(b:, 'dexter_hl_mtime', -1)
  execute 'syntax keyword dexterType StaleName'
  dexter#Highlight()
  assert_equal(hl_mtime, get(b:, 'dexter_hl_mtime', -1), 'highlight mtime gate')
  assert_equal('dexterType', synIDattr(synID(26, 5, 1), 'name'), 'gate skipped the source')

  # re-sourcing replaces the groups instead of accumulating, so that name and
  # any other that left the index stop matching
  unlet b:dexter_hl_mtime
  dexter#Highlight()
  assert_notequal('dexterType', synIDattr(synID(26, 5, 1), 'name'), 'stale keyword cleared')

  # refs: the prototype, the definition and the two call sites
  dexter#Refs('alpha')
  var qf = getqflist()
  assert_equal(4, len(qf), 'ref hits')
  assert_equal(['a.c:1:5', 'a.c:3:5', 'a.c:10:9', 'a.c:15:9'], Coords(qf), 'ref coords')
  assert_equal([1, 1, 1, 1], mapnew(qf, (_, e) => e.valid), 'valid entries')
  assert_equal($DEXTER_PROJ .. '/src/a.c', bufname(qf[0].bufnr), 'absolute filename')
  assert_equal('quickfix', &buftype, 'quickfix window open')
  win_gotoid(srcwin)

  # the commands, and the word under the cursor as the name
  cursor(18, 12)  # on `lonely`, which occurs once
  execute 'DexterRefs'
  assert_equal(['a.c:18:12'], Coords(getqflist()), 'DexterRefs with the word under the cursor')
  win_gotoid(srcwin)
  cursor(1, 1)
  execute 'DexterDef alpha'
  assert_equal(3, line('.'), 'DexterDef definition line')
  assert_equal(5, col('.'), 'DexterDef definition column')
  cursor(10, 9)  # on a call site: the word under the cursor is the name
  execute 'DexterDef'
  assert_equal(3, line('.'), 'DexterDef cword line')
  assert_equal(5, col('.'), 'DexterDef cword column')

  # the <Plug> a user maps, driven the way a mapping is
  cursor(10, 9)  # on `alpha`, whose four occurrences the previous list lacks
  execute "normal \<Plug>(dexter-refs)"
  assert_equal(4, len(getqflist()), '<Plug>(dexter-refs)')
  win_gotoid(srcwin)

  # a name that occurs once
  dexter#Refs('lonely')
  assert_equal(['a.c:18:12'], Coords(getqflist()), 'single occurrence')
  win_gotoid(srcwin)

  # callers: the call sites only, no definition. An empty name is the word
  # under the cursor, which `alpha` is at line 3 column 5
  cursor(3, 5)
  dexter#Callers('')
  assert_equal(2, len(getqflist()), 'call hits')
  assert_equal(['a.c:10:9', 'a.c:15:9'], Coords(getqflist()), 'call coords')
  win_gotoid(srcwin)

  # the same asked from inside the quickfix window, where the cursor comes to
  # rest on the entry's file name and not on the listed line: the entry answers
  dexter#Refs('alpha')
  assert_equal('quickfix', &buftype, 'in the quickfix window')
  dexter#Callers('')
  assert_equal(2, len(getqflist()), 'callers from the quickfix window')
  assert_equal(['a.c:10:9', 'a.c:15:9'], Coords(getqflist()), 'quickfix call coords')

  # and the definition of the listed name, from the list too
  execute 'DexterDef alpha'
  assert_equal(3, line('.'), 'DexterDef from the quickfix window')
  assert_equal('a.c', fnamemodify(expand('%'), ':t'), 'DexterDef opened the file')
  win_gotoid(srcwin)

  # no hits: the previous quickfix list stays
  var before = getqflist()
  dexter#Callers('nosuchname')
  assert_equal(before, getqflist(), 'quickfix list untouched')
  assert_match('dexter: no hits', execute('messages'), 'no-hits message')

  # a damaged segment is a dexter diagnostic on stderr, not a hit
  dexter#Refs('alpha')
  var refs = Coords(getqflist())
  win_gotoid(srcwin)
  writefile([''], fnamemodify(seg, ':h') .. '/deadbeef.seg')
  dexter#Refs('alpha')
  assert_equal(4, len(getqflist()), 'still the real hits')
  assert_equal(refs, Coords(getqflist()), 'diagnostic is not a hit')
  assert_match('index out of date', execute('messages'), 'stale diagnostic')
  win_gotoid(srcwin)

  # sync on save: the background `dexter sync -q` regrows the segment
  var size = getfsize(seg)
  append(line('$'), ['', 'int delta(void)', '{', '	return alpha(4);', '}'])
  write
  var i = 0
  while i < 20 && getfsize(seg) == size
    sleep 100m
    i += 1
  endwhile
  assert_true(getfsize(seg) > size, 'index rebuilt on save')
catch
  v:errors->add('exception: ' .. v:exception .. ' @ ' .. v:throwpoint)
endtry

if !empty(v:errors)
  writefile(v:errors, '/dev/stderr')
  cquit 1
endif
qall!
