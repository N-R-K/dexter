// on-disk index segment format

_Static_assert(SIZEOF(Rec) == SEG_REC_LEN, "Rec is the on-disk record");

// session-owned front-matter cache: a 4-ary hash-trie keyed by the segment
// name's parsed hash, nodes in an append-only pool; {0} (rewind.beg NULL)
// caches nothing. whole records are never stored — a hit reloads them
// whole-file — but a segment's front and its PA_DEF records are cached
// together (see segs_insert), so a warm `def` answers from memory.
// invalidation evicts the entry (a tombstone); insert revives it in place.
// a full pool flushes every entry; a front plus its defs larger than
// three quarters of the pool never caches (and never flushes it)
struct SegEntry {
	struct SegEntry *child[4];
	u64      hash;
	Str      front;
	Str      defs; // plucked PA_DEF records, NULL when none retained
	SegHead  head;
	bool     valid;
};

// a name's place in a segment: `idx` is -1 when it is absent, `ok` is false when
// the table itself is damaged
typedef struct { i32 idx; bool ok; } NameHit;

typedef struct {
	Str  defs;       // the copied records, {0} when the block filled first
	Size defs_bytes; // total PA_DEF bytes in the segment, copied or not
	bool ok;         // every def record fit the block
	bool bad_attr;   // some record's attr is outside the attribute set (damage)
} PluckRes;

enum { SEGS_WALK_INSERT = 0x1, SEGS_WALK_SOFT = 0x2 };

static OsError
segment_write(Os *os, iptr fd, Parsed parsed, SegMeta meta, Arena scratch)
{
	for (Size i = 1; i < parsed.names.len; ++i) {
		ASSERT(str_cmp(*bag_at(&parsed.names, i - 1), *bag_at(&parsed.names, i)) < 0);
	}
	// name-blob offsets are i32 on disk, so the blob has to stay inside one
	Size names_bytes = 0;
	i32 *noff = NULL;
	if (parsed.names.len > 0) {
		noff = arena_array(&scratch, i32, parsed.names.len);
		for (Size i = 0; i < parsed.names.len; ++i) {
			Str *nm = bag_at(&parsed.names, i);
			Size n = nm->len + 1;
			if (n > MAXOF(i32) - names_bytes) {
				return err_fail(S("name table too large"));
			}
			noff[i] = CAST(i32, names_bytes);
			names_bytes += n;
		}
	}
	for (Size i = 0; i < parsed.recs.len; ++i) {
		Rec *r = bag_at(&parsed.recs, i);
		ASSERT(r->name < parsed.names.len);
		r->name = noff[r->name];
		if (r->scope >= 0) {
			ASSERT(r->scope < parsed.names.len);
			r->scope = noff[r->scope];
		}
	}
	sort_rec(&parsed.recs);

	Out *out = out_create(&scratch, os, fd, 1 << 14);
	out_str(out, S("DXTRDEV1"));
	out_i32le(out, SEG_FORMAT);
	out_i32le(out, SEG_CODEC);
	out_i64le(out, meta.path.len);
	out_i64le(out, parsed.names.len);
	out_i64le(out, parsed.recs.len);
	out_i64le(out, names_bytes);
	out_i64le(out, meta.src_size);
	out_i64le(out, meta.mtime_ns);
	out_u64le(out, meta.src_hash);
	out_u64le(out, meta.path_hash);

	out_str(out, meta.path);
	for (Size i = 0; i < parsed.names.len; ++i) {
		out_str(out, *bag_at(&parsed.names, i));
		out_str(out, S("\0"));
	}
	for (Size i = 0; i < parsed.names.len; ++i) {
		out_i32le(out, noff[i]);
	}
	for (Size i = 0; i < parsed.recs.len; ++i) {
		Rec *r = bag_at(&parsed.recs, i);
		out_i32le(out, r->name);
		out_i32le(out, r->scope);
		out_i32le(out, r->line);
		out_u16le(out, r->col);
		{
			u8 b[2];
			b[0] = r->kind;
			b[1] = r->attr;
			out_str(out, (Str){ b, 2 });
		}
	}
	out_flush(out);
	if (out->err) {
		return err_fail(S("cannot write the segment"));
	}
	return (OsError){0};
}

static SegHead
segment_head(Str bytes)
{
	SegHead ret = {0};
	if (bytes.len < SEG_HEADER_LEN) {
		return ret;
	}
	if (!str_eq(str_grab(bytes, SEG_MAGIC_LEN, STR_HEAD), S("DXTRDEV1"))) {
		return ret;
	}
	const u8 *p = bytes.s;
	i32 format = load_i32le(p + 8);
	i32 codec = load_i32le(p + 12);
	i64 path_len = load_i64le(p + 16);
	i64 name_count = load_i64le(p + 24);
	i64 rec_count = load_i64le(p + 32);
	i64 names_bytes = load_i64le(p + 40);
	i64 src_size = load_i64le(p + 48);
	i64 mtime_ns = load_i64le(p + 56);
	u64 src_hash = load_u64le(p + 64);
	u64 path_hash = load_u64le(p + 72);
	if (format != SEG_FORMAT || codec != SEG_CODEC) {
		return ret;
	}
	// every length in the header is untrusted: take each one out of what the
	// file has left before it is used
	Size left = bytes.len - SEG_HEADER_LEN;
	// a root-relative path is far shorter than this, and a reader that joins it
	// allocates from the arena: a header claiming more is damaged, not a path
	if (path_len < 0 || path_len > MIN(left, 1 << 12)) {
		return ret;
	}
	left -= path_len;
	if (names_bytes < 0 || names_bytes > left) {
		return ret;
	}
	left -= names_bytes;
	if (name_count < 0 || name_count > left / SIZEOF(i32)) {
		return ret;
	}
	left -= name_count * SIZEOF(i32);
	if (rec_count < 0 || rec_count > left / SEG_REC_LEN) {
		return ret;
	}
	// the offsets in the name table and the records are not checked here: a
	// reader that uses one has to require 0 <= off < names_bytes
	ret.ok = true;
	ret.path = (Str){ bytes.s + SEG_HEADER_LEN, path_len };
	ret.format = format;
	ret.name_count = name_count;
	ret.names_bytes = names_bytes;
	ret.rec_count = rec_count;
	ret.src_size = src_size;
	ret.mtime_ns = mtime_ns;
	ret.src_hash = src_hash;
	ret.path_hash = path_hash;
	ret.front_len = bytes.len - left;
	return ret;
}

// the segment's sorted name table searched in place, so no Str array has to be
// built for it. the seg dir is user-writable, so the table is untrusted: every
// offset is bounded by the blob and a name with no NUL in the blob is damage.
static NameHit
segment_bsearch(Str front, SegHead h, Str name)
{
	NameHit ret = { .idx = -1 };
	const u8 *blob = front.s + SEG_HEADER_LEN + h.path.len;
	const u8 *table = blob + h.names_bytes;
	Size lo = 0;
	Size hi = CAST(Size, h.name_count);
	while (lo < hi) {
		Size mid = lo + (hi - lo) / 2;
		i64 off = load_i32le(table + mid * SIZEOF(i32));
		if (off < 0 || off >= h.names_bytes) {
			return ret;
		}
		Str rest = { (u8 *)blob + off, CAST(Size, h.names_bytes - off) };
		Size end = str_index(rest, 0x0, 0x0);
		if (end < 0) {
			return ret; // the name runs into the offset table
		}
		Str got = { rest.s, end };
		int cmp = str_cmp(got, name);
		if (cmp < 0) {
			lo = mid + 1;
		} else if (cmp > 0) {
			hi = mid;
		} else {
			ret.idx = CAST(i32, mid);
			ret.ok = true;
			return ret;
		}
	}
	ret.ok = true; // a clean walk that found nothing
	return ret;
}

// the blob offset of `name` in this segment's table, -1 when absent; `ok` is
// false when the table itself is damaged
static OffHit
segment_name_off(Str front, SegHead h, Str name)
{
	OffHit ret = { .off = -1, .ok = true };
	NameHit hit = segment_bsearch(front, h, name);
	if (!hit.ok) {
		ret.ok = false;
		return ret;
	}
	if (hit.idx < 0) {
		return ret;
	}
	const u8 *table = front.s + SEG_HEADER_LEN + h.path.len + h.names_bytes;
	ret.off = load_i32le(table + CAST(Size, hit.idx) * SIZEOF(i32));
	return ret;
}

// the scope text at a record's scope offset in this segment (-1 is empty),
// bounded by the blob like a name; `ok` is false when the offset is damage
static ScopeHit
segment_scope_str(Str front, SegHead h, i32 off)
{
	ScopeHit ret = { .ok = true };
	if (off == -1) {
		return ret;
	}
	if (off < 0 || off >= h.names_bytes) {
		ret.ok = false;
		return ret;
	}
	const u8 *blob = front.s + SEG_HEADER_LEN + h.path.len;
	Str rest = { (u8 *)blob + off, CAST(Size, h.names_bytes - off) };
	Size end = str_index(rest, 0x0, 0x0);
	if (end < 0) {
		ret.ok = false;
		return ret;
	}
	ret.text = (Str){ rest.s, end };
	return ret;
}

static bool
segment_data_ok(Str bytes, SegHead h)
{
	Size end = SEG_HEADER_LEN + h.path.len + CAST(Size, h.names_bytes)
		+ CAST(Size, h.name_count) * SIZEOF(i32)
		+ CAST(Size, h.rec_count) * SEG_REC_LEN;
	if (end != bytes.len) {
		return false;
	}
	const u8 *blob = bytes.s + SEG_HEADER_LEN + h.path.len;
	const u8 *table = blob + h.names_bytes;
	Size next = 0;
	Str prev = {0};
	for (Size i = 0; i < CAST(Size, h.name_count); ++i) {
		i32 off = load_i32le(table + i * SIZEOF(i32));
		if (off < 0 || CAST(Size, off) != next || next >= CAST(Size, h.names_bytes)) {
			return false;
		}
		Str rest = { (u8 *)blob + next, CAST(Size, h.names_bytes) - next };
		Size len = str_index(rest, 0x0, 0x0);
		if (len <= 0) {
			return false;
		}
		Str name = str_grab(rest, len, STR_HEAD);
		if (i > 0 && str_cmp(prev, name) >= 0) {
			return false;
		}
		prev = name;
		next += len + 1;
	}
	if (next != CAST(Size, h.names_bytes)) {
		return false;
	}
	const u8 *recs = table + CAST(Size, h.name_count) * SIZEOF(i32);
	i32 prev_off = 0, prev_line = 0;
	u16 prev_col = 0;
	u8 prev_kind = 0, prev_attr = 0;
	for (Size i = 0; i < CAST(Size, h.rec_count); ++i) {
		const u8 *rec = recs + i * SEG_REC_LEN;
		i32 off = load_i32le(rec);
		if (off < 0 || off >= h.names_bytes || (off > 0 && blob[off - 1] != 0)) {
			return false;
		}
		i32 soff = load_i32le(rec + 4);
		if (soff != -1 && (soff < 0 || soff >= h.names_bytes ||
			(soff > 0 && blob[soff - 1] != 0))) {
			return false;
		}
		if (rec[14] > PK_PARAM || rec[15] >= 8) {
			return false;
		}
		i32 line = load_i32le(rec + 8);
		u16 col = load_u16le(rec + 12);
		// queries binary-search a name's record run, so sorted record
		// order (the rec_cmp tuple, scope excluded) is load-bearing
		if (i > 0) {
			bool before = false;
			if (off != prev_off) {
				before = off < prev_off;
			} else if (line != prev_line) {
				before = line < prev_line;
			} else if (col != prev_col) {
				before = col < prev_col;
			} else if (rec[14] != prev_kind) {
				before = rec[14] < prev_kind;
			} else {
				before = rec[15] < prev_attr;
			}
			if (before) {
				return false;
			}
		}
		prev_off = off;
		prev_line = line;
		prev_col = col;
		prev_kind = rec[14];
		prev_attr = rec[15];
	}
	return true;
}

static SegHash
segment_name_hash(Str name)
{
	SegHash ret = {0};
	if (name.len != 20 || !str_match(name, S(".seg"), STR_TAIL)) {
		return ret;
	}
	u64 hash = 0;
	for (Size i = 0; i < 16; ++i) {
		u8 c = name.s[i];
		int v = 0;
		if (c >= '0' && c <= '9') {
			v = c - '0';
		} else if (c >= 'A' && c <= 'F') {
			v = c - 'A' + 10;
		} else {
			return ret;
		}
		hash = (hash << 4) | CAST(u64, v); // the branches bound v to 0..15
	}
	ret.hash = hash;
	ret.ok = true;
	return ret;
}

// walk the trie for `hash`: lookup only returns the matching node or NULL;
// SEGS_WALK_INSERT allocates a missing node at the terminal NULL slot, or
// returns NULL with nothing linked when SEGS_WALK_SOFT fails. the key is the
// hash itself, so the 32-level walk is exact (no collision chain)
static SegEntry *
segs_walk(SegsStore *store, u64 hash, int flags)
{
	SegEntry **slot = &store->root;
	for (u64 h = hash; *slot != NULL; h <<= 2) {
		if ((*slot)->hash == hash) {
			return *slot;
		}
		slot = &(*slot)->child[h >> 62];
	}
	if (!(flags & SEGS_WALK_INSERT)) {
		return NULL;
	}
	SegEntry *e;
	if (flags & SEGS_WALK_SOFT) {
		e = arena_item_soft(&store->pool, SegEntry);
	} else {
		e = arena_item(&store->pool, SegEntry);
	}
	if (e == NULL) {
		return NULL;
	}
	e->hash = hash;
	*slot = e;
	return e;
}

static SegEntry *
segs_lookup(SegsStore *store, Str name)
{
	SegHash nh = segment_name_hash(name);
	ASSERT(nh.ok);
	SegEntry *e = segs_walk(store, nh.hash, 0x0);
	return e != NULL && e->valid ? e : NULL;
}

// an invalid entry holds no slices: tombstone nodes persist in the trie,
// so zeroing here makes a revive that forgets a slice yield {0} instead
// of resurrecting the previous file's bytes
static void
segs_evict(SegEntry *e)
{
	e->front = (Str){0};
	e->defs = (Str){0};
	e->head = (SegHead){0};
	e->valid = false;
}

static void
segs_invalidate(SegsStore *store, Str name)
{
	SegHash nh = segment_name_hash(name);
	ASSERT(nh.ok);
	SegEntry *e = segs_walk(store, nh.hash, 0x0);
	if (e != NULL) {
		segs_evict(e);
	}
}

static void
segs_clear(SegsStore *store)
{
	store->pool = store->rewind;
	store->root = NULL;
}

// scan a freshly read segment's records once, copying its PA_DEF records
// into one block: the whole remaining pool, soft-allocated up front and
// trimmed by rewind to the cursor on success — so the happy path needs
// no size ahead. when the block fills first, the rest of the scan only
// counts, and the caller decides from defs_bytes whether a flush-and-
// retry can fit (see segs_insert)
static PluckRes
segs_pluck_defs(SegsStore *store, Str recs)
{
	Size avail = store->pool.end - store->pool.beg;
	u8 *copy = arena_array_soft(&store->pool, u8, avail);
	ASSERT(copy != NULL); // the whole remainder always fits itself
	u8 *dst = copy;
	u8 *end = copy + avail;
	Size total = 0;
	bool bad_attr = false;
	Size nrecs = recs.len / SEG_REC_LEN;
	u8 *rec = recs.s;
	for (Size i = 0; i < nrecs; ++i) {
		if (rec[15] >= 8) { // an attr outside the attribute set is damage
			bad_attr = true;
		}
		if (rec[15] == PA_DEF) { // attr is the last byte of a record
			total += SEG_REC_LEN;
			if (dst + SEG_REC_LEN <= end) {
				for (Size k = 0; k < SEG_REC_LEN; ++k) {
					*dst++ = rec[k];
				}
			}
		}
		rec += SEG_REC_LEN;
	}
	Size copied = dst - copy;
	arena_rewind(&store->pool, dst);
	if (copied == total) {
		return (PluckRes){ (Str){ copy, copied }, total, true, bad_attr };
	}
	return (PluckRes){ (Str){0}, total, false, bad_attr };
}

static void
segs_insert(SegsStore *store, Str name, Str front, SegHead head, Str recs)
{
	if (store->rewind.beg == NULL) {
		return; // no pool: caching is off (the CLI's NULL-store case)
	}
	SegHash nh = segment_name_hash(name);
	ASSERT(nh.ok && front.len > 0);
	// pluck exactly the records the head counts: bytes past rec_count are
	// not records (every other reader bounds by rec_count), and copying
	// them would let a warm `def` emit hits a cold one never sees
	Str srecs = { recs.s, CAST(Size, head.rec_count) * SEG_REC_LEN };

	// soft pass: front copy, then the plucked defs. oversized payloads
	// (front plus the segment's true def bytes) cache nothing and never
	// flush; any other soft failure flushes the cache and retries with
	// hard allocs, which the size bound guarantees fit the empty pool
	Arena tail = store->pool;
	Str pfront = str_dup_soft(&store->pool, front);
	PluckRes r = segs_pluck_defs(store, srecs);
	if (r.bad_attr) {
		arena_rewind(&store->pool, tail.beg);
		return; // damaged records: never cached, so queries keep checking them whole-file
	}
	Size cache_cap = store->rewind.end - store->rewind.beg;
	if (front.len + r.defs_bytes > cache_cap/4*3) {
		arena_rewind(&store->pool, tail.beg);
		return; // oversized: never cached, and never flushes the pool
	}
	SegEntry *e = NULL;
	if (pfront.s != NULL && r.ok) {
		e = segs_walk(store, nh.hash, SEGS_WALK_INSERT | SEGS_WALK_SOFT);
	}
	if (e == NULL) {
		segs_clear(store);
		pfront = str_dup(&store->pool, front);
		r = segs_pluck_defs(store, srecs);
		ASSERT(r.ok); // the bound above: front plus defs fit the empty pool
		e = segs_walk(store, nh.hash, SEGS_WALK_INSERT);
	}
	e->front = pfront;
	e->defs = r.defs; // len 0 retained too: the segment has no defs
	// head.path is the one field slicing the caller's buffer: re-aim it at
	// the pool copy (a front-only slice cannot re-parse: segment_head
	// bounds rec_count against the record bytes a front does not hold)
	ASSERT(head.ok && head.front_len == front.len);
	e->head = head;
	e->head.path = (Str){ pfront.s + SEG_HEADER_LEN, head.path.len };
	e->valid = true;
}

static SegLoad
segment_load(SegsStore *store, Os *os, Arena *a, Str seg_path, int flags)
{
	SegLoad ret = {0};
	Str name = str_chop(seg_path, '/', STR_REVERSE).tail;
	SegEntry *entry = store ? segs_lookup(store, name) : NULL;
	if (entry && !(flags & SEGS_WANT_RECS)) {
		ret.front = entry->front;
		ret.head = entry->head;
		ret.defs = entry->defs;
		ret.ok = true;
		return ret; // cache hit: recs.s stays NULL, no disk read
	}
	bool had = entry != NULL;
	OsFile seg = os_read_file(os, a, seg_path);
	if (!err_ok(seg.err)) {
		if (had) {
			segs_evict(entry); // a failed reload evicts the stale entry
		}
		return ret;
	}
	SegHead h = segment_head(seg.text);
	if (!h.ok) {
		if (had) {
			segs_evict(entry);
		}
		return ret;
	}
	ret.front = str_grab(seg.text, h.front_len, STR_HEAD);
	ret.recs = str_shave(seg.text, h.front_len, STR_HEAD);
	ret.head = h;
	ret.ok = true;
	if (store && !had) {
		segs_insert(store, name, ret.front, ret.head, ret.recs);
	}
	return ret;
}

static Str
segment_name(Arena *a, Str rel)
{
	u8 hex[16];
	return str_cat(a, hex_u64(hex, str_hash(rel)), S(".seg"));
}

static Str
segment_path(Arena *a, Str seg_dir, Str rel)
{
	Str name = segment_name(a, rel);
	return path_join(a, seg_dir, name);
}
