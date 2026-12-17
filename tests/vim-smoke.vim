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

# highlight now lands on the session reply, not inside BufEnter: forget
# this buffer's cached mtime, then pump the channel (:sleep does) until
# the sourced cache sets it again -- waiting on != -1 alone would pass
# instantly for a buffer sourced earlier, highlight still in flight
def WaitHlMtime()
  unlet! b:dexter_hl_mtime
  var deadline = reltimefloat(reltime()) + 10.0
  while reltimefloat(reltime()) < deadline && get(b:, 'dexter_hl_mtime', -1) == -1
    sleep 5m
  endwhile
  assert_true(get(b:, 'dexter_hl_mtime', -1) != -1,
    'highlight sourced for ' .. bufname('%'))
enddef

# checktime keys on the file mtime in whole seconds, so before an external
# write wait until the current second is past the file's old mtime: the
# write then lands in a later second than the buffer recorded, instead of
# sleeping a guessed 1 s after a write that may share the old second
def WaitNextSecond(old: number)
  var deadline = reltimefloat(reltime()) + 2.0
  while reltimefloat(reltime()) < deadline && localtime() <= old
    sleep 5m
  endwhile
  assert_true(localtime() > old, 'second ticked past file mtime ' .. old)
enddef

filetype on
syntax on
call g:DexterOptionsSet({'executable': $DEXTER_BIN})
var index = $DEXTER_PROJ .. '/.dexter'
# two shards run concurrently (see vim-smoke.sh): main is the a.c narrative,
# slow is the delayed-session block; their fixture files are disjoint.
# srcwin/savecwd are declared here so both main parts share them across
# the slow branch in between
var shard = empty($DEXTER_SHARD) ? 'main' : $DEXTER_SHARD
assert_true(shard ==# 'main' || shard ==# 'slow',
  'DEXTER_SHARD is main or slow, got "' .. shard .. '"')
var srcwin = 0
var savecwd = ''

try
  if shard != 'slow'
  # the fixture ran `dexter init` before Vim: the index is local and complete,
  # with no root file and nothing else written
  assert_equal(3, len(glob(index .. '/seg/*.seg', false, true)), 'init built the segments')
  assert_true(filereadable(index .. '/format'), 'format marker')
  assert_true(!filereadable(index .. '/root'), 'no root file')
  var segfiles = glob(index .. '/seg/*.seg', false, true)

  # the FileType autocmd wired Ctrl+] to dexter
  execute 'edit ' .. fnameescape($DEXTER_PROJ .. '/src/a.c')
  srcwin = win_getid()  # the quickfix window steals the cursor
  assert_equal('dexter#Def', &l:tagfunc, 'tagfunc')

  # warm the session before pinning on it: the first query in a fresh session
  # pays the spawn plus the initial refresh and normally blows the 256 ms
  # read budget, cancelling into the drain; poll until one answers warm
  var warmdeadline = reltimefloat(reltime()) + 20.0
  while reltimefloat(reltime()) < warmdeadline && len(getqflist()) != 4
    dexter#Refs('alpha')
    if len(getqflist()) == 4
      break
    endif
    sleep 100m
  endwhile
  assert_equal(4, len(getqflist()), 'session warm')
  win_gotoid(srcwin)
  WaitHlMtime()

  # a query refreshes the index before it answers: the tag lands on the
  # definition, from the index init built
  tag alpha
  assert_equal(3, line('.'), 'definition line')
  assert_equal(5, col('.'), 'definition column')

  # no definition and no 'tags' file: the single E426, never E433 -- with
  # both, Ctrl+] stops for Enter twice, and an echomsg over the E426 would
  # prompt again as the second line
  setlocal tags=/nonexistent/dexter-smoke-tags
  messages clear
  cursor(10, 3)  # on `return` in beta: a word dexter never indexes
  try
    execute "normal \<C-]>"
    assert_true(false, 'Ctrl+] on a missing tag raised nothing')
  catch
    assert_match('E426', v:exception, 'Ctrl+] on a missing tag')
  endtry
  assert_equal([10, 3], [line('.'), col('.')], 'missing tag did not move')
  assert_notmatch('E433', execute('messages'), 'no E433 without a tags file')
  assert_notmatch('dexter: no definition', execute('messages'),
    'no second line over the E426')
  assert_equal([], taglist('return'), 'taglist with no tags file')
  # a 'tags' file still answers when dexter does not, and a miss in front of
  # one is likewise the single E426
  var tagfile = $DEXTER_PROJ .. '/ctags-fixture'
  writefile(['!_TAG_FILE_FORMAT' .. "\t2\t/extended format/",
    'onlyctags' .. "\t" .. $DEXTER_PROJ .. '/src/a.c' .. "\t" ..
    '/^int alpha(int x)$/;"' .. "\t" .. 'f'], tagfile)
  execute 'setlocal tags=' .. fnameescape(tagfile)
  tag onlyctags
  assert_equal(3, line('.'), 'tags-file fallback definition line')
  assert_equal(1, len(taglist('onlyctags')), 'taglist finds the tags-file entry')
  try
    execute 'DexterDef return'
    assert_true(false, 'DexterDef on a missing tag raised nothing')
  catch
    assert_match('E426', v:exception, 'DexterDef on a missing tag')
  endtry
  setlocal tags&

  # the cached highlight list: macros, types and enum constants. A reload is a
  # fresh syntax and BufEnter asks, the reply sources the list, so this checks
  # the plugin's wiring, not just the function.
  assert_true(len(glob(index .. '/highlight', false, true)) > 0, 'highlight cache written')
  edit!
  WaitHlMtime()
  assert_equal('dexterDefine', synIDattr(synID(25, 9, 1), 'name'), 'macro use highlight')
  assert_equal('dexterType', synIDattr(synID(23, 13, 1), 'name'), 'type highlight')
  assert_equal('dexterConstant', synIDattr(synID(24, 14, 1), 'name'), 'enum highlight')
  # the mtime gate: an unchanged cache is not re-sourced, so an injected name
  # survives until the gate is forced open
  var hl_mtime = get(b:, 'dexter_hl_mtime', -1)
  execute 'syntax keyword dexterType StaleName'
  dexter#Highlight()
  # poll instead of a fixed sleep: repeated Refs until a 4-hit answer
  # proves the session free (the highlight reply landed and its gated
  # apply ran); clearing the list first so a busy miss, which keeps the
  # previous list, cannot pass for the answer
  call setqflist([], 'r')
  var gatedeadline = reltimefloat(reltime()) + 20.0
  while reltimefloat(reltime()) < gatedeadline && len(getqflist()) != 4
    dexter#Refs('alpha')
    if len(getqflist()) == 4
      break
    endif
    sleep 100m
  endwhile
  win_gotoid(srcwin)
  assert_equal(hl_mtime, get(b:, 'dexter_hl_mtime', -1), 'highlight mtime gate')
  assert_equal('dexterType', synIDattr(synID(26, 5, 1), 'name'), 'gate skipped the source')

  # re-sourcing replaces the groups instead of accumulating, so that name and
  # any other that left the index stop matching
  unlet b:dexter_hl_mtime
  dexter#Highlight()
  WaitHlMtime()
  assert_notequal('dexterType', synIDattr(synID(26, 5, 1), 'name'), 'stale keyword cleared')

  # an external clear in a still-loaded buffer: the mtime guard alone would
  # skip re-sourcing forever on BufEnter, so 'hidden' keeps a.c loaded
  # across the switch; polling the resolution itself (not WaitHlMtime,
  # whose unlet would force the gate open) waits out the async reply
  var saved_hidden = &hidden
  set hidden
  assert_equal('dexterDefine', synIDattr(synID(25, 9, 1), 'name'), 'external clear: resolved before')
  syntax clear dexterDefine dexterType dexterConstant
  assert_notequal('dexterDefine', synIDattr(synID(25, 9, 1), 'name'), 'external clear unresolved')
  execute 'edit ' .. fnameescape($DEXTER_PROJ .. '/src/b.c')
  execute 'edit ' .. fnameescape($DEXTER_PROJ .. '/src/a.c')
  var hlcleardeadline = reltimefloat(reltime()) + 10.0
  while reltimefloat(reltime()) < hlcleardeadline && synIDattr(synID(25, 9, 1), 'name') != 'dexterDefine'
    sleep 5m
  endwhile
  assert_equal('dexterDefine', synIDattr(synID(25, 9, 1), 'name'), 'external clear restored on BufEnter')
  if saved_hidden
    set hidden
  else
    set nohidden
  endif
  win_gotoid(srcwin)

  # an L reload of the still-current buffer: BufReadPost forgets the mtime
  # and the Syntax rebuild clears the items, but no BufEnter follows, so
  # only FileChangedShellPost re-asks; poll the resolution itself --
  # WaitHlMtime's unlet would force the gate open and mask a missing
  # re-ask. The stub choice is the prompt's L, without a prompt. The
  # fixture is restored afterwards so later line numbers do not move.
  augroup smoke_reload
    autocmd!
    autocmd FileChangedShell * v:fcs_choice = 'reload'
  augroup END
  var before_reload = readfile($DEXTER_PROJ .. '/src/a.c')
  var reload_ftime = getftime($DEXTER_PROJ .. '/src/a.c')
  WaitNextSecond(reload_ftime)
  writefile(before_reload + ['// afterreload'], $DEXTER_PROJ .. '/src/a.c')
  checktime
  assert_equal(len(before_reload) + 1, line('$'), 'reload took the external edit')
  var reloaddeadline = reltimefloat(reltime()) + 10.0
  while reltimefloat(reltime()) < reloaddeadline && synIDattr(synID(25, 9, 1), 'name') != 'dexterDefine'
    sleep 5m
  endwhile
  assert_equal('dexterDefine', synIDattr(synID(25, 9, 1), 'name'), 'reload restored without BufEnter')
  var reload_ftime2 = getftime($DEXTER_PROJ .. '/src/a.c')
  WaitNextSecond(reload_ftime2)
  writefile(before_reload, $DEXTER_PROJ .. '/src/a.c')
  checktime
  var reloaddeadline2 = reltimefloat(reltime()) + 10.0
  while reltimefloat(reltime()) < reloaddeadline2 && synIDattr(synID(25, 9, 1), 'name') != 'dexterDefine'
    sleep 5m
  endwhile
  assert_equal(len(before_reload), line('$'), 'reload fixture restored')
  augroup smoke_reload
    autocmd!
  augroup END
  win_gotoid(srcwin)

  # a planted cache is parsed as data, never sourced: under the old :source a
  # bare `call` line in it runs, while now only the plugin's own constructed
  # `syntax keyword` commands reach Ex. The non-ASCII token is dropped but its
  # group's ASCII names still apply (the hybrid fast path/fallback)
  var marker = fnamemodify($DEXTER_PROJ, ':h') .. '/pwned-marker'
  # the bare `call` line leads on purpose: under the old :source it would run
  # (marker appears) even though the `dexterType PLANTEDOK` line is not an Ex
  # command; now nothing in the cache is ever sourced
  var saved_hl = readfile(index .. '/highlight')
  writefile(['call writefile(["pwned"], "' .. marker .. '")',
    'dexterType PWNED | call writefile(["pwned"], "' .. marker .. '")',
    'dexterType PLANTEDOK',
    'dexterDefine café SALVAGED'], index .. '/highlight')
  unlet b:dexter_hl_mtime
  dexter#Highlight()
  WaitHlMtime()
  assert_false(filereadable(marker), 'planted cache never sourced')
  assert_match('PLANTEDOK', execute('syntax list dexterType'), 'planted valid line applied')
  assert_match('SALVAGED', execute('syntax list dexterDefine'), 'fallback keeps ASCII names')
  assert_notmatch('café', execute('syntax list dexterDefine'), 'non-ASCII token dropped')
  # restore the generated cache the planted file replaced, then re-apply
  # through the same reply path: unlinking instead would leave the cache
  # missing -- a clean session refresh never rewrites it -- and every
  # later highlight reply would name a path that does not exist
  writefile(saved_hl, index .. '/highlight')
  unlet b:dexter_hl_mtime
  dexter#Highlight()
  WaitHlMtime()
  assert_true(get(b:, 'dexter_hl_mtime', -1) != -1, 'restored highlight cache re-applied')

  # refs: the prototype, the definition and the two call sites
  dexter#Refs('alpha')
  var qf = getqflist()
  assert_equal(4, len(qf), 'ref hits')
  assert_equal(['a.c:1:5', 'a.c:3:5', 'a.c:10:9', 'a.c:15:9'], Coords(qf), 'ref coords')
  assert_equal([1, 1, 1, 1], mapnew(qf, (_, e) => e.valid), 'valid entries')
  assert_equal('int alpha(int x);', qf[0].text, 'hit text from the loaded buffer')
  assert_equal($DEXTER_PROJ .. '/src/a.c', bufname(qf[0].bufnr), 'absolute filename')
  assert_equal('quickfix', &buftype, 'quickfix window open')
  win_gotoid(srcwin)
  WaitHlMtime()

  # a refs list is a new quickfix-stack entry, not a replacement: a
  # previous list (here a refs list, standing in for :make results) is
  # still there for :colder, and :cnewer comes back. The lonely list
  # gives the previous entry a title the alpha list does not share
  dexter#Refs('lonely')
  win_gotoid(srcwin)
  WaitHlMtime()
  var prev_qf_title = getqflist({'title': 1}).title
  assert_equal('dexter refs lonely', prev_qf_title, 'previous list is the lonely refs list')
  dexter#Refs('alpha')
  assert_equal('dexter refs alpha', getqflist({'title': 1}).title, 'refs list title')
  execute 'colder'
  assert_equal(prev_qf_title, getqflist({'title': 1}).title, ':colder restores the previous quickfix list')
  execute 'cnewer'
  assert_equal('dexter refs alpha', getqflist({'title': 1}).title, ':cnewer restores the dexter quickfix list')
  win_gotoid(srcwin)
  WaitHlMtime()

  # an unsaved edit shows in the text: the loaded-buffer path, not the disk
  setline(1, 'int alpha(int x); /* unsaved */')
  dexter#Refs('alpha')
  assert_equal('int alpha(int x); /* unsaved */', getqflist()[0].text,
    'hit text shows unsaved edits')
  win_gotoid(srcwin)
  WaitHlMtime()
  setline(1, 'int alpha(int x);')

  # the commands, and the word under the cursor as the name
  cursor(18, 12)  # on `lonely`, which occurs once
  execute 'DexterRefs'
  assert_equal(['a.c:18:12'], Coords(getqflist()), 'DexterRefs with the word under the cursor')
  win_gotoid(srcwin)
  WaitHlMtime()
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
  WaitHlMtime()

  # a name that occurs once
  dexter#Refs('lonely')
  assert_equal(['a.c:18:12'], Coords(getqflist()), 'single occurrence')
  win_gotoid(srcwin)
  WaitHlMtime()

  # callers: the call sites only, no definition. An empty name is the word
  # under the cursor, which `alpha` is at line 3 column 5
  cursor(3, 5)
  dexter#Callers('')
  assert_equal(2, len(getqflist()), 'call hits')
  assert_equal(['a.c:10:9', 'a.c:15:9'], Coords(getqflist()), 'call coords')
  win_gotoid(srcwin)
  WaitHlMtime()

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
  WaitHlMtime()

  # no hits: the previous quickfix list stays
  var before = getqflist()
  dexter#Callers('nosuchname')
  assert_equal(before, getqflist(), 'quickfix list untouched')
  assert_match('dexter: no hits', execute('messages'), 'no-hits message')
  win_gotoid(srcwin)

  # assign: the writes only, from the cursor word and through <Plug>; the
  # definition and the read are in no list. The lines are appended, asked
  # about and removed again, so every line number below stays put.
  var orig_last = line('$')
  append(orig_last, ['', 'int assignme;', '', 'int setassign(void)', '{',
    "\tassignme = 1;", "\tassignme += 2;", "\treturn assignme;", '}'])
  write
  cursor(orig_last + 6, 2)  # on the first `assignme` write
  execute 'DexterAssign'
  assert_equal(['a.c:' .. (orig_last + 6) .. ':2', 'a.c:' .. (orig_last + 7) .. ':2'],
    Coords(getqflist()), 'DexterAssign coords')
  assert_equal('dexter assign assignme', getqflist({'title': 1}).title, 'assign list title')
  win_gotoid(srcwin)
  WaitHlMtime()
  cursor(orig_last + 6, 2)
  execute "normal \<Plug>(dexter-assign)"
  assert_equal(2, len(getqflist()), '<Plug>(dexter-assign)')
  assert_equal('dexter assign assignme', getqflist({'title': 1}).title, '<Plug> assign list title')
  win_gotoid(srcwin)
  WaitHlMtime()
  cursor(1, 1)
  setqflist([], 'r')
  execute 'DexterAssign assignme'
  assert_equal(['a.c:' .. (orig_last + 6) .. ':2', 'a.c:' .. (orig_last + 7) .. ':2'],
    Coords(getqflist()), 'DexterAssign NAME coords')
  win_gotoid(srcwin)
  WaitHlMtime()
  deletebufline('%', orig_last + 1, '$')
  write
  dexter#Refs('alpha')
  assert_equal(4, len(getqflist()), 'refs after the assign lines are removed')
  win_gotoid(srcwin)
  WaitHlMtime()

  # a source change written to disk is picked up by the next query: there is no
  # save hook and no explicit sync left, the CLI refreshes the index itself
  var segsizes_before: list<number> = []
  for segf in segfiles
    segsizes_before->add(getfsize(segf))
  endfor
  append(line('$'), ['', 'int delta(void)', '{', '	return alpha(4);', '}'])
  write
  dexter#Refs('alpha')
  assert_equal(5, len(getqflist()), 'ref hits after an edit')
  assert_equal(['a.c:1:5', 'a.c:3:5', 'a.c:10:9', 'a.c:15:9', 'a.c:30:9'],
    Coords(getqflist()), 'refreshed ref coords')
  # exactly one segment rebuilt, growing by the delta records: one new name
  # (6 blob bytes + 4 offset) and two 16-byte records (delta def, alpha call).
  # format-4 layout: bump this with SEG_FORMAT (pinned in tests/test.c too)
  var segsizes_after: list<number> = []
  for segf in segfiles
    segsizes_after->add(getfsize(segf))
  endfor
  var grew = 0
  var growth = 0
  for i in range(len(segsizes_before))
    if segsizes_after[i] != segsizes_before[i]
      grew += 1
      growth += segsizes_after[i] - segsizes_before[i]
    endif
  endfor
  assert_equal(1, grew, 'exactly one segment rebuilt by the query')
  assert_equal(42, growth, 'segment growth for the delta records')
  win_gotoid(srcwin)
  WaitHlMtime()

  # and the highlight list refreshes the same way, through the function BufEnter
  # calls: the new macro reaches the syntax without any sync
  append(line('$'), ['#define FRESH 3', 'int fresh_use = FRESH;'])
  write
  edit!
  WaitHlMtime()
  assert_equal('dexterDefine', synIDattr(synID(33, 17, 1), 'name'), 'highlight refreshed')

  # an edit made outside Vim is picked up by the next query too: the session
  # refreshes before it answers, with no save hook involved. It lands after
  # the last write to this buffer, because Vim marks a buffer whose file
  # changed on disk readonly
  var ext = readfile($DEXTER_PROJ .. '/src/a.c')
  writefile(ext + ['', 'int deltaext(void)', '{', "\treturn alpha(9);", '}'],
    $DEXTER_PROJ .. '/src/a.c')
  dexter#Refs('alpha')
  assert_equal(6, len(getqflist()), 'ref hits after an external edit')
  assert_equal('a.c:' .. (len(ext) + 4) .. ':9', Coords(getqflist())[5],
    'external edit coord')
  win_gotoid(srcwin)

  # a local resolved from the cursor: Ctrl+] on the use in sf lands on sf's
  # definition, not the global's or sg's, and refs lists only sf's hits
  execute 'edit ' .. fnameescape($DEXTER_PROJ .. '/src/b.c')
  WaitHlMtime()
  cursor(6, 12)  # on `shared` in sf
  execute "normal \<C-]>"
  assert_equal(5, line('.'), 'Ctrl+] on a local use: local definition line')
  assert_equal(9, col('.'), 'Ctrl+] on a local use: local definition column')
  cursor(6, 12)
  execute 'DexterRefs'
  assert_equal(['b.c:5:9', 'b.c:6:12'], Coords(getqflist()), 'DexterRefs on a local use')
  win_gotoid(srcwin)
  WaitHlMtime()

  # a name with several definitions, asked name-wide: the jump lands on
  # the first, and the quickfix window opens on all of them too. The open
  # is deferred past the tagfunc, so give timers a moment to fire it
  execute 'DexterDef shared'
  assert_equal(1, line('.'), 'multi-def jump lands on the first')
  assert_equal(5, col('.'), 'multi-def first column')
  sleep 10m
  assert_true(len(filter(getwininfo(), (_, w) => w.quickfix)) > 0, 'multi-def quickfix open')
  assert_equal(['b.c:1:5', 'b.c:5:9', 'b.c:11:9'], Coords(getqflist()), 'multi-def coords')
  assert_equal('', &buftype, 'multi-def cursor back in the source window')
  assert_equal(1, line('.'), 'multi-def cursor back on the first def')
  assert_equal(5, col('.'), 'multi-def cursor back on the first column')
  win_gotoid(srcwin)

  # with multi_def_qflist off the same jump still lands on the first def and
  # still fills the list, but no window opens on it -- :copen still
  # reaches it. Close the window the default-on jump left open and
  # empty the list first, so both absence and the populated coords
  # below are this jump's doing, not leftovers
  cclose
  setqflist([], 'r')
  call g:DexterOptionsSet({'multi_def_qflist': v:false})
  execute 'DexterDef shared'
  assert_equal(1, line('.'), 'multi_def_qflist off: multi-def jump lands on the first')
  assert_equal(5, col('.'), 'multi_def_qflist off: multi-def first column')
  sleep 10m
  assert_equal(0, len(filter(getwininfo(), (_, w) => w.quickfix)), 'multi_def_qflist off: no quickfix window opened')
  assert_equal(['b.c:1:5', 'b.c:5:9', 'b.c:11:9'], Coords(getqflist()), 'multi_def_qflist off: list still populated')
  assert_equal('', &buftype, 'multi_def_qflist off: cursor back in the source window')
  call g:DexterOptionsSet({'multi_def_qflist': v:null})
  win_gotoid(srcwin)

  # a name with no definition in the index -- a library prototype in a header
  # outside the project -- falls back to the [<C-i>] include search: the
  # first line naming it in the files c.c includes, found through 'path',
  # documentation comment above the prototype it lands on
  var sysinc = fnamemodify($DEXTER_PROJ, ':h') .. '/sysinc'
  mkdir(sysinc)
  writefile(['/* fakefn does things. */', 'int fakefn(int x);'], sysinc .. '/fake.h')
  writefile(['#include <fake.h>', 'int use_it(void)', '{', "\treturn fakefn(1);", '}'],
    $DEXTER_PROJ .. '/src/c.c')
  execute 'set path+=' .. fnameescape(sysinc)
  execute 'edit ' .. fnameescape($DEXTER_PROJ .. '/src/c.c')
  WaitHlMtime()
  cursor(4, 9)  # on `fakefn`
  execute "normal \<C-]>"
  assert_equal('fake.h', fnamemodify(expand('%'), ':t'), 'include fallback file')
  assert_equal(2, line('.'), 'include fallback prototype line')
  assert_equal(5, col('.'), 'include fallback column')
  set path&
  win_gotoid(srcwin)

  # with a beside copy present it wins, as it does for [<C-i>] through the
  # '.' in 'path': the jump lands in src/fake.h, not the 'path' copy
  writefile(['/* beside copy */', 'int fakefn(int x);'], $DEXTER_PROJ .. '/src/fake.h')
  execute 'set path+=' .. fnameescape(sysinc)
  execute 'edit ' .. fnameescape($DEXTER_PROJ .. '/src/c.c')
  WaitHlMtime()
  cursor(4, 9)  # on `fakefn`
  execute "normal \<C-]>"
  assert_equal($DEXTER_PROJ .. '/src/fake.h', expand('%:p'), 'beside copy wins')
  assert_equal(2, line('.'), 'beside prototype line')
  win_gotoid(srcwin)
  set path&

  # nested includes are followed, and a mention inside a /* */ block is not
  # the hit: the jump lands on the prototype below the comment
  writefile(['#include <nested.h>'], sysinc .. '/outer.h')
  writefile(['/*', ' * deepword does things', ' */', 'int deepword(void);'],
    sysinc .. '/nested.h')
  writefile(['#include <outer.h>', 'int use_deep(void)', '{', "\treturn deepword();", '}'],
    $DEXTER_PROJ .. '/src/d.c')
  execute 'set path+=' .. fnameescape(sysinc)
  execute 'edit ' .. fnameescape($DEXTER_PROJ .. '/src/d.c')
  WaitHlMtime()
  cursor(4, 9)  # on `deepword`
  execute "normal \<C-]>"
  assert_equal(sysinc .. '/nested.h', expand('%:p'), 'nested include file')
  assert_equal(4, line('.'), 'prototype, not its comment')
  assert_equal(5, col('.'), 'nested prototype column')
  set path&
  win_gotoid(srcwin)

  # without a marker the query fails and creates nothing: there is no
  # first-query lazy initialization to fall back on any more
  var loose = fnamemodify($DEXTER_PROJ, ':h') .. '/loose'
  mkdir(loose)
  writefile(['int zeta(void)', '{', '	return 0;', '}'], loose .. '/z.c')
  execute 'edit ' .. fnameescape(loose .. '/z.c')
  messages clear
  dexter#Refs('zeta')
  assert_true(!isdirectory(loose .. '/.dexter'), 'no index created without init')
  assert_match('no index above .* (run :DexterInit DIR)', execute('messages'),
    'uninitialized hint')

  # bare :DexterInit refuses (no cwd default) and builds nothing; an
  # explicit DIR initializes that tree and warms its session, so a
  # query right after answers from the index it just built
  var inittree = fnamemodify($DEXTER_PROJ, ':h') .. '/inittree'
  mkdir(inittree .. '/src', 'p')
  writefile(['int initsym(void)', '{', "\treturn 3;", '}', '',
    'int useinit(void)', '{', "\treturn initsym();", '}'], inittree .. '/src/i.c')
  savecwd = getcwd()
  execute 'cd ' .. fnameescape(inittree)
  execute 'edit ' .. fnameescape(inittree .. '/src/i.c')
  messages clear
  execute 'DexterInit'
  assert_match(':DexterInit needs a directory argument', execute('messages'),
    'bare DexterInit refused')
  assert_true(!isdirectory(inittree .. '/.dexter'), 'bare DexterInit builds nothing')
  var jobs_before = len(job_info())
  execute 'DexterInit .'
  assert_true(isdirectory(inittree .. '/.dexter'), 'DexterInit with explicit DIR')
  var warmjobs = len(job_info())
  assert_equal(jobs_before + 1, warmjobs, 'DexterInit spawned the warming session')
  var initdeadline = reltimefloat(reltime()) + 20.0
  while reltimefloat(reltime()) < initdeadline
        && Coords(getqflist()) != ['i.c:1:5', 'i.c:8:9']
    dexter#Refs('initsym')
    sleep 100m
  endwhile
  assert_equal(['i.c:1:5', 'i.c:8:9'], Coords(getqflist()), 'query after DexterInit')
  assert_equal(warmjobs, len(job_info()), 'DexterInit warmed the session the query reuses')
  win_gotoid(srcwin)

  # an explicit relative DIR initializes that tree, not the cwd; the
  # bracketed name, typed escaped as completion inserts it, pins literal
  # resolution (no globbing) plus unescaping, and the job count across the
  # query after pins that the warmed session is keyed by the canonical
  # root a query resolves to, not respawned under a second spelling
  var parent = fnamemodify($DEXTER_PROJ, ':h')
  mkdir(parent .. '/proj[1]/src', 'p')
  writefile(['int other3;'], parent .. '/proj[1]/src/j.c')
  execute 'cd ' .. fnameescape(parent)
  var arg_before = len(job_info())
  execute 'DexterInit ' .. fnameescape('proj[1]')
  assert_true(isdirectory(parent .. '/proj[1]/.dexter'), 'DexterInit with a DIR arg')
  assert_true(!isdirectory(parent .. '/.dexter'), 'the cwd itself stays uninitialized')
  var argjobs = len(job_info())
  assert_equal(arg_before + 1, argjobs, 'DexterInit with DIR spawned its session')
  execute 'edit ' .. fnameescape(parent .. '/proj[1]/src/j.c')
  var argdeadline = reltimefloat(reltime()) + 20.0
  while reltimefloat(reltime()) < argdeadline && Coords(getqflist()) != ['j.c:1:5']
    dexter#Refs('other3')
    sleep 100m
  endwhile
  assert_equal(['j.c:1:5'], Coords(getqflist()), 'query after DexterInit with DIR')
  assert_equal(argjobs, len(job_info()), 'warmed session keyed by the canonical root')

  # a second run reports the index is already current and still succeeds
  execute 'cd ' .. fnameescape(inittree)
  messages clear
  execute 'DexterInit ' .. fnameescape(inittree)
  assert_match('already initialized', execute('messages'), 'second DexterInit')

  # a nonexistent DIR fails in-band: the CLI's error is reported and
  # nothing is created
  messages clear
  execute 'DexterInit nosuchdir'
  assert_match('cannot initialize ROOT', execute('messages'), 'DexterInit failure')
  sleep 300m
  assert_true(execute('messages') !~ 'cannot start session',
    'failed DexterInit starts no session')
  assert_true(!isdirectory(inittree .. '/nosuchdir'), 'failed DexterInit creates nothing')
  execute 'cd ' .. fnameescape(savecwd)
  win_gotoid(srcwin)
  endif
  if shard == 'slow'

  # a session that answers slowly: the 256 ms budget cancels the first query
  # as a miss, the next fails fast busy, and once the delayed reply has
  # drained a fresh query over the same session answers. The shim (see
  # vim-smoke.sh) sleeps past the 256 ms budget before starting a session;
  # headless timers do fire during :sleep, so the drain is observable here
  var proj2 = fnamemodify($DEXTER_PROJ, ':h') .. '/proj2'
  mkdir(proj2 .. '/src', 'p')
  writefile(['int zeta2(void)', '{', "\treturn 2;", '}', '',
    'int use2(void)', '{', "\treturn zeta2();", '}', '',
    'int omega(void)', '{', "\treturn 2;", '}', '',
    'int use3(void)', '{', "\treturn omega();", '}', '',
    '#define PROJ2HL 1', 'int hluse = PROJ2HL;'], proj2 .. '/src/z.c')
  writefile(['int other2;'], proj2 .. '/src/other.c')
  systemlist([$DEXTER_BIN, 'init', proj2])
  assert_equal(0, v:shell_error, 'proj2 init')
  call g:DexterOptionsSet({'executable': $DEXTER_SHIM})
  # async highlight, behind the same delayed spawn shim: BufEnter sends and
  # returns (the reply cannot land while the spawn still sleeps), then the
  # cache sources on completion with no further BufEnter
  execute 'edit! ' .. fnameescape(proj2 .. '/src/z.c')
  srcwin = win_getid()
  assert_equal(-1, get(b:, 'dexter_hl_mtime', -1), 'async highlight: BufEnter did not wait')
  WaitHlMtime()
  assert_true(get(b:, 'dexter_hl_mtime', -1) != -1, 'async highlight lands without another BufEnter')
  assert_equal('dexterDefine', synIDattr(synID(22, 13, 1), 'name'), 'async highlight keyword resolves')

  # cross-project safety: switch away before the delayed reply lands, and
  # it must not source proj2's keywords into the buffer landed in (nor, on
  # drop, into proj2's own buffer while it is not current)
  dexter#StopAll()
  var hlxmarker = fnamemodify($DEXTER_SHIM, ':h') .. '/session-started'
  if filereadable(hlxmarker)
    call delete(hlxmarker)
  endif
  assert_true(!filereadable(hlxmarker), 'stale session marker cleared')
  execute 'edit! ' .. fnameescape(proj2 .. '/src/z.c')
  assert_equal(-1, get(b:, 'dexter_hl_mtime', -1), 'async highlight: prompt return after respawn')
  var zbuf = bufnr('%')
  var hlx = fnamemodify($DEXTER_PROJ, ':h') .. '/outside/hlx.c'
  writefile(['int hluse = PROJ2HL;'], hlx)
  execute 'edit ' .. fnameescape(hlx)
  # poll the shim's started marker (see vim-smoke.sh), written when the
  # spawn delay ends, then a 2 s grace for the greeting and highlight
  # reply round-trip after exec: that round-trip is local pipe I/O, so
  # the grace is margin for a loaded box, not a deadline the reply must
  # beat to be caught -- the marker proves the spawn completed, and the
  # asserts below pin that its reply was dropped, not sourced
  var hlxdeadline = reltimefloat(reltime()) + 10.0
  while reltimefloat(reltime()) < hlxdeadline && !filereadable(hlxmarker)
    sleep 5m
  endwhile
  assert_true(filereadable(hlxmarker), 'delayed session spawn completed')
  sleep 2
  assert_equal(-1, get(b:, 'dexter_hl_mtime', -1), 'late reply not sourced into the wrong buffer')
  assert_equal(-1, getbufvar(zbuf, 'dexter_hl_mtime', -1), 'late reply dropped, not applied to proj2')
  assert_notequal('dexterDefine', synIDattr(synID(1, 13, 1), 'name'), 'proj2 keyword unresolved in wrong buffer')
  execute 'edit ' .. fnameescape(proj2 .. '/src/z.c')
  WaitHlMtime()
  assert_equal('dexterDefine', synIDattr(synID(22, 13, 1), 'name'), 'proj2 keywords appear on return')

  # coalescing: two BufEnters during the spawn delay send one highlight,
  # applied to the latest buffer only, never the superseded one
  dexter#StopAll()
  execute 'edit! ' .. fnameescape(proj2 .. '/src/z.c')
  zbuf = bufnr('%')
  execute 'edit ' .. fnameescape(proj2 .. '/src/other.c')
  var otherbuf = bufnr('%')
  WaitHlMtime()
  assert_true(getbufvar(otherbuf, 'dexter_hl_mtime', -1) != -1,
    'coalesced highlight lands on the latest buffer')
  assert_equal(-1, getbufvar(zbuf, 'dexter_hl_mtime', -1),
    'coalesced highlight not applied to the superseded buffer')

  dexter#StopAll()
  # highlight off for this section: an in-flight highlight would make the
  # first Refs below busy-miss instead of cancel-miss, changing what it pins
  call g:DexterOptionsSet({'highlight_keywords': 0})
  execute 'edit ' .. fnameescape(proj2 .. '/src/z.c')
  messages clear
  dexter#Refs('zeta2')
  assert_match('query cancelled', execute('messages'), 'slow session cancels at the budget')
  dexter#Refs('zeta2')
  assert_match('session busy', execute('messages'), 'draining session fails fast')
  # the recovery query asks a different name than the cancelled one, so a
  # stale reply left in the stream cannot pass for the fresh answer
  var tries = 0
  while tries < 60 && Coords(getqflist()) != ['z.c:11:5', 'z.c:18:9']
    sleep 100m
    dexter#Refs('omega')
    tries += 1
  endwhile
  assert_equal(['z.c:11:5', 'z.c:18:9'], Coords(getqflist()), 'query after the drain')
  assert_equal('int omega(void)', getqflist()[0].text, 'hit text from the loaded buffer')
  execute 'edit ' .. fnameescape(proj2 .. '/src/other.c')
  execute 'bunload ' .. bufnr(proj2 .. '/src/z.c')
  dexter#Refs('zeta2')
  assert_equal(['z.c:1:5', 'z.c:8:9'], Coords(getqflist()), 'coords with the hit file unloaded')
  assert_equal('int zeta2(void)', getqflist()[0].text, 'hit text from disk')
  call g:DexterOptionsSet({'executable': $DEXTER_BIN, 'highlight_keywords': v:null})
  win_gotoid(srcwin)
  endif
  if shard != 'slow'

  # a binary speaking the wrong protocol version: the greeting mismatch
  # kills the session and the query misses, with one clear message. All
  # live sessions are stopped first, or the cached real one would answer.
  dexter#StopAll()
  call g:DexterOptionsSet({'executable': $DEXTER_BADVER})
  messages clear
  dexter#Refs('alpha')
  assert_match('protocol mismatch', execute('messages'), 'version mismatch reported')
  call g:DexterOptionsSet({'executable': $DEXTER_BIN})
  win_gotoid(srcwin)

  # a missing binary: EnsureSession refuses before spawning (no live
  # session remains from the mismatch above, so its not-found check is
  # the one that fires)
  call g:DexterOptionsSet({'executable': '/nonexistent/dexter-smoke-missing'})
  messages clear
  dexter#Refs('alpha')
  assert_match('not found (executable option)', execute('messages'), 'missing binary reported')
  call g:DexterOptionsSet({'executable': $DEXTER_BIN})

  # an unnamed buffer: a named query has no file to resolve the index
  # from, and an unnamed one no name to ask for -- Qf checks the name
  # first, so both Warn paths fire on the same blank buffer
  enew!
  messages clear
  dexter#Refs('alpha')
  assert_match('no file to find the index from', execute('messages'), 'query with no file reported')
  messages clear
  dexter#Refs('')
  assert_match('no name under the cursor', execute('messages'), 'query with no name reported')
  execute 'edit ' .. fnameescape($DEXTER_PROJ .. '/src/a.c')
  win_gotoid(srcwin)

  # a './' spelling of the project path: the hint root can differ in
  # spelling from the greeted root, and queries must still answer
  savecwd = getcwd()
  execute 'cd ' .. fnameescape($DEXTER_PROJ)
  execute 'edit ./src/a.c'
  # cleared first, and the full coords polled for: a stale six-entry list
  # from the external-edit section must not pass for this answer. the last
  # coord is the external edit's return, one line above the file's end
  var six = ['a.c:1:5', 'a.c:3:5', 'a.c:10:9', 'a.c:15:9', 'a.c:30:9',
    'a.c:' .. (len(readfile($DEXTER_PROJ .. '/src/a.c')) - 1) .. ':9']
  call setqflist([], 'r')
  var dotdeadline = reltimefloat(reltime()) + 20.0
  while reltimefloat(reltime()) < dotdeadline && Coords(getqflist()) != six
    dexter#Refs('alpha')
    sleep 100m
  endwhile
  assert_equal(six, Coords(getqflist()), 'refs via ./ path')
  execute 'cd ' .. fnameescape(savecwd)
  win_gotoid(srcwin)

  # option toggles: each case sets its keys explicitly (v:null clears the
  # others, so cases do not leak into each other), edits toggle.c fresh, and
  # bwipeout!s after, so FileType/BufEnter re-fire on the next edit
  var toggle = $DEXTER_PROJ .. '/src/toggle.c'

  # veto tagfunc only; highlighting stays on by default (control)
  call g:DexterOptionsSet({'enable_defaults': v:null, 'bind_tagfunc': 0, 'highlight_keywords': v:null})
  execute 'edit ' .. fnameescape(toggle)
  assert_equal('', &l:tagfunc, 'bind_tagfunc 0 vetoes tagfunc')
  WaitHlMtime()
  assert_true(get(b:, 'dexter_hl_mtime', -1) != -1, 'highlight on by default')
  bwipeout!

  # master off: both ambient features off, but the commands stay live
  call g:DexterOptionsSet({'enable_defaults': 0, 'bind_tagfunc': v:null, 'highlight_keywords': v:null})
  execute 'edit ' .. fnameescape(toggle)
  assert_equal('', &l:tagfunc, 'enable_defaults 0 leaves tagfunc unset')
  assert_equal(-1, get(b:, 'dexter_hl_mtime', -1), 'enable_defaults 0 leaves highlight unsourced')
  call setqflist([], 'r')
  # the same six coords as the ./ path above, not four: the edit blocks
  # appended alpha(4) and alpha(9) to a.c, and the cleared list means a
  # dead command cannot pass on the stale answer. a first ask can cancel
  # into the drain, so re-ask until one answers, as the warm loops do
  var offdeadline = reltimefloat(reltime()) + 20.0
  while reltimefloat(reltime()) < offdeadline && Coords(getqflist()) != six
    dexter#Refs('alpha')
    if Coords(getqflist()) == six
      break
    endif
    sleep 100m
  endwhile
  assert_equal(six, Coords(getqflist()), 'commands live with defaults off')
  win_gotoid(srcwin)
  bwipeout!

  # master off + specific on, as bool literals
  call g:DexterOptionsSet({'enable_defaults': false, 'bind_tagfunc': true, 'highlight_keywords': v:null})
  execute 'edit ' .. fnameescape(toggle)
  assert_equal('dexter#Def', &l:tagfunc, 'bind_tagfunc true overrides master off')
  bwipeout!

  # string values: '0' is off, '1' is on
  call g:DexterOptionsSet({'enable_defaults': v:null, 'bind_tagfunc': '0', 'highlight_keywords': v:null})
  execute 'edit ' .. fnameescape(toggle)
  assert_equal('', &l:tagfunc, "bind_tagfunc '0' vetoes tagfunc")
  bwipeout!
  call g:DexterOptionsSet({'bind_tagfunc': '1'})
  execute 'edit ' .. fnameescape(toggle)
  assert_equal('dexter#Def', &l:tagfunc, "bind_tagfunc '1' binds tagfunc")
  bwipeout!

  # v:null reverts a key to unset, so the default (on) applies again
  call g:DexterOptionsSet({'enable_defaults': v:null, 'bind_tagfunc': 0, 'highlight_keywords': v:null})
  execute 'edit ' .. fnameescape(toggle)
  assert_equal('', &l:tagfunc, 'bind_tagfunc 0 before revert')
  bwipeout!
  call g:DexterOptionsSet({'bind_tagfunc': v:null, 'enable_defaults': v:null})
  execute 'edit ' .. fnameescape(toggle)
  assert_equal('dexter#Def', &l:tagfunc, 'v:null revert restores the default')
  bwipeout!

  # highlight veto: tagfunc control stays bound, and a direct call is gated too
  call g:DexterOptionsSet({'enable_defaults': v:null, 'bind_tagfunc': v:null, 'highlight_keywords': 0})
  execute 'edit ' .. fnameescape(toggle)
  assert_equal('dexter#Def', &l:tagfunc, 'tagfunc control with highlight vetoed')
  assert_equal(-1, get(b:, 'dexter_hl_mtime', -1), 'highlight_keywords 0 vetoes sourcing')
  dexter#Highlight()
  assert_equal(-1, get(b:, 'dexter_hl_mtime', -1), 'direct Highlight() gated too')
  bwipeout!

  # no .dexter above the file: silent, and the counting shim proves the
  # highlight lookup spawned nothing (not just that a spawn failed silently)
  var countlog = fnamemodify($DEXTER_COUNT_SHIM, ':h') .. '/dexter-count.log'
  call g:DexterOptionsSet({'enable_defaults': v:null, 'bind_tagfunc': v:null,
    'highlight_keywords': v:null, 'executable': $DEXTER_COUNT_SHIM})
  var errs_before = len(v:errors)
  execute 'edit ' .. fnameescape(fnamemodify($DEXTER_PROJ, ':h') .. '/outside/x.c')
  dexter#Highlight()
  assert_equal(errs_before, len(v:errors), 'no-.dexter edit is silent')
  assert_equal(-1, get(b:, 'dexter_hl_mtime', -1), 'no highlight outside a project')
  assert_true(!filereadable(countlog) || empty(readfile(countlog)),
    'no spawn outside a project')
  bwipeout!

  # an unknown key (a typo) is warned about, so the feature it meant to
  # veto stays on and the mistake is visible in :messages; the message is
  # the pin (Enabled() never reads unknown keys either way)
  messages clear
  call g:DexterOptionsSet({'bind_tagfunction': 0})
  assert_match('unknown option bind_tagfunction', execute('messages'), 'typo option key warned')
  assert_match('valid: enable_defaults, bind_tagfunc, highlight_keywords, multi_def_qflist, executable', execute('messages'), 'unknown option message enumerates the valid keys')
  execute 'edit ' .. fnameescape(toggle)
  assert_equal('dexter#Def', &l:tagfunc, 'typo option key does not veto tagfunc')
  bwipeout!

  # reset every key to unset (executable back to the real binary)
  call g:DexterOptionsSet({'enable_defaults': v:null, 'bind_tagfunc': v:null, 'highlight_keywords': v:null, 'multi_def_qflist': v:null, 'executable': $DEXTER_BIN})
  win_gotoid(srcwin)

  # a path exercising uri_encode()/uri_decode() end to end: the directory name
  # carries a space, multi-byte UTF-8 and a literal %41, so the request path,
  # the greeted root, the hit filenames and the highlight path all round-trip
  var weird = fnamemodify($DEXTER_PROJ, ':h') .. '/pr ojé%41'
  execute 'edit ' .. fnameescape(weird .. '/src/w.c')
  WaitHlMtime()
  assert_true(get(b:, 'dexter_hl_mtime', -1) > 0, 'highlight in percent-coded path')
  call setqflist([], 'r')
  var weirddeadline = reltimefloat(reltime()) + 20.0
  while reltimefloat(reltime()) < weirddeadline && len(getqflist()) != 2
    dexter#Refs('websym')
    if len(getqflist()) == 2
      break
    endif
    sleep 100m
  endwhile
  assert_equal(2, len(getqflist()), 'refs in percent-coded path')
  assert_equal(['w.c:1:5', 'w.c:8:9'], Coords(getqflist()), 'percent-coded path hits')
  assert_equal(weird .. '/src/w.c', fnamemodify(bufname(getqflist()[0].bufnr), ':p'),
    'decoded hit path')
  endif
catch
  v:errors->add('exception: ' .. v:exception .. ' @ ' .. v:throwpoint)
endtry

if !empty(v:errors)
  writefile(v:errors, '/dev/stderr')
  cquit 1
endif
qall!
