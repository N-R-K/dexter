// heap sort over Str/Rec/SegOrder/NameEnt, flat or bagged, and searches over
// sorted StrVecs (included by dexter.c)

enum {
	SORT_STR = 1 << 0, SORT_REC = 1 << 1, SORT_SEGORDER = 1 << 2,
	SORT_NAMEENT = 1 << 3,
};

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

// `a` and `b` are byte positions; a bag kind resolves them through its
// chunks, a flat kind offsets straight from `base`
static void
sort_swap(u8 *base, Size a, Size b, int kind)
{
	switch (kind) {
	case SORT_STR: {
		Str *x = (Str *)(base + a);
		Str *y = (Str *)(base + b);
		Str t = *x;
		*x = *y;
		*y = t;
	} break;
	case SORT_NAMEENT: {
		NameEnt *x = bag_at((NameBag *)base, a / SIZEOF(NameEnt));
		NameEnt *y = bag_at((NameBag *)base, b / SIZEOF(NameEnt));
		NameEnt t = *x;
		*x = *y;
		*y = t;
	} break;
	case SORT_REC: {
		Rec *x = bag_at((RecBag *)base, a / SIZEOF(Rec));
		Rec *y = bag_at((RecBag *)base, b / SIZEOF(Rec));
		Rec t = *x;
		*x = *y;
		*y = t;
	} break;
	case SORT_SEGORDER: {
		SegOrder *x = (SegOrder *)(base + a);
		SegOrder *y = (SegOrder *)(base + b);
		SegOrder t = *x;
		*x = *y;
		*y = t;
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
	case SORT_NAMEENT: {
		NameEnt x = *bag_at((NameBag *)base, a / SIZEOF(NameEnt));
		NameEnt y = *bag_at((NameBag *)base, b / SIZEOF(NameEnt));
		return str_cmp((Str){ x.s, x.len }, (Str){ y.s, y.len });
	}
	case SORT_REC:
		return rec_cmp(*bag_at((RecBag *)base, a / SIZEOF(Rec)),
			*bag_at((RecBag *)base, b / SIZEOF(Rec)));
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

// bottom-up heapsort, linux kernel inspired
static void
sort(void *v, Size n, int kind)
{
	Size item_size = 0;
	switch (kind) {
	case SORT_STR:      item_size = SIZEOF(Str); break;
	case SORT_NAMEENT:  item_size = SIZEOF(NameEnt); break;
	case SORT_REC:      item_size = SIZEOF(Rec); break;
	case SORT_SEGORDER: item_size = SIZEOF(SegOrder); break;
	default: ASSERT(0);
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
			sort_swap(p, 0, size, kind);
			skip = sort_cmp(p, item_size, item_size + item_size, kind) <= 0;
			root = skip ? (item_size * 2) : item_size;
			size -= item_size;
			sort_swap(p, root, size, kind);
		} else if (size > 0) {
			size -= item_size;
			sort_swap(p, 0, size, kind);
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
			sort_swap(p, pos, correct, kind);
		}
	}
}

static void
sort_str(Str *v, Size n)
{
	sort(v, n, SORT_STR);
}

static void
sort_nameent(NameBag *v)
{
	sort(v, v->len, SORT_NAMEENT);
}

static void
sort_rec(RecBag *v)
{
	sort(v, v->len, SORT_REC);
}

static void
sort_segorder(SegOrder *v, Size n)
{
	sort(v, n, SORT_SEGORDER);
}

// the insertion point of `key` in sorted `v`: the first index whose entry
// is not less than the key
static Size
strs_lower_bound(Str *v, Size n, Str key)
{
	Size lo = 0;
	Size hi = n;
	while (lo < hi) {
		Size mid = lo + (hi - lo) / 2;
		if (str_cmp(v[mid], key) < 0) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return lo;
}

// binary search: the index of `key` in `v`, or -1
static Size
strs_bsearch(Str *v, Size n, Str key)
{
	Size lo = strs_lower_bound(v, n, key);
	return lo < n && str_eq(v[lo], key) ? lo : -1;
}

// sorts v[0..n), compacts duplicates; returns the new count
static Size
strs_sortuniq(Str *v, Size n)
{
	sort_str(v, n);
	Size u = 0;
	for (Size i = 0; i < n; ++i) {
		if (u > 0 && str_eq(v[i], v[u - 1])) {
			continue;
		}
		v[u++] = v[i];
	}
	return u;
}
