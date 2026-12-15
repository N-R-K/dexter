// on-disk index segment format (included by dexter.c)

// index record: sorted here, laid out by the segment format
// 16 bytes on disk: an i32 name offset, an i32 scope offset (-1 for none), i32
// line, u16 col and the two one-byte role fields (kind, attr)
// col stays u16: packed record field, clamped at emit (the clamp is the contract)
typedef struct {
	i32 name;  // name index while building, name-blob offset on disk
	i32 scope; // name index while building, name-blob offset on disk, -1 = none
	i32 line;
	u16 col;
	u8  kind;
	u8  attr;
} Rec;

typedef struct { BAG(Rec); } RecBag;

// a building name: the text slice plus the raw slot it was pushed at, so
// sorting by text can still remap records to their unique rank
typedef struct {
	u8 *s;
	i32 len;
	i32 orig;
} NameEnt;

typedef struct { BAG(NameEnt); } NameBag;

typedef struct {
	StrBag names; // sorted and unique; len is the unique count
	RecBag recs;
} Parsed;

typedef struct {
	Str path;
	i64 src_size;
	i64 mtime_ns;
	u64 src_hash;
	u64 path_hash;
} SegMeta;

typedef struct {
	bool ok;
	Str  path;
	i32  format;
	i64  name_count;
	i64  names_bytes;
	i64  rec_count;
	i64  src_size;
	i64  mtime_ns;
	u64  src_hash;
	u64  path_hash;
	Size front_len;
} SegHead;

// session-owned front-matter cache: an append-only pool of entries
// {filename, front bytes, head}, newest first; {0} (rewind.beg NULL) caches
// nothing. records are never stored — a hit reloads them whole-file. a
// full pool flushes every entry; a front larger than the pool never caches
typedef struct SegEntry {
	struct SegEntry *next;
	Str      name;
	Str      front;
	SegHead  head;
	bool     valid;
} SegEntry;

typedef struct {
	Arena     pool;
	Arena     rewind; // the empty pool, assigned back on flush; never allocated through
	SegEntry *ents;
} SegsStore;

enum { SEGS_WANT_RECS = 0x1 };

// a segment's place in a `def` walk: `idx` indexes the listing, `score`
// counts the path components it shares with the buffer file; sorted by
// score descending, `idx` ascending on ties, so ties keep listing order
typedef struct { Size idx; Size score; } SegOrder;

static void      sort_rec(RecBag *v); // defined in sort.c
static SegEntry *segs_lookup(SegsStore *store, Str name);
static void      segs_invalidate(SegsStore *store, Str name);
static void      segs_clear(SegsStore *store);
static void      segs_insert(SegsStore *store, Str name, Str front, SegHead head);

//// segment

enum {
	SEG_MAGIC_LEN = 8,
	SEG_HEADER_LEN = 80,
	SEG_REC_LEN = 16,
	SEG_FORMAT = 3,
	SEG_CODEC = 0,
};
_Static_assert(SIZEOF(Rec) == SEG_REC_LEN, "Rec is the on-disk record");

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

static SegEntry *
segs_lookup(SegsStore *store, Str name)
{
	for (SegEntry *e = store->ents; e != NULL; e = e->next) {
		if (e->valid && str_eq(e->name, name)) {
			return e;
		}
	}
	return NULL;
}

static void
segs_invalidate(SegsStore *store, Str name)
{
	for (SegEntry *e = store->ents; e != NULL; e = e->next) {
		if (str_eq(e->name, name)) {
			e->valid = false;
		}
	}
}

static void
segs_clear(SegsStore *store)
{
	store->pool = store->rewind;
	store->ents = NULL;
}

static void
segs_insert(SegsStore *store, Str name, Str front, SegHead head)
{
	if (store->rewind.beg == NULL) {
		return; // no pool: caching is off (the CLI's NULL-store case)
	}
	Size cache_cap = store->rewind.end - store->rewind.beg;
	Size cache_three_quarters = cache_cap/4 * 3;
	if (front.len > cache_three_quarters) {
		return; // oversized: never cached, and never flushes the pool
	}
	ASSERT(front.len > 0 && name.len > 0);

	Str pfront = str_dup_soft(&store->pool, front);
	Str namecopy = str_dup_soft(&store->pool, name);
	SegEntry *e = arena_item_soft(&store->pool, SegEntry);
	if (pfront.s == NULL || namecopy.s == NULL || e == NULL) {
		segs_clear(store);
		pfront = str_dup(&store->pool, front);
		namecopy = str_dup(&store->pool, name);
		e = arena_item(&store->pool, SegEntry);
	}
	e->front = pfront;
	e->name = namecopy;
	e->valid = true;
	// head.path is the one field slicing the caller's buffer: re-aim it at
	// the pool copy (a front-only slice cannot re-parse: segment_head
	// bounds rec_count against the record bytes a front does not hold)
	ASSERT(head.ok && head.front_len == front.len);
	e->head = head;
	e->head.path = (Str){ pfront.s + SEG_HEADER_LEN, head.path.len };
	e->next = store->ents;
	store->ents = e;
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
