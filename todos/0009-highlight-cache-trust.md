# .dexter/highlight.vim is :source'd on BufEnter with no trust check

Filed: 2026-12-13

Where: `dexter#Highlight` (`Highlight`, the `execute 'source ' ..
fnameescape(file)`) in `editors/vim/autoload/dexter.vim`; the `BufEnter`
autocmd in `editors/vim/plugin/dexter.vim`; the cache writer
`sync_maybe_highlight` in `src/sync.c`; the contract is stated in
`docs/vim-plugin.md` "Highlight cache" ("Treat `highlight.vim` as trusted
code").

Scenario: a tarred tree (preserved mtimes) ships a crafted `.dexter/`
directory whose `highlight.vim` holds arbitrary Vimscript. Merely opening
a C/C++ file in it sources the file — no command run, no prompt. The
session refresh rewrites the cache only when a segment was indexed or
removed, the format was reset, or it is missing, so a planted cache
sitting alongside segments whose recorded mtimes still match the shipped
sources persists across refreshes. A plain `git clone` is the weaker
vector: fresh checkout mtimes make the refresh re-index and rewrite the
cache before the session answers. `:sandbox source` is not a fix: Vim
rejects `:syntax` under E48 (doc-stated).

Investigate options: (a) once-per-root trust prompt (`confirm()`, cached
for the session), (b) an option (name TBD, via `dexter#OptionsSet` —
the key must also join `OptionsSet`'s valid-key list or it is rejected
as unknown) such as always/prompt/never for auto-sourcing, (c) only
source caches this session's own refresh actually (re)wrote, detected by
comparing cache mtime/content before the first highlight query against
after the refresh lands (observed change this session). Comparing mtime
against session spawn alone is forgeable: a tar can carry a future-dated
`highlight.vim` (`getftime()` also has 1 s granularity).

Unknowns: whether `confirm()` from a `BufEnter` autocmd is acceptable
UX; the right default for existing users (prompting is a behaviour
change).

Test needed: fixture project with a planted `highlight.vim` that writes a
marker file; declining (or the never setting) leaves the marker absent,
accepting sources it.
