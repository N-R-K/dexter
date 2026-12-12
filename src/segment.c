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
} SegHead;

// a segment's place in a `def` walk: `idx` indexes the listing, `score`
// counts the path components it shares with the buffer file; sorted by
// score descending, `idx` ascending on ties, so ties keep listing order
typedef struct { Size idx; Size score; } SegOrder;

static void sort_rec(RecBag *v); // defined in sort.c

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
