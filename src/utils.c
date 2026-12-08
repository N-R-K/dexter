// path helpers: joins, parents and `..` resolution (included by dexter.c)

static bool
path_abs(Str p)
{
	return p.len > 0 && p.s != NULL && p.s[0] == '/';
}

static Str
path_join(Arena *a, Str dir, Str name)
{
	ASSERT_VALID_STR(dir);
	ASSERT_VALID_STR(name);
	Str base = str_dup(a, dir);
	if (!(dir.len > 0 && str_match(dir, S("/"), STR_TAIL))) {
		base = str_cat(a, base, S("/"));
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

static Str
path_canon(Arena *a, Str base, Str p)
{
	ASSERT_VALID_STR(p);
	if (!path_abs(p) && base.s == NULL) {
		return (Str){0};
	}
	StrVec parts = {0};
	if (!path_abs(p)) {
		ASSERT_VALID_STR(base);
		path_canon_push(&parts, a, base);
	}
	path_canon_push(&parts, a, p);

	Str out = S("/");
	for (Size i = 0; i < parts.len; ++i) {
		if (i == 0) {
			out = str_dup(a, S("/"));
			out = str_cat(a, out, parts.data[i]);
		} else {
			out = str_cat(a, out, S("/"));
			out = str_cat(a, out, parts.data[i]);
		}
	}
	return out;
}
