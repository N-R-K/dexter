// path helpers: joins, parents and `..` resolution (included by dexter.c)

static bool
path_abs(Str p)
{
	return str_match(p, S("/"), STR_HEAD);
}

static Str
path_join(Arena *a, Str dir, Str name)
{
	ASSERT_VALID_STR(dir);
	ASSERT_VALID_STR(name);
	Str base = dir;
	if (!str_match(dir, S("/"), STR_TAIL)) {
		base = str_cat(a, dir, S("/"));
	}
	return str_cat(a, base, name);
}

static Str
path_parent(Str p)
{
	ASSERT_VALID_STR(p);
	StrPair pair = str_chop(p, '/', STR_REVERSE);
	if (!pair.found) {
		return S(".");
	}
	if (pair.head.len == 0) {
		return S("/");
	}
	return pair.head;
}

static void
path_canon_push(StrVec *parts, Arena *a, Str path)
{
	Str rest = path;
	for (;;) {
		StrPair pair = str_chop(rest, '/', 0x0);
		Str part = pair.head;
		if (part.len == 0 || str_eq(part, S("."))) {
			/* skip */
		} else if (str_eq(part, S(".."))) {
			if (parts->len > 0) {
				parts->len--;
			}
		} else {
			*vec_push(parts, a) = part;
		}
		if (!pair.found) {
			break;
		}
		rest = pair.tail;
	}
}

// joins `path` onto `out`, which ends at the arena front: each part is appended
// in place and a `..` gives the last one back
static Str
path_canon_join(Arena *a, Str out, Str path)
{
	Str rest = path;
	for (;;) {
		StrPair pair = str_chop(rest, '/', 0x0);
		Str part = pair.head;
		if (part.len == 0 || str_eq(part, S("."))) {
			/* skip */
		} else if (str_eq(part, S(".."))) {
			if (out.len > 1) {
				Size cut = str_index(out, '/', STR_REVERSE);
				out.len = (cut > 0) ? cut : 1; // "/x" pops to the root
				arena_rewind(a, out.s + out.len);
			}
		} else {
			if (out.len > 1) {
				out = str_cat(a, out, S("/"));
			}
			out = str_cat(a, out, part);
		}
		if (!pair.found) {
			break;
		}
		rest = pair.tail;
	}
	return out;
}

static Str
path_canon(Arena *a, Str base, Str p)
{
	ASSERT_VALID_STR(p);
	if (!path_abs(p) && base.s == NULL) {
		return (Str){0};
	}
	Str out = S("/");
	if (!path_abs(p)) {
		ASSERT_VALID_STR(base);
		out = path_canon_join(a, out, base);
	}
	return path_canon_join(a, out, p);
}
