// path helpers: joins, parents and `..` resolution (included by dexter.c)

static bool
path_abs(Str p)
{
	return str_match(p, S("/"), STR_HEAD);
}

// s is strictly under pre: prefix match ending at a '/' boundary
static bool
path_is_under(Str s, Str pre)
{
	return str_match(s, pre, STR_HEAD) && s.len > pre.len && s.s[pre.len] == '/';
}

// the slice of `abs` below `root` (a canonical absolute path), absent
// (`s == NULL`) when `abs` is not strictly under `root` with a
// non-empty remainder: root "/" is its own boundary, so only a longer
// root consumes the slash after it; `abs == root`, `abs == root + "/"`
// or a doubled separator after the root names nothing below it
static Str
path_rel_under(Str root, Str abs)
{
	ASSERT_VALID_STR(root);
	ASSERT_VALID_STR(abs);
	if (!str_match(abs, root, STR_HEAD)) {
		return (Str){0};
	}
	Size skip = root.len + (root.len > 1);
	if (abs.len <= skip) {
		return (Str){0};
	}
	Str after = str_shave(abs, root.len, STR_HEAD);
	if (root.len > 1 && !str_match(after, S("/"), STR_HEAD)) {
		return (Str){0};
	}
	Str rel = str_shave(abs, skip, STR_HEAD);
	if (str_match(rel, S("/"), STR_HEAD)) {
		return (Str){0};
	}
	return rel;
}

// the walk skips dotted entries at every level
static bool
path_has_dot_component(Str rel)
{
	ASSERT_VALID_STR(rel);
	Str rest = rel;
	for (;;) {
		StrPair pair = str_chop(rest, '/', 0x0);
		if (str_match(pair.head, S("."), STR_HEAD)) {
			return true;
		}
		if (!pair.found) {
			return false;
		}
		rest = pair.tail;
	}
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

// defs in the same tree as the cursor file come first, so a same-named test
// double cannot shadow the real implementation for Ctrl+]
static Size
path_common_score(Str src_rel, Str buf_rel)
{
	Size score = 0;
	Str src = src_rel;
	Str buf = buf_rel;
	while (src.len > 0 && buf.len > 0) {
		StrPair sp = str_chop(src, '/', 0x0);
		StrPair bp = str_chop(buf, '/', 0x0);
		if (!str_eq(sp.head, bp.head)) {
			break;
		}
		++score;
		src = sp.tail;
		buf = bp.tail;
	}
	return score;
}
