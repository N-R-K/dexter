# Parse memory footprint: measurements and deferred reductions

Status: the scope memo and survivor-dup removal below are applied; the
segmented-array design is deferred, recorded here so the measurements are
not lost.

## Baseline: where the peak goes

Measured with temporary allocation accounting (per-phase arena-front
snapshots + `vec__grow` copy/extend counters), since removed.
Subject: `sqlite3.c`, amalgamation 3.54.1, ~9.1 MiB source,
`DEXTER_NTHREADS=1`. Peak worker arena before any reduction:
**~68.0 MiB, ~7.5x source**. (PLAN.md's historical
71.7 MiB / 9.8 MiB figure is the same phenomenon on a nearby version.)

| Component | MiB | % | Dead at peak |
|---|---|---|---|
| Source copy in arena | ~9.1 | 13.4% | 0 (names slice into it) |
| `names` vec (~697k entries) | ~32.0 | 47.0% | ~16.0 growth copies + ~5.4 cap slack |
| `recs` vec (~363k records) | ~16.0 | 23.5% | ~8.0 growth copies + ~2.5 cap slack |
| `parsed_finish` uniq copy | ~10.6 | 15.6% | ~10.4 (only ~16.5k unique names) |
| Survivor dup bytes | ~0.2 | 0.3% | all (redundant while src lives) |
| noff table + Out buffer + paths | ~80 KiB | 0.1% | ~0 |

About 62% of the peak is dead. Root causes: (1) names/recs growths
interleave, so neither backing is at the arena front when it grows and
every doubling copies+abandons the old backing; (2) power-of-two caps
overshoot length by up to 2x; (3) `emit_named` pushed the enclosing
scope per record (~333k of ~697k raw names), and `parsed_finish`
copies all raw names to dedup them.

Tree-sitter's own `malloc` tree is outside this accounting; whole
process RSS on sqlite3.c was 217 MB before reductions.

## Applied reductions

- **Last-scope memo** in `emit_named`: the walk emits one scope's
  records contiguously, so memoizing the last pushed scope's index
  cuts scope pushes ~333k -> ~5.7k. Last-16 ring
  cache measured ~5.4k pushes (saves ~5 KB arena, both lengths under
  the same vec capacity) -- not worth the scan/complexity.
- **Survivor dup removal**: `strs_sortuniq` survivors are slices of
  the source, which outlives `segment_write` in the same per-file
  scratch pass. Removing the dup also removes the `Arena` parameter
  from `strs_sortuniq`.
- Combined peak after these: **~46.8 MiB (~5.1x source)**;
  segment byte-identical (sha256 verified on the same file).

## Deferred candidate: segmented arrays (bag) for names/recs

Replace `ParseCtx`'s `StrVec names` / `RecVec recs` with chunked bags:
fixed-size chunks (e.g. 4,096 entries = 64 KiB) plus a chunk-pointer
table, allocated once each from the bump arena and never copied.
Consumed ~= `ceil(len/4096)*4096*16 B`, i.e. exact-fit without a
counting pass and without the ~10% parse-time cost of re-walking the
tree (walk = 460 ms of sqlite3.c's 3.0 s wall).

- `parsed_finish` already copies names into the contiguous `uniq`
  array; a bag feeds that copy chunk-wise. Recs are flattened into a
  contiguous `Rec` array during the existing remap loop in
  `parsed_finish`. `Parsed`, `segment_write`, `sort_rec` and all
  `StrVec`/`RecVec` APIs stay unchanged: touch list is a new bag type
  beside `vec__grow` in `core.c` plus `ParseCtx`/`emit_named`/
  `parsed_finish` in `parse.c` (two files).
- Caveat: during flattening, bag and flat array coexist (bump arena
  cannot reclaim the bag), so recs peak is 2x live bytes instead of
  exact-fit. Still beats today's vec (cap + abandoned copies).
- Expected peak (post-memo baseline -> segmented): names peak
  22.68 MB -> 11.81 MB; recs 16.78 MB -> 11.62 MB; **total ~33.1 MB**.
- A permutation-sort variant (bag + i32 index array, no flatten)
  would reach ~28.7 MB but changes `Parsed`'s recs type, dragging in
  `segment_write`, the sort engine's contiguity assumption, and test
  helpers -- rejected as disproportionate for the extra ~4.4 MB.
- No regression expected: segmented allocation replaces ~16.78 MB of
  growth-copy memcpy with ~180 chunk allocations.

## Rejected candidates (gain, cost, verdict)

- **Counting pre-pass** (exact-fit reserve): -21.84 MB post-memo
  (peak 27.3 MB) but +1 tree walk per file (~+10-15% wall on
  sqlite3.c). Rejected on performance.
- **Fixed reserve from source size**: `src/24` measured well on
  sqlite3.c but record density varies 10-23 B/record across a corpus
  (dexter's own sources, sqlite3.h, shell.c); undershoot abandons the
  reserve and ends worse than today on dense files. Rejected.
- **Per-vec sub-arenas** (in-place growth): -16.78 MB post-memo (the
  growth copies). No heuristic risk to correctness of output, but a
  split ratio must be chosen and one-sided exhaustion `oom()`s where
  the current design might succeed. Revisit only if the 128 MiB slice
  floor binds on a real file (source >~26 MB post-memo).
- **Source outside the arena**: -9.58 MB exactly, also removes the
  read copy. The mmap variant is rejected permanently
  ([adr/0001](adr/0001-no-mmap-for-file-contents.md)); a malloc-backed
  variant still costs a new `os_*` primitive, lifetime management, and
  fake-platform support, and stays deferred with the triggers above.
- **i32 permutation dedup** (instead of Str uniq copy): -4.16 MB
  post-memo. Only attractive bundled with permutation recs sorting.
  Not standalone.
- **Packed (offset,len) name entries** (8 B vs 16 B Str): -8.39 MB
  post-memo in the names vec. Reworks emit/finish and needs a
  comparator that dereferences the source. Not worth it alone.
- **Skipping the noff table** in `segment_write` (recompute prefix
  sums): ~64 KiB. Trivial either way; ignore.
- **Hash-trie scope interning**: bounded saving over the 1-entry memo
  is <=91 KB (~5.7k pushes remain, most of them distinct scopes).
  A hash-trie only pays if it also interns record *names* (~16.5k
  unique of ~363k), which is a separate, larger redesign of
  `parsed_finish` remapping. Not pursued.

## Revisit triggers

- A real source file approaches ~26 MB (the post-memo 128 MiB slice
  floor at ~5.1x), or
- RSS (tree-sitter malloc + arena) becomes the binding constraint
  rather than the arena slice floor.

Combined ceiling if all viable items above were done: ~13.5 MB peak
on sqlite3.c.
