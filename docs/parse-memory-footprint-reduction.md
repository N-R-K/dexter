# Parse memory footprint: measurements and applied reductions

Status: the scope memo, survivor-dup removal and segmented bags below are
applied. Peak figures measured on sqlite3.c (`DEXTER_NTHREADS=1`).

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

## Applied: segmented arrays (bag) for names/recs

`ParseCtx`'s names/recs and `Parsed`'s names/recs are NRK geometric bags
(`BAG(T)` in `src/core.c`, beside `vec__grow`): a fixed chunk-pointer
table plus doubling chunks (8, 16, 32, ... elements) allocated once from
the bump arena and never moved or copied, so interleaved pushes abandon
nothing. `segment_write` reads and sorts the bags in place through
`bag_at`; there is no flattening copy and no recs permutation.

- Building names are `NameEnt` (`src/segment.c`): the text slice plus
  `orig`, the raw slot the entry was pushed at. Sorting by text destroys
  the raw order records index into, so the rank of a raw slot cannot be
  recovered from the sorted bag alone; `parsed_finish` sorts the
  `NameBag` in place, then walks it once collecting the unique
  survivors into the finished `StrBag` and each raw slot's unique rank
  into an `I32Bag` permutation, and remaps records through that bag.
- Measured peak on sqlite3.c: **~27.7 MiB (~3.0x source)**, down from
  ~46.8 MiB, putting the 128 MiB slice-floor ceiling at ~44 MB of
  source. Init wall unchanged within noise (~3.2 s both designs,
  `DEXTER_NTHREADS=1`); max RSS ~199 MiB -> ~183 MiB. Segment output
  is byte-identical to the vec design.
- Segmented allocation replaces the growth-copy memcpy with one
  allocation per chunk.

## Rejected candidates (gain, cost, verdict)

- **Counting pre-pass** (exact-fit reserve): -21.84 MB post-memo
  pre-bag (peak 27.3 MB) but +1 tree walk per file (~+10-15% wall on
  sqlite3.c). Superseded by bags, which reach ~27.7 MiB with no extra
  walk; remaining gain is only chunk overshoot.
- **Fixed reserve from source size**: `src/24` measured well on
  sqlite3.c but record density varies 10-23 B/record across a corpus
  (dexter's own sources, sqlite3.h, shell.c); undershoot abandons the
  reserve and ends worse than today on dense files. Rejected.
- **Per-vec sub-arenas** (in-place growth): -16.78 MB post-memo
  pre-bag (the growth copies). Superseded by bags, which never copy
  on growth; remaining gain nil.
- **Source outside the arena**: -9.58 MB exactly, also removes the
  read copy. The mmap variant is rejected permanently
  ([adr/0001](adr/0001-no-mmap-for-file-contents.md)); a malloc-backed
  variant still costs a new `os_*` primitive, lifetime management, and
  fake-platform support, and stays deferred with the triggers above.
- **i32 permutation dedup** (instead of Str uniq copy): -4.16 MB
  post-memo. Superseded by the bag design above, whose permutation bag
  only carries raw -> unique ranks after the in-bag sort. Not standalone.
- **Packed (offset,len) name entries** (8 B vs 16 B Str): -8.39 MB
  post-memo pre-bag in the names vec; against the 24 B `NameEnt` the
  remaining gain is ~8 B per raw entry. Reworks emit/finish and needs
  a comparator that dereferences the source. Not worth it alone.
- **Skipping the noff table** in `segment_write` (recompute prefix
  sums): ~64 KiB. Trivial either way; ignore.
- **Hash-trie scope interning**: bounded saving over the 1-entry memo
  is <=91 KB (~5.7k pushes remain, most of them distinct scopes).
  A hash-trie only pays if it also interns record *names* (~16.5k
  unique of ~363k), which is a separate, larger redesign of
  `parsed_finish` remapping. Not pursued.

## Revisit triggers

- A real source file approaches ~44 MB (the post-bag 128 MiB
  slice floor at ~3.0x), or
- RSS (tree-sitter malloc + arena) becomes the binding constraint
  rather than the arena slice floor.

