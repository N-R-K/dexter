// on-disk index segment format (included by dexter.c)

// index record: sorted here, laid out by the segment format
// 16 bytes on disk: an i32 name offset, an i32 scope offset (-1 for none), u32
// line, u16 col and the two one-byte role fields (kind, attr)
typedef struct {
	i32 name;  // name index while building, name-blob offset on disk
	i32 scope; // name index while building, name-blob offset on disk, -1 = none
	u32 line;
	u16 col;
	u8  kind;
	u8  attr;
} Rec;

typedef struct { Rec *data; Size len, cap; } RecVec;

typedef struct {
	StrVec names;
	RecVec recs;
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
	u32  format;
	i64  name_count;
	i64  names_bytes;
	i64  rec_count;
	i64  src_size;
	i64  mtime_ns;
	u64  src_hash;
	u64  path_hash;
} SegHead;

//// sort

enum { SORT_STR = 1 << 0, SORT_REC = 1 << 1, SORT_SEGORDER = 1 << 2 };

// a segment's place in a `def` walk: `idx` indexes the listing, `score`
// counts the path components it shares with the buffer file; sorted by
// score descending, `idx` ascending on ties, so ties keep listing order
typedef struct { Size idx; Size score; } SegOrder;

static int
rec_cmp(Rec a, Rec b)
{
	if (a.name < b.name) { return -1; }
	if (a.name > b.name) { return 1; }
	if (a.line < b.line) { return -1; }
	if (a.line > b.line) { return 1; }
	if (a.col < b.col) { return -1; }
	if (a.col > b.col) { return 1; }
	if (a.kind < b.kind) { return -1; }
	if (a.kind > b.kind) { return 1; }
	if (a.attr < b.attr) { return -1; }
	if (a.attr > b.attr) { return 1; }
	return 0;
}

static void
sort_swap(u8 *a, u8 *b, int kind)
{
	switch (kind) {
	case SORT_STR: {
		Str t = *(Str *)a;
		*(Str *)a = *(Str *)b;
		*(Str *)b = t;
	} break;
	case SORT_REC: {
		Rec t = *(Rec *)a;
		*(Rec *)a = *(Rec *)b;
		*(Rec *)b = t;
	} break;
	case SORT_SEGORDER: {
		SegOrder t = *(SegOrder *)a;
		*(SegOrder *)a = *(SegOrder *)b;
		*(SegOrder *)b = t;
	} break;
	default:
		ASSERT(0);
	}
}

static int
sort_cmp(u8 *base, Size a, Size b, int kind)
{
	switch (kind) {
	case SORT_STR:
		return str_cmp(*(Str *)(base + a), *(Str *)(base + b));
	case SORT_REC:
		return rec_cmp(*(Rec *)(base + a), *(Rec *)(base + b));
	case SORT_SEGORDER: {
		SegOrder x = *(SegOrder *)(base + a);
		SegOrder y = *(SegOrder *)(base + b);
		if (x.score > y.score) { return -1; }
		if (x.score < y.score) { return 1; }
		if (x.idx < y.idx) { return -1; }
		if (x.idx > y.idx) { return 1; }
		return 0;
	}
	default:
		ASSERT(0);
	}
	return 0;
}

static Size
sort_parent(Size pos, Size item_size, Size lsbit)
{
	pos -= item_size;
	if (pos & lsbit) {
		pos -= item_size;
	}
	return pos / 2;
}

static void
sort(void *v, Size n, int kind)
{
	Size item_size = 0;
	switch (kind) {
	case SORT_STR:
		item_size = SIZEOF(Str);
		break;
	case SORT_REC:
		item_size = SIZEOF(Rec);
		break;
	case SORT_SEGORDER:
		item_size = SIZEOF(SegOrder);
		break;
	default:
		ASSERT(0);
	}
	if (n <= 1) {
		return;
	}

	u8 *p = v;
	Size size = n * item_size;
	Size root = (n / 2) * item_size;
	Size lsbit = item_size & (0 - item_size);
	bool skip = false;

	for (;;) {
		if (root > 0) {
			root -= skip ? (item_size * 2) : item_size;
		} else if (size > (item_size * 4)) {
			size -= item_size;
			sort_swap(p, p + size, kind);
			skip = sort_cmp(p, item_size, item_size + item_size, kind) <= 0;
			root = skip ? (item_size * 2) : item_size;
			size -= item_size;
			sort_swap(p + root, p + size, kind);
		} else if (size > 0) {
			size -= item_size;
			sort_swap(p, p + size, kind);
		} else {
			break;
		}

		Size leaf = root;
		for (;;) {
			Size left = (leaf * 2) + item_size;
			Size right = left + item_size;
			if (left >= size) {
				break;
			}
			leaf = left;
			if (right < size && sort_cmp(p, right, left, kind) >= 0) {
				leaf = right;
			}
		}
		Size pos = leaf;
		while (pos != root && sort_cmp(p, root, pos, kind) >= 0) {
			pos = sort_parent(pos, item_size, lsbit);
		}
		Size correct = pos;
		while (pos != root) {
			pos = sort_parent(pos, item_size, lsbit);
			sort_swap(p + pos, p + correct, kind);
		}
	}
}

static void
sort_str(Str *v, Size n)
{
	sort(v, n, SORT_STR);
}

static void
sort_rec(Rec *v, Size n)
{
	sort(v, n, SORT_REC);
}

static void
sort_segorder(SegOrder *v, Size n)
{
	sort(v, n, SORT_SEGORDER);
}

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
		ASSERT(str_cmp(parsed.names.data[i - 1], parsed.names.data[i]) < 0);
	}
	// name-blob offsets are i32 on disk, so the blob has to stay inside one
	Size names_bytes = 0;
	i32 *noff = NULL;
	if (parsed.names.len > 0) {
		noff = arena_array(&scratch, i32, parsed.names.len);
		for (Size i = 0; i < parsed.names.len; ++i) {
			Size n = parsed.names.data[i].len + 1;
			if (n > MAXOF(i32) - names_bytes) {
				return err_fail(S("name table too large"));
			}
			noff[i] = CAST(i32, names_bytes);
			names_bytes += n;
		}
	}
	for (Size i = 0; i < parsed.recs.len; ++i) {
		ASSERT(parsed.recs.data[i].name < parsed.names.len);
		parsed.recs.data[i].name = noff[parsed.recs.data[i].name];
		if (parsed.recs.data[i].scope >= 0) {
			ASSERT(parsed.recs.data[i].scope < parsed.names.len);
			parsed.recs.data[i].scope = noff[parsed.recs.data[i].scope];
		}
	}
	sort_rec(parsed.recs.data, parsed.recs.len);

	Out *out = out_create(&scratch, os, fd, 1 << 14);
	out_str(out, S("DXTRDEV1"));
	out_u32le(out, SEG_FORMAT);
	out_u32le(out, SEG_CODEC);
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
		out_str(out, parsed.names.data[i]);
		out_str(out, S("\0"));
	}
	for (Size i = 0; i < parsed.names.len; ++i) {
		out_i32le(out, noff[i]);
	}
	for (Size i = 0; i < parsed.recs.len; ++i) {
		out_i32le(out, parsed.recs.data[i].name);
		out_i32le(out, parsed.recs.data[i].scope);
		out_u32le(out, parsed.recs.data[i].line);
		out_u16le(out, parsed.recs.data[i].col);
		{
			u8 b[2];
			b[0] = parsed.recs.data[i].kind;
			b[1] = parsed.recs.data[i].attr;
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
	u32 format = load_u32le(p + 8);
	u32 codec = load_u32le(p + 12);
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
