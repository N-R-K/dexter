## Use case

I want to enhance vim's code navigator and highlighting.
Currently I use cscope (+ quickr_cscope plugin) for that.
The three important binding for me are:
- Ctrl+] to go to a symbol definition.
- show all occurrences of a symbol in the quickfix list
- ditto but caller of a function

Relevant vim config:

```console
~> grep -Hnri 'cscope' general 
general/stuff.vim:114:" Cscope: {{{1
general/stuff.vim:115:set cscopetag      " Use both cscope and ctags
general/stuff.vim:116:set csto=0         " Use cscope over ctags for searching
general/stuff.vim:117:set cscopeverbose  " Show msg when any other cscope db added
general/stuff.vim:118:let g:quickr_cscope_autoload_db = 0
general/stuff.vim:119:let g:quickr_cscope_keymaps = 0
general/stuff.vim:121:if filereadable("cscope.out")
general/stuff.vim:122:  silent cs add cscope.out
general/mappings.vim:106:" cscope
general/mappings.vim:107:nnoremap <c-\>s <plug>(quickr_cscope_symbols)
general/mappings.vim:108:nnoremap <c-\>c <plug>(quickr_cscope_callers)
general/mappings.vim:109:nnoremap <c-\>a <plug>(quickr_cscope_assignments)
```

Script I use to index with cscope + create a syntax highlighting file
`.semHighlight`:

```sh
output="./.semHighlight.vim"
cscope -bc "$@"
grep -P '\t#[[:alpha:]]' cscope.out |
	sed 's|\t#||g' |
	{ printf "syn keyword\tcDefine\t"; paste -s -d ' '; } > "$output"
grep -P '\tt[[:alpha:]]' cscope.out |
	sed 's|\tt||g' |
	{ printf "syn keyword\tcType\t"; paste -s -d ' '; } >> "$output"
```

Then in vim it's sourced:

```
autocmd BufEnter *.c,*.h if filereadable('.semHighlight.vim') | source .semHighlight.vim | endif
```

## Project

This project is about replacing cscope and custom highlighting scripts with a
more efficient tree-sitter based approach that accomplishes the same end
results.

- Is tree-sitter the proper choice for this?
  - how is the tree-sitter api in light of `nrk-style`? does it have custom
  allocator support? If not does it expose a sensible api or does it require
  micro managing many individual lifetimes?
- Would this be a suitable backend instead? https://github.com/skeeto/quicktags
  (its' public domain so we can fork/modify the code to our needs)
- Or maybe we should handroll our own parsing?

## Constrains

- Speed is important: fresh indexing should be *fast*, using multiple cores if needed.
- Startup speed of vim is important too: consider lazy approaches
- The vim(9)script gluing it together should be simple and small, i don't know much vimscript so the smaller it is the better.
