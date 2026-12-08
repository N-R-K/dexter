// on-disk index segment format (included by dexter.c)

// index record: sorted here, laid out by the segment format
typedef struct {
	u32 name; // name index while building, name-blob offset on disk
	u32 line;
	u16 col;
	u8  kind;
	u8  attr;
} Rec;

typedef struct {
	Str  *names;
	Size  nnames;
	Rec  *recs;
	Size  nrecs;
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
	u32  name_count;
	u32  rec_count;
	i64  src_size;
	i64  mtime_ns;
	u64  src_hash;
	u64  path_hash;
} SegHead;

//// sort

enum { SORT_STR = 1 << 0, SORT_REC = 1 << 1 };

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
sort_swap(u8 *a, u8 *b, Size item_size)
{
	for (Size i = 0; i < item_size; ++i) {
		u8 t = a[i];
		a[i] = b[i];
		b[i] = t;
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
			sort_swap(p, p + size, item_size);
			skip = sort_cmp(p, item_size, item_size + item_size, kind) <= 0;
			root = skip ? (item_size * 2) : item_size;
			size -= item_size;
			sort_swap(p + root, p + size, item_size);
		} else if (size > 0) {
			size -= item_size;
			sort_swap(p, p + size, item_size);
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
			sort_swap(p + pos, p + correct, item_size);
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

//// segment

enum {
	SEG_MAGIC_LEN = 8,
	SEG_HEADER_LEN = 64,
	SEG_FORMAT = 1,
	SEG_CODEC = 0,
};

static OsErr
segment_write(Os *os, Arena scratch, iptr fd, Parsed parsed, SegMeta meta)
{
	for (Size i = 1; i < parsed.nnames; ++i) {
		ASSERT(str_cmp(parsed.names[i - 1], parsed.names[i]) < 0);
	}
	Size names_bytes = 0;
	for (Size i = 0; i < parsed.nnames; ++i) {
		if (names_bytes > PTRDIFF_MAX - (parsed.names[i].len + 1)) {
			oom();
		}
		names_bytes += parsed.names[i].len + 1;
	}

	u32 *noff = NULL;
	if (parsed.nnames > 0) {
		noff = arena_array(&scratch, u32, parsed.nnames);
		u32 cur = 0;
		for (Size i = 0; i < parsed.nnames; ++i) {
			noff[i] = cur;
			Size n = parsed.names[i].len + 1;
			ASSERT(n <= (Size)MAXOF(u32) - (Size)cur);
			cur = (u32)((Size)cur + n);
		}
	}
	for (Size i = 0; i < parsed.nrecs; ++i) {
		ASSERT(parsed.recs[i].name < (u32)parsed.nnames);
		parsed.recs[i].name = noff[parsed.recs[i].name];
	}
	sort_rec(parsed.recs, parsed.nrecs);

	Out *out = out_create(&scratch, os, fd, 1 << 14);
	out_str(out, S("DXTRDEV1"));
	out_u32le(out, SEG_FORMAT);
	out_u32le(out, SEG_CODEC);
	out_u32le(out, CAST(u32, meta.path.len));
	out_u32le(out, CAST(u32, parsed.nnames));
	out_u32le(out, CAST(u32, parsed.nrecs));
	out_u32le(out, CAST(u32, names_bytes));
	out_i64le(out, meta.src_size);
	out_i64le(out, meta.mtime_ns);
	out_u64le(out, meta.src_hash);
	out_u64le(out, meta.path_hash);

	out_str(out, meta.path);
	for (Size i = 0; i < parsed.nnames; ++i) {
		out_str(out, parsed.names[i]);
		out_str(out, S("\0"));
	}
	for (Size i = 0; i < parsed.nnames; ++i) {
		out_u32le(out, noff[i]);
	}
	for (Size i = 0; i < parsed.nrecs; ++i) {
		out_u32le(out, parsed.recs[i].name);
		out_u32le(out, parsed.recs[i].line);
		out_u16le(out, parsed.recs[i].col);
		{
			u8 b[2];
			b[0] = parsed.recs[i].kind;
			b[1] = parsed.recs[i].attr;
			out_str(out, (Str){ b, 2 });
		}
	}
	out_flush(out);
	if (out->err) {
		return (OsErr){ .err = S("cannot write the segment") };
	}
	return (OsErr){ .ok = true };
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
	u32 path_len = load_u32le(p + 16);
	u32 name_count = load_u32le(p + 20);
	u32 rec_count = load_u32le(p + 24);
	u32 names_bytes = load_u32le(p + 28);
	i64 src_size = load_i64le(p + 32);
	i64 mtime_ns = load_i64le(p + 40);
	u64 src_hash = load_u64le(p + 48);
	u64 path_hash = load_u64le(p + 56);
	if (format != SEG_FORMAT || codec != SEG_CODEC) {
		return ret;
	}
	if ((Size)path_len > bytes.len - SEG_HEADER_LEN) {
		return ret;
	}
	Size need = SEG_HEADER_LEN + (Size)path_len + (Size)names_bytes;
	if (need < SEG_HEADER_LEN) {
		return ret;
	}
	Size name_count_s = (Size)name_count;
	Size rec_count_s = (Size)rec_count;
	Size max_names = (Size)(MAXOF(Size) / (Size)SIZEOF(u32));
	Size max_recs = (Size)(MAXOF(Size) / 12);
	if (name_count_s > max_names || rec_count_s > max_recs) {
		return ret;
	}
	Size off_bytes = name_count_s * (Size)SIZEOF(u32);
	Size rec_bytes = rec_count_s * 12;
	if (need > bytes.len - off_bytes) {
		return ret;
	}
	need += off_bytes;
	if (need > bytes.len - rec_bytes) {
		return ret;
	}

	ret.ok = true;
	ret.path = (Str){ bytes.s + SEG_HEADER_LEN, (Size)path_len };
	ret.format = format;
	ret.name_count = name_count;
	ret.rec_count = rec_count;
	ret.src_size = src_size;
	ret.mtime_ns = mtime_ns;
	ret.src_hash = src_hash;
	ret.path_hash = path_hash;
	(void)names_bytes;
	return ret;
}

static Str
segment_path(Arena *a, Str seg_dir, Str rel)
{
	u8 hex[16];
	Str name = hex_u64(hex, str_hash(rel));
	Str base = path_join(a, seg_dir, name);
	return str_cat(a, base, S(".seg"));
}
