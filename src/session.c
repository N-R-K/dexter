// session stage: the long-lived stdin/stdout server (included by dexter.c)

// protocol lines are at most this many bytes including the newline;
// string fields ride percent-encoded (see core.c), so a tab inside a
// field can never split it and a newline can never end one early
enum { SESSION_LINE_MAX = 8192 };

// everything retained across requests lives in the perm arena: the
// protocol input buffer, the file table, and the watch backend's state.
// the work arena is rewound per request and holds everything else
typedef struct {
	Arena      perm;
	Str        root;
	Str        index;
	Str        seg_dir;
	iptr       watch;
	bool       watching;
	bool       warned; // the one stderr warning about watches already went out
	u8        *inbuf;
	Size       in_off; // unconsumed bytes are inbuf[in_off..in_len)
	Size       in_len;
	bool       in_eof;
	FileTable  tab;
} Session;

typedef struct {
	StrVec dirty;
	StrVec del;
	bool   overflow;
} ClassRes;

typedef struct { Size idx; OsStat old; } StatSave;

static void
session_warn_watch(Session *s, AppCtx *ctx, OsError e)
{
	s->watching = false;
	if (s->warned) {
		return;
	}
	s->warned = true;
	out_strv(ctx->err, S("dexter: session: directory watches unavailable ("), e.text,
		S("); falling back to stat refresh\n"));
	out_flush(ctx->err);
}

static void
table_grow(Session *s)
{
	Size ncap = s->tab.files.cap != 0 ? s->tab.files.cap * 2 : 16;
	Str *ndata = arena_array(&s->perm, Str, ncap);
	OsStat *nstats = arena_array_zero(&s->perm, OsStat, ncap);
	for (Size i = 0; i < s->tab.files.len; ++i) {
		ndata[i] = s->tab.files.data[i];
		nstats[i] = s->tab.stats[i];
	}
	s->tab.files.data = ndata;
	s->tab.files.cap = ncap;
	s->tab.stats = nstats;
}

static Size
table_find(Session *s, Str rel)
{
	return strs_bsearch(s->tab.files.data, s->tab.files.len, rel);
}

// `rel` must already be perm-owned and absent from the table
static void
table_insert(Session *s, Str rel)
{
	if (s->tab.files.len == s->tab.files.cap) {
		table_grow(s);
	}
	Size pos = strs_lower_bound(s->tab.files.data, s->tab.files.len, rel);
	for (Size i = s->tab.files.len; i > pos; --i) {
		s->tab.files.data[i] = s->tab.files.data[i - 1];
		s->tab.stats[i] = s->tab.stats[i - 1];
	}
	s->tab.files.data[pos] = rel;
	s->tab.stats[pos] = (OsStat){0};
	s->tab.files.len++;
}

static void
table_remove(Session *s, Size idx)
{
	for (Size i = idx; i + 1 < s->tab.files.len; ++i) {
		s->tab.files.data[i] = s->tab.files.data[i + 1];
		s->tab.stats[i] = s->tab.stats[i + 1];
	}
	s->tab.files.len--;
}

static void
strvec_sortuniq(StrVec *v)
{
	if (v->len <= 1) {
		return;
	}
	sort_str(v->data, v->len);
	Size u = 1;
	for (Size i = 1; i < v->len; ++i) {
		if (!str_eq(v->data[i], v->data[u - 1])) {
			v->data[u++] = v->data[i];
		}
	}
	v->len = u;
}

// the walk skips dotted entries at every level; events under them (which
// includes the index directory itself) are not source changes
static bool
has_dot_component(Str rel)
{
	Str rest = rel;
	for (;;) {
		StrPair pair = str_chop(rest, '/', 0x0);
		if (pair.head.len > 0 && pair.head.s[0] == '.') {
			return true;
		}
		if (!pair.found) {
			return false;
		}
		rest = pair.tail;
	}
}

// fold one batch of drained events into the dirty/delete sets. rename
// cookies are not paired: MOVED_FROM deletes the old path, MOVED_TO adds
// the new one, so a renamed directory rescans its subtree under its new
// paths (paths are segment keys)
static void
session_classify_events(Session *s, Os *os, AppCtx *ctx, WatchEvent *evs, Size n, Arena *req, ClassRes *res)
{
	for (Size i = 0; i < n; ++i) {
		WatchEvent *ev = &evs[i];
		if (ev->flags & WATCH_OVERFLOW) {
			res->overflow = true;
			continue;
		}
		Str abs = ev->path;
		bool is_root = str_eq(abs, s->root);
		Str rel = {0};
		if (!is_root) {
			if (!str_match(abs, s->root, STR_HEAD)
				|| abs.len <= s->root.len + 1
				|| abs.s[s->root.len] != '/') {
				continue; // outside the root (a watched dir moved away)
			}
			rel = str_shave(abs, s->root.len + 1, STR_HEAD);
		}
		if (is_root && (ev->flags & (WATCH_DELETED | WATCH_MOVED_FROM))) {
			UNUSED(os_watch_remove(os, s->watch, abs, *req));
			res->overflow = true; // fall back to stat refreshes, never stale answers
			session_warn_watch(s, ctx, err_fail(S("root directory removed")));
			continue;
		}
		if (ev->flags & WATCH_ISDIR) {
			if (ev->flags & (WATCH_DELETED | WATCH_MOVED_FROM)) {
				UNUSED(os_watch_remove(os, s->watch, abs, *req));
				if (!is_root) {
					// every retained file under the dead prefix is a deletion
					for (Size k = 0; k < s->tab.files.len; ++k) {
						Str f = s->tab.files.data[k];
						if (str_eq(f, rel)
							|| (str_match(f, rel, STR_HEAD) && f.len > rel.len
								&& f.s[rel.len] == '/')) {
							*vec_push(&res->del, req) = f;
						}
					}
				}
			} else if (ev->flags & (WATCH_CREATED | WATCH_MOVED_TO)) {
				if (is_root || has_dot_component(rel)) {
					continue;
				}
				OsError e = os_watch_add(os, s->watch, abs, &s->perm);
				if (!err_ok(e)) {
					session_warn_watch(s, ctx, e);
				}
				// scan the new subtree for source files the table lacks.
				// in a git repo the scan is a whole-repo listing diffed
				// against the table, so ignored files never sneak in
				StrVec found = {0};
				bool scanned;
				if (s->tab.git) {
					scanned = git_list(os, req, s->root, &found);
				} else {
					OsError we = walk_list(os, req, s->root, rel, &found);
					if (!err_ok(we)) {
						out_strv(ctx->err, S("dexter: session: cannot scan new directory: "),
							we.text, S("\n"));
						out_flush(ctx->err);
					}
					scanned = err_ok(we);
				}
				if (scanned) {
					for (Size k = 0; k < found.len; ++k) {
						if (table_find(s, found.data[k]) < 0) {
							*vec_push(&res->dirty, req) = found.data[k];
						}
					}
					// watch every dir on the way to a scanned source,
					// parents first: the watch above covers only the new
					// dir itself, so creates in subdirs would go unseen
					StrVec dirs = {0};
					for (Size k = 0; k < found.len; ++k) {
						Str dir = path_parent(found.data[k]);
						for (;;) {
							if (str_eq(dir, rel)) {
								*vec_push(&dirs, req) = dir;
								break;
							}
							if (!(str_match(dir, rel, STR_HEAD) && dir.len > rel.len
								&& dir.s[rel.len] == '/')) {
								break; // outside the new subtree (a whole-repo git listing)
							}
							*vec_push(&dirs, req) = dir;
							dir = path_parent(dir);
						}
					}
					strvec_sortuniq(&dirs);
					for (Size k = 0; k < dirs.len && s->watching; ++k) {
						Arena tmp = *req;
						Str dabs = path_join(&tmp, s->root, dirs.data[k]);
						OsError aerr = os_watch_add(os, s->watch, dabs, &s->perm);
						if (!err_ok(aerr)) {
							session_warn_watch(s, ctx, aerr);
						}
					}
				}
			}
			continue;
		}
		if (is_root || rel.len == 0) {
			continue;
		}
		if (!is_source(rel) || has_dot_component(rel)) {
			continue;
		}
		if (ev->flags & (WATCH_DELETED | WATCH_MOVED_FROM)) {
			*vec_push(&res->del, req) = rel;
		} else if (ev->flags & (WATCH_CHANGED | WATCH_CREATED | WATCH_MOVED_TO)) {
			*vec_push(&res->dirty, req) = rel;
		}
	}
}

static ClassRes
session_drain_classify(Session *s, Os *os, AppCtx *ctx, Arena *req)
{
	ClassRes res = {0};
	WatchEvent *evs = arena_array(req, WatchEvent, 64);
	for (;;) {
		OsWatchEvents ev = os_watch_drain(os, s->watch, evs, 64, req);
		if (!err_ok(ev.err)) {
			res.overflow = true; // a drain failure is a lost-events failure: refresh whole
			break;
		}
		session_classify_events(s, os, ctx, evs, ev.n, req, &res);
		if (ev.n < 64 || !s->watching) {
			break;
		}
	}
	return res;
}

// unlink rel's segment: 2 unlinked, 1 already missing (the entry may go
// either way), 0 failed and logged (the segment survives, entry stays)
static i32
session_unlink_seg(Session *s, Os *os, Out *err, Str rel, Arena scratch)
{
	Arena tmp = scratch;
	Str seg = segment_path(&tmp, s->seg_dir, rel);
	OsError rm = os_unlink(os, seg, tmp);
	if (err_ok(rm)) {
		return 2;
	}
	if (rm.code == OS_ERR_MISSING) {
		return 1;
	}
	out_strv(err, S("dexter: "), rel, S(": "), rm.text, S("\n"));
	return 0;
}

// re-index just the dirty files (and drop the deleted ones) under the
// caller's lock. new stats reach the retained table only for files the
// workers actually indexed, so a failed file keeps its old stat and is
// retried at the next event. returns true when anything was indexed or
// removed (the highlight file is then regenerated whole)
static bool
session_refresh_dirty(Session *s, Os *os, AppCtx *ctx, StrVec *dirty, StrVec *del, Arena *req)
{
	Out *err = ctx->err;
	bool changed = false;
	strvec_sortuniq(dirty);
	strvec_sortuniq(del);

	// deletions first: a path in both sets ends as a fresh add
	for (Size i = 0; i < del->len; ++i) {
		Str rel = del->data[i];
		i32 rm = session_unlink_seg(s, os, err, rel, *req);
		if (rm == 0) {
			continue; // the segment survives, so the table entry stays
		}
		if (rm == 2) {
			changed = true;
		}
		Size idx = table_find(s, rel);
		if (idx >= 0) {
			table_remove(s, idx);
		}
	}

	// pre-stat into a work temp array first, so no table index moves
	// while the queue is being built: 0 ok, 1 missing, 2 skip
	u8 *state = arena_array_zero(req, u8, dirty->len);
	OsStat *fresh = arena_array_zero(req, OsStat, dirty->len);
	for (Size i = 0; i < dirty->len; ++i) {
		Str rel = dirty->data[i];
		u8 lang = lang_of(rel);
		if (lang != LANG_NONE && s->tab.langs[lang] == NULL) {
			state[i] = 2; // no grammar: nothing to index until a full refresh loads it
			continue;
		}
		Arena tmp = *req;
		Str abs = path_join(&tmp, s->root, rel);
		OsStat stt = os_stat(os, abs, 0, tmp);
		if (!err_ok(stt.err)) {
			if (stt.err.code == OS_ERR_MISSING) {
				state[i] = 1;
			} else {
				out_strv(err, S("dexter: "), rel, S(": "), stt.err.text, S("\n"));
				state[i] = 2;
			}
			continue;
		}
		if (stt.kind != OS_FILE) {
			out_strv(err, S("dexter: "), rel, S(": not a regular file\n"));
			state[i] = 2;
			continue;
		}
		fresh[i] = stt;
	}

	// apply missing as deletes, insert newcomers, then queue by index
	StatSave *saves = arena_array(req, StatSave, dirty->len);
	Size *queue = arena_array(req, Size, dirty->len);
	Size nq = 0;
	for (Size i = 0; i < dirty->len; ++i) {
		Str rel = dirty->data[i];
		if (state[i] == 1) {
			i32 rm = session_unlink_seg(s, os, err, rel, *req);
			if (rm == 0) {
				continue; // the segment survives, so the table entry stays
			}
			if (rm == 2) {
				changed = true;
			}
			Size idx = table_find(s, rel);
			if (idx >= 0) {
				table_remove(s, idx);
			}
			continue;
		}
		if (state[i] != 0) {
			continue;
		}
		if (table_find(s, rel) < 0) {
			table_insert(s, str_dup(&s->perm, rel));
		}
		Size idx = table_find(s, rel);
		ASSERT(idx >= 0);
		saves[nq] = (StatSave){ .idx = idx, .old = s->tab.stats[idx] };
		s->tab.stats[idx] = fresh[i];
		queue[nq++] = idx;
	}
	FileOutcome *outcomes = arena_array_zero(req, FileOutcome, s->tab.files.len);
	// OUT_PENDING is 0, so the zeroed array already reads as queued: only
	// the dirty files below may pend, or every dirty refresh re-indexes
	// the whole table (force=true skips the sync_current gate)
	for (Size i = 0; i < s->tab.files.len; ++i) {
		outcomes[i].code = OUT_SILENT;
	}
	for (Size q = 0; q < nq; ++q) {
		outcomes[queue[q]].code = OUT_PENDING;
		outcomes[queue[q]].keep = true;
	}
	SyncJob job = { .os = os, .files = &s->tab.files, .stats = s->tab.stats,
		.outcomes = outcomes, .root = s->root, .seg_dir = s->seg_dir,
		.langs = s->tab.langs, .force = true };
	sync_run_queue(os, ctx, &job, *req, nq < 8);

	// replay in name order (the dirty list was sorted, so queue indices
	// ascend): restore the old stat of anything not indexed, and collect
	// removals for after the loop so no queued index moves under us
	Size *remove_at = arena_array(req, Size, nq);
	Size nrem = 0;
	for (Size q = 0; q < nq; ++q) {
		Size idx = queue[q];
		FileOutcome *oc = &outcomes[idx];
		switch (oc->code) {
		case OUT_INDEXED:
			changed = true;
			break;
		case OUT_REMOVED:
		case OUT_SILENT:
			if (!oc->keep) {
				remove_at[nrem++] = idx;
			}
			break;
		case OUT_ERROR:
			s->tab.stats[idx] = saves[q].old;
			out_strv(err, S("dexter: "), s->tab.files.data[idx], S(": "), oc->err.text, S("\n"));
			break;
		default:
			s->tab.stats[idx] = saves[q].old;
			break;
		}
	}
	for (Size r = nrem; r > 0; --r) {
		table_remove(s, remove_at[r - 1]);
		changed = true;
	}
	out_flush(err);
	if (changed) {
		Arena tmp = *req;
		Str hl_path = path_join(&tmp, s->index, S("highlight.vim"));
		OsError he = sync_highlight(os, hl_path, s->seg_dir, tmp);
		if (!err_ok(he)) {
			out_strv(err, S("dexter: cannot write highlight: "), he.text, S("\n"));
			out_flush(err);
		}
	}
	return changed;
}

static void
session_locked_dirty(Session *s, Os *os, AppCtx *ctx, StrVec *dirty, StrVec *del, Arena *req)
{
	Out *err = ctx->err;
	OsError ensure = sync_ensure(os, s->index, *req);
	if (!err_ok(ensure)) {
		out_strv(err, S("dexter: cannot prepare index: "), ensure.text, S("\n"));
		out_flush(err);
		return;
	}
	Arena lc = *req;
	Str lock_path = path_join(&lc, s->index, S("lock"));
	OsLock lock = os_lock(os, lock_path, lc);
	if (!err_ok(lock.err)) {
		out_strv(err, S("dexter: cannot lock index: "), lock.err.text, S("\n"));
		out_flush(err);
		return;
	}
	UNUSED(session_refresh_dirty(s, os, ctx, dirty, del, req));
	Out log = { .fd = -2 }; // silent: fd 1 is the protocol stream
	UNUSED(sync_finish(os, lock.fd, 0, &log, err));
}

static int
session_full_refresh(Session *s, Os *os, AppCtx *ctx, Arena scratch)
{
	Out log = { .fd = -2 }; // refresh logging must never reach the protocol stream
	return sync_update(os, ctx, s->root, s->index, &log, ctx->err, &s->perm, &s->tab, scratch);
}

// drain pending watch events and refresh what they prove changed.
// returns nonzero only when a full refresh failed
static int
session_apply(Session *s, Os *os, AppCtx *ctx, Arena *req, bool force_full)
{
	ctx->err->err = false; // a failed stderr write must not poison later requests
	int rc = 0;
	if (force_full || !s->watching) {
		if (s->watching) {
			// classification still matters: it registers watches for new
			// directories (and drops dead ones) before the full refresh
			ClassRes cr = session_drain_classify(s, os, ctx, req);
			UNUSED(cr);
		}
		rc = session_full_refresh(s, os, ctx, *req);
	} else {
		ClassRes cr = session_drain_classify(s, os, ctx, req);
		if (cr.overflow) {
			rc = session_full_refresh(s, os, ctx, *req);
		} else if (cr.dirty.len > 0 || cr.del.len > 0) {
			session_locked_dirty(s, os, ctx, &cr.dirty, &cr.del, req);
		}
	}
	ctx->perm = s->perm; // keep the context's view of the retained front current
	return rc;
}

typedef struct {
	Str  line;
	bool eof;
	bool overlong;
} LineRes;

// one request line (without its newline) from the perm input buffer;
// bytes past the newline stay buffered for the next call. an overlong
// line is drained to its newline and reported, never truncated into a
// plausible request
static LineRes
session_read_line(Session *s, Os *os)
{
	LineRes ret = {0};
	for (;;) {
		Str have = { s->inbuf + s->in_off, s->in_len - s->in_off };
		Size nl = str_index(have, '\n', 0x0);
		if (nl >= 0) {
			// consume by advancing the offset only: the returned slice
			// aliases inbuf and must stay valid until the next refill
			ret.line = str_grab(have, nl, STR_HEAD);
			if (ret.line.len > 0 && ret.line.s[ret.line.len - 1] == '\r') {
				ret.line.len--;
			}
			s->in_off += nl + 1;
			return ret;
		}
		if (s->in_eof) {
			if (have.len == 0) {
				ret.eof = true;
				return ret;
			}
			ret.line = have; // a final line the client never terminated
			if (ret.line.len > 0 && ret.line.s[ret.line.len - 1] == '\r') {
				ret.line.len--;
			}
			s->in_off = s->in_len;
			return ret;
		}
		if (have.len >= SESSION_LINE_MAX) {
			ret.overlong = true;
			s->in_off = 0;
			s->in_len = 0;
			for (;;) {
				OsRead r = os_read(os, 0, s->inbuf, SESSION_LINE_MAX);
				if (!err_ok(r.err) || r.s.len == 0) {
					s->in_eof = true;
					return ret;
				}
				Size at = str_index(r.s, '\n', 0x0);
				if (at >= 0) {
					Size rest = r.s.len - (at + 1);
					for (Size i = 0; i < rest; ++i) {
						s->inbuf[i] = r.s.s[at + 1 + i];
					}
					s->in_len = rest;
					return ret;
				}
			}
		}
		// compact before refilling: the previous line's slice is dead
		// by now (the caller consumed it), so moving bytes is safe here
		if (s->in_off > 0) {
			Size rest = s->in_len - s->in_off;
			for (Size i = 0; i < rest; ++i) {
				s->inbuf[i] = s->inbuf[s->in_off + i];
			}
			s->in_len = rest;
			s->in_off = 0;
		}
		OsRead r = os_read(os, 0, s->inbuf + s->in_len, SESSION_LINE_MAX - s->in_len);
		if (!err_ok(r.err)) {
			// stdin is blocking by contract; a WOULDBLOCK here means the
			// client handed us a nonblocking fd, which cannot be served
			ret.eof = true;
			return ret;
		}
		if (r.s.len == 0) {
			s->in_eof = true;
			continue;
		}
		s->in_len += r.s.len;
	}
}

static Size
session_fields(Str line, Str *fields, Size maxf)
{
	Size n = 0;
	Str rest = line;
	for (;;) {
		StrPair pair = str_chop(rest, '\t', 0x0);
		if (n < maxf) {
			fields[n] = pair.head;
		}
		++n;
		if (!pair.found) {
			break;
		}
		rest = pair.tail;
	}
	return n;
}

// a whole error reply: no hits, one static clause, the error terminator.
// `msg` must be static ASCII without tabs or newlines (the framing)
static void
session_reply_error(Out *out, Str msg)
{
	out_strv(out, S("!\t"), msg, S("\n.\terror\n"));
}

static int
cmd_session(Os *os, AppCtx *ctx, Cli cli)
{
	Out *out = ctx->out;
	Out *err = ctx->err;
	Arena a = ctx->work;

	PathRes root = sync_init_root(os, &a, ctx, cli.root);
	if (root.path.s == NULL) {
		out_strv(err, S("dexter: cannot start session: "), root.err.text, S("\n"));
		out_flush(err);
		return 1;
	}
	Str index = path_join(&a, root.path, S(".dexter"));
	OsStat marker = os_stat(os, index, 0, a);
	if (!err_ok(marker.err) || marker.kind != OS_DIR) {
		out_strv(err, S("dexter: no index at "), index, S(" (run dexter init)\n"));
		out_flush(err);
		return 1;
	}
	if (!sync_layout_current(os, index, a)) {
		out_strv(err, S("dexter: index at "), index, S(" is incomplete (run dexter init)\n"));
		out_flush(err);
		return 1;
	}

	// carve the retained arena out of the work arena's current front:
	// the already-allocated prefix (argv copies, cwd, the outs, the
	// resolved root above) stays below it and remains valid. perm holds
	// everything that outlives a request; work is rewound per request.
	// the ranges are disjoint, so a perm allocation can never alias
	// work scratch (the stomping case for two same-front streams)
	Size remaining = a.end - a.beg;
	Size permcap = remaining >= (Size)(512 << 20) ? (Size)(128 << 20) : remaining / 4;
	Arena perm = arena_create(a.beg, permcap);
	ctx->perm = perm;
	ctx->work = arena_create(perm.end, a.end - perm.end);

	// s->perm is the one perm stream from here on: the local `perm`
	// value must never allocate again, or two fronts over one range
	// would overwrite each other's allocations
	Session *s = arena_item(&perm, Session);
	*s = (Session){0};
	s->perm = perm;
	s->root = str_dup(&s->perm, root.path);
	s->index = str_dup(&s->perm, index);
	s->seg_dir = path_join(&s->perm, s->index, S("seg"));
	s->inbuf = arena_array(&s->perm, u8, SESSION_LINE_MAX);
	Arena work0 = ctx->work;

	// register a watch on the root and every directory holding sources,
	// plus each ancestor of one up to the root (an unwatched intermediate
	// dir would swallow creates inside it), parents first (sorted order
	// puts a directory before everything inside it), before the initial
	// refresh so changes during it are queued by the kernel and drained
	// right after
	DiscoverRes disc = sync_discover(os, &work0, s->root);
	if (!err_ok(disc.err)) {
		out_strv(err, S("dexter: cannot list sources: "), disc.err.text, S("\n"));
		out_flush(err);
		return 1;
	}
	StrVec dirs = {0};
	*vec_push(&dirs, &work0) = (Str){0}; // the root itself
	for (Size i = 0; i < disc.files.len; ++i) {
		Str dir = path_parent(disc.files.data[i]);
		for (;;) {
			if (str_eq(dir, S("."))) {
				dir = (Str){0}; // the root entry, already pushed above
			}
			*vec_push(&dirs, &work0) = dir;
			if (dir.len == 0 || str_eq(dir, S("/"))) {
				break;
			}
			dir = path_parent(dir);
		}
	}
	strvec_sortuniq(&dirs);
	OsWatcher w = os_watch_open(os, &s->perm);
	if (!err_ok(w.err)) {
		session_warn_watch(s, ctx, w.err);
	} else {
		s->watch = w.watch;
		s->watching = true;
		for (Size i = 0; i < dirs.len && s->watching; ++i) {
			Arena tmp = work0;
			Str abs = s->root;
			if (dirs.data[i].len > 0 && !str_eq(dirs.data[i], S("."))) {
				abs = path_join(&tmp, s->root, dirs.data[i]);
			}
			OsError e = os_watch_add(os, s->watch, abs, &s->perm);
			if (!err_ok(e)) {
				session_warn_watch(s, ctx, e);
			}
		}
	}

	if (session_full_refresh(s, os, ctx, work0) != 0) {
		out_flush(err);
		return 1;
	}
	{
		Arena req = work0;
		UNUSED(session_apply(s, os, ctx, &req, false));
	}

	for (;;) {
		Arena req = work0; // rewound per request: its front is the snapshot
		LineRes lr = session_read_line(s, os);
		if (lr.eof) {
			break;
		}
		if (lr.overlong) {
			session_reply_error(out, S("request line too long"));
			out_flush(out);
			if (out->err) {
				return 1;
			}
			continue;
		}
		Str fields[5];
		Size nf = session_fields(lr.line, fields, ARRLEN(fields));
		Str verb = fields[0];
		if (str_eq(verb, S("quit"))) {
			if (nf != 1) {
				session_reply_error(out, S("bad request"));
				out_flush(out);
				if (out->err) {
					return 1;
				}
				continue;
			}
			break;
		}
		bool is_refresh = str_eq(verb, S("refresh"));
		u8 mask = 0;
		bool is_query = true;
		if (str_eq(verb, S("def"))) {
			mask = Q_DEF;
		} else if (str_eq(verb, S("refs"))) {
			mask = Q_ALL;
		} else if (str_eq(verb, S("callers"))) {
			mask = Q_CALL;
		} else {
			is_query = false;
		}
		if (!is_refresh && !is_query) {
			session_reply_error(out, S("unknown request"));
			out_flush(out);
			if (out->err) {
				return 1;
			}
			continue;
		}
		if (is_refresh && nf != 1) {
			session_reply_error(out, S("bad request"));
			out_flush(out);
			if (out->err) {
				return 1;
			}
			continue;
		}
		Cli qcli = {0};
		if (is_query) {
			PctRes name = {0};
			bool bad = nf < 2 || nf > 4;
			if (!bad) {
				name = str_pct_decode(&req, fields[1]);
				bad = !name.ok || name.text.len == 0;
			}
			PctRes path = {0};
			if (!bad && nf >= 3 && fields[2].len > 0) {
				path = str_pct_decode(&req, fields[2]);
				bad = !path.ok;
				qcli.path = path.text;
			}
			if (!bad && nf >= 4 && fields[3].len > 0) {
				AtHit at = at_parse(fields[3]);
				bad = !at.ok;
				qcli.at_line = at.line;
				qcli.at_col = at.col;
				qcli.has_at = true;
			}
			if (bad) {
				session_reply_error(out, S("bad request"));
				out_flush(out);
				if (out->err) {
					return 1;
				}
				continue;
			}
			qcli.name = name.text;
		}

		int refresh = session_apply(s, os, ctx, &req, is_refresh);
		if (is_refresh) {
			if (refresh != 0) {
				session_reply_error(out, S("refresh failed"));
			} else {
				out_str(out, S(".\tok\n"));
			}
		} else if (refresh != 0) {
			session_reply_error(out, S("refresh failed"));
		} else {
			int status = lookup_prepared(os, ctx, s->root, s->index, qcli, mask, LOOKUP_TSV, req);
			if (status == 0) {
				out_str(out, S(".\tok\n"));
			} else if (status == 2) {
				out_str(out, S(".\terror\n"));
			} else {
				session_reply_error(out, S("index unavailable"));
			}
		}
		out_flush(out);
		if (out->err) {
			return 1; // the client is gone; the sticky err says so once
		}
	}

	out_flush(out);
	if (s->watching) {
		UNUSED(os_watch_close(os, s->watch));
	}
	return out->err ? 1 : 0;
}
