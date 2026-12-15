// session stage: the long-lived stdin/stdout server (included by dexter.c)

// protocol lines are at most this many bytes including the newline;
// string fields ride percent-encoded (see core.c), so a tab inside a
// field can never split it and a newline can never end one early
enum { SESSION_LINE_MAX = 8192, SESSION_PROTOCOL_VERSION = 1 };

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
	SegsStore  segs;
} Session;

typedef struct {
	StrVec dirty;
	StrVec del;
	bool   overflow;
} ClassRes;

typedef struct {
	Str  rel;
	bool is_root;
	bool ok; // false when the path is outside the root
} SessionRel;

static void       session_watch_dirs(Session *s, Os *os, AppCtx *ctx, StrVec *dirs, Arena scratch);
static void       session_watch_files(Session *s, Os *os, AppCtx *ctx, StrVec *files, Str lo, bool seed, Arena scratch);
static SessionRel session_rel(Str root, Str abs);
static void       session_classify_new_dir(Session *s, Os *os, AppCtx *ctx, Str rel, Arena *req, ClassRes *res);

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

// collect every ancestor dir of each file, down to `lo` inclusive: with
// lo empty the climb runs to the root ("." normalized to the empty root
// entry); with a subtree lo, dirs outside it push nothing. callers
// sortuniq, so push order and multiplicity do not matter, only the set
static void
session_collect_dirs(StrVec *dirs, Arena *a, StrVec *files, Str lo)
{
	for (Size k = 0; k < files->len; ++k) {
		Str dir = path_parent(files->data[k]);
		for (;;) {
			if (lo.len == 0 && str_eq(dir, S("."))) {
				dir = (Str){0}; // root
			}
			if (str_eq(dir, lo)) {
				*vec_push(dirs, a) = dir;
				break;
			}
			if (lo.len == 0) {
				*vec_push(dirs, a) = dir;
				if (dir.len == 0 || str_eq(dir, S("/"))) {
					break;
				}
			} else if (!path_is_under(dir, lo)) {
				break; // outside the new subtree: push nothing
			} else {
				*vec_push(dirs, a) = dir;
			}
			dir = path_parent(dir);
		}
	}
}

// watch every collected dir (the empty entry and "." name the root
// itself); `scratch` is the caller's, copied fresh per iteration
static void
session_watch_dirs(Session *s, Os *os, AppCtx *ctx, StrVec *dirs, Arena scratch)
{
	for (Size k = 0; k < dirs->len && s->watching; ++k) {
		Arena tmp = scratch;
		Str abs = dirs->data[k].len == 0 || str_eq(dirs->data[k], S("."))
			? s->root : path_join(&tmp, s->root, dirs->data[k]);
		OsError err = os_watch_add(os, s->watch, abs, &s->perm);
		if (!err_ok(err)) {
			session_warn_watch(s, ctx, err);
		}
	}
}

static void
session_watch_files(Session *s, Os *os, AppCtx *ctx, StrVec *files, Str lo, bool seed, Arena scratch)
{
	StrVec dirs = {0};
	if (seed) {
		*vec_push(&dirs, &scratch) = lo;
	}
	session_collect_dirs(&dirs, &scratch, files, lo);
	dirs.len = strs_sortuniq(dirs.data, dirs.len);
	session_watch_dirs(s, os, ctx, &dirs, scratch);
}

static SessionRel
session_rel(Str root, Str abs)
{
	SessionRel r = {0};
	r.is_root = str_eq(abs, root);
	if (r.is_root) {
		r.ok = true;
		return r;
	}
	Str rel = path_rel_under(root, abs);
	r.rel = rel;
	r.ok = rel.s != NULL;
	return r;
}

// `req` is the caller's arena (dirty strings point into it); git
// scan is whole-repo diffed vs table, so ignored files stay out
static void
session_classify_new_dir(Session *s, Os *os, AppCtx *ctx, Str rel, Arena *req, ClassRes *res)
{
	StrVec found = {0};
	// watch before scanning, so creates during the scan queue; the
	// empty `found` watches only `rel` itself
	session_watch_files(s, os, ctx, &found, rel, true, *req);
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
	if (!scanned) {
		return;
	}
	for (Size k = 0; k < found.len; ++k) {
		if (filetab_find(&s->tab, found.data[k]) < 0) {
			*vec_push(&res->dirty, req) = found.data[k];
		}
	}
	// watch every dir on the way to a scanned source, parents first: the
	// pre-scan watch above covers only the new dir itself, so creates in
	// subdirs would go unseen
	session_watch_files(s, os, ctx, &found, rel, false, *req);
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
		SessionRel rr = session_rel(s->root, ev->path);
		if (!rr.ok) {
			continue; // outside the root (a watched dir moved away)
		}
		Str rel = rr.rel;
		bool is_root = rr.is_root;
		if (is_root && (ev->flags & (WATCH_DELETED | WATCH_MOVED_FROM))) {
			UNUSED(os_watch_remove(os, s->watch, ev->path, *req));
			res->overflow = true; // fall back to stat refreshes, never stale answers
			session_warn_watch(s, ctx, err_fail(S("root directory removed")));
			continue;
		}
		if (ev->flags & WATCH_ISDIR) {
			if (ev->flags & (WATCH_DELETED | WATCH_MOVED_FROM)) {
				UNUSED(os_watch_remove(os, s->watch, ev->path, *req));
				if (!is_root) {
					// every retained file under the dead prefix is a deletion
					for (Size k = 0; k < s->tab.files.len; ++k) {
						Str f = s->tab.files.data[k];
						if (str_eq(f, rel) || path_is_under(f, rel)) {
							*vec_push(&res->del, req) = f;
						}
					}
				}
			} else if (ev->flags & (WATCH_CREATED | WATCH_MOVED_TO)) {
				if (!is_root && (s->tab.git || !path_has_dot_component(rel))) {
					session_classify_new_dir(s, os, ctx, rel, req, res);
				}
			}
			continue;
		}
		if (is_root || rel.len == 0) {
			continue;
		}
		if (!is_source(rel) || (!s->tab.git && path_has_dot_component(rel))) {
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
		session_classify_events(s, os, ctx, evs, ev.len, req, &res);
		if (ev.len < 64 || !s->watching) {
			break;
		}
	}
	return res;
}

static bool
session_locked_dirty(Session *s, Os *os, AppCtx *ctx, StrVec *dirty, StrVec *del, Arena *req)
{
	// evict only the changed files' fronts; the names alias `req`, compared now
	for (Size i = 0; i < dirty->len; ++i) {
		segs_invalidate(&s->segs, segment_name(req, dirty->data[i]));
	}
	for (Size i = 0; i < del->len; ++i) {
		segs_invalidate(&s->segs, segment_name(req, del->data[i]));
	}
	Out *err = ctx->err;
	Arena lc = *req;
	OsLock lock = sync_lock_index(os, s->index, err, lc);
	if (!err_ok(lock.err)) {
		out_flush(err);
		return false;
	}
	UNUSED(sync_refresh_dirty(os, ctx, s->root, s->index, s->seg_dir, &s->tab, &s->perm, dirty, del, req, true));
	Out log = out_silent();
	return sync_finish(os, lock.fd, 0, &log, err) == 0;
}

static int
session_full_refresh(Session *s, Os *os, AppCtx *ctx, DiscoverIn pre, Arena scratch)
{
	segs_clear(&s->segs);
	Out log = out_silent();
	return sync_update_disc(os, ctx, s->root, s->index, &log, ctx->err, &s->perm, &s->tab, pre, scratch);
}

// drain pending watch events and refresh what they prove changed.
// returns nonzero when a full refresh failed, or the dirty path failed
// to prepare/lock the index (per-file worker errors stay stderr-only)
static int
session_apply(Session *s, Os *os, AppCtx *ctx, Arena *req, bool force_full)
{
	ctx->err->err = false; // a failed stderr write must not poison later requests
	int rc = 0;
	bool was_watching = s->watching;
	ClassRes cr = {0};
	if (was_watching) {
		// classification's watches survive: force-full below
		// discards its dirty/del sets
		cr = session_drain_classify(s, os, ctx, req);
	}
	if (force_full || !was_watching || cr.overflow) {
		rc = session_full_refresh(s, os, ctx, (DiscoverIn){0}, *req);
	} else if (cr.dirty.len > 0 || cr.del.len > 0) {
		if (!session_locked_dirty(s, os, ctx, &cr.dirty, &cr.del, req)) {
			rc = 1;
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
			if (str_match(ret.line, S("\r"), STR_TAIL)) {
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
			if (str_match(ret.line, S("\r"), STR_TAIL)) {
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

// true when the flush failed (out->err): the caller returns 1
static bool
session_reply_flush(Out *out, Str msg)
{
	session_reply_error(out, msg);
	out_flush(out);
	return out->err;
}

static int
cmd_session(Os *os, AppCtx *ctx, Cli cli)
{
	Out *out = ctx->out;
	Out *err = ctx->err;
	Arena a = ctx->work;

	Str root_path;
	Str index;
	if (cli.path.s != NULL) {
		IndexRes found = sync_find(os, &a, ctx, cli.path);
		if (found.root.s == NULL) {
			out_strv(err, S("dexter: cannot start session: "), found.err.text, S("\n"));
			out_flush(err);
			return 1;
		}
		root_path = found.root;
		index = found.index;
	} else {
		PathRes root = sync_init_root(os, &a, ctx, cli.root);
		if (root.path.s == NULL) {
			out_strv(err, S("dexter: cannot start session: "), root.err.text, S("\n"));
			out_flush(err);
			return 1;
		}
		root_path = root.path;
		index = path_join(&a, root_path, S(".dexter"));
	}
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
	Size permcap = remaining >= (512 << 20) ? (128 << 20) : remaining / 4;
	Arena perm = arena_create(a.beg, permcap);
	ctx->perm = perm;
	Size poolcap = remaining >= (512 << 20) ? (64 << 20) : remaining / 8;
	Arena pool = arena_create(perm.end, poolcap);
	ctx->work = arena_create(pool.end, a.end - pool.end);

	// s->perm is the one perm stream from here on: the local `perm`
	// value must never allocate again, or two fronts over one range
	// would overwrite each other's allocations
	Session *s = arena_item(&perm, Session);
	*s = (Session){0};
	s->perm = perm;
	s->segs.pool = pool;
	s->segs.rewind = pool;
	s->root = str_dup(&s->perm, root_path);
	s->index = str_dup(&s->perm, index);
	s->seg_dir = path_join(&s->perm, s->index, S("seg"));
	s->inbuf = arena_array(&s->perm, u8, SESSION_LINE_MAX);
	Arena work0 = ctx->work;

	out_str(out, S(".\thello\t"));
	out_i64(out, SESSION_PROTOCOL_VERSION);
	out_str(out, S("\t"));
	out_str_pct(out, s->root);
	out_str(out, S("\n"));
	out_flush(out);
	if (out->err) {
		return 1;
	}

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
	OsWatcher w = os_watch_open(os, &s->perm);
	if (!err_ok(w.err)) {
		session_warn_watch(s, ctx, w.err);
	} else {
		s->watch = w.watch;
		s->watching = true;
		session_watch_files(s, os, ctx, &disc.files, (Str){0}, true, work0);
	}

	DiscoverIn pre = { .disc = disc, .has_disc = true };
	if (session_full_refresh(s, os, ctx, pre, work0) != 0) {
		out_flush(err);
		return 1;
	}
	{
		Arena req = work0;
		if (session_apply(s, os, ctx, &req, false) != 0) {
			out_flush(err);
			return 1;
		}
	}

	for (;;) {
		Arena req = work0; // rewound per request: its front is the snapshot
		LineRes lr = session_read_line(s, os);
		if (lr.eof) {
			break;
		}
		if (lr.overlong) {
			if (session_reply_flush(out, S("request line too long"))) {
				return 1;
			}
			continue;
		}
		Str fields[5];
		Size nf = session_fields(lr.line, fields, ARRLEN(fields));
		Str verb = fields[0];
		if (str_eq(verb, S("quit"))) {
			if (nf != 1) {
				if (session_reply_flush(out, S("bad request"))) {
					return 1;
				}
				continue;
			}
			break;
		}
		bool is_refresh = str_eq(verb, S("refresh"));
		bool is_highlight = str_eq(verb, S("highlight"));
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
		if (!is_refresh && !is_highlight && !is_query) {
			if (session_reply_flush(out, S("unknown request"))) {
				return 1;
			}
			continue;
		}
		if ((is_refresh || is_highlight) && nf != 1) {
			if (session_reply_flush(out, S("bad request"))) {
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
				if (session_reply_flush(out, S("bad request"))) {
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
		} else if (is_highlight) {
			if (refresh != 0) {
				session_reply_error(out, S("refresh failed"));
			} else {
				Arena hlscratch = req;
				Str hlpath = path_join(&hlscratch, s->index, S("highlight"));
				out_str_pct(out, hlpath);
				out_str(out, S("\n.\tok\n"));
			}
		} else if (refresh != 0) {
			session_reply_error(out, S("refresh failed"));
		} else {
			int status = lookup_prepared(os, ctx, s->root, s->index, qcli, mask, LOOKUP_TSV, &s->segs, req);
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
