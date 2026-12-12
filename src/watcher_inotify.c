// inotify is not posix, but it's not linux specific either (bsd's have libinotify)
// included by main_posix.c; a build flag may later select a different backend here
#include <sys/inotify.h>

//// directory watches (inotify)

enum {
	WATCH_MASK = IN_MODIFY | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE
		| IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF,
	WATCH_PEND_CAP = 1 << 16,
};

// one watched directory; nodes are never freed (the caller's arena owns
// them), removal only unlinks
typedef struct WatchDir WatchDir;
struct WatchDir {
	i32      wd;
	Str      dir;
	WatchDir *next;
};

typedef struct {
	i32      fd;
	WatchDir *head;
	u8       *pend; // raw bytes read but not yet handed out
	Size     pend_len;
	Size     pend_cap;
} WatchState;

static WatchDir *
watch_find_wd(WatchState *st, i32 wd)
{
	for (WatchDir *n = st->head; n != NULL; n = n->next) {
		if (n->wd == wd) {
			return n;
		}
	}
	return NULL;
}

static OsWatcher
os_watch_open(Os *os, Arena *a)
{
	UNUSED(os);
	OsWatcher ret = {0};
	int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (fd < 0) {
		ret.err = err_of(errno);
		return ret;
	}
	WatchState *st = arena_item(a, WatchState);
	st->fd = fd;
	st->pend = arena_alloc(a, WATCH_PEND_CAP, SIZEOF(u8), (Size)_Alignof(max_align_t), 0);
	st->pend_cap = WATCH_PEND_CAP;
	ret.watch = (iptr)st;
	return ret;
}

static OsError
os_watch_close(Os *os, iptr watch)
{
	UNUSED(os);
	WatchState *st = (WatchState *)watch;
	if (st == NULL) {
		return (OsError){0};
	}
	if (close(st->fd) < 0) {
		return err_of(errno);
	}
	return (OsError){0};
}

static OsError
os_watch_add(Os *os, iptr watch, Str dir, Arena *a)
{
	UNUSED(os);
	WatchState *st = (WatchState *)watch;
	if (st == NULL) {
		return err_fail(S("watcher is closed"));
	}
	Arena scratch = *a;
	char *cpath = str_to_cstr(dir, &scratch);
	int wd = inotify_add_watch(st->fd, cpath, CAST(u32, WATCH_MASK));
	if (wd < 0) {
		return err_of(errno); // ENOSPC here is the caller's cue to degrade
	}
	// the kernel keys watches by inode, so a re-added directory (renamed,
	// or added twice) comes back with its existing wd: refresh its path
	WatchDir *found = watch_find_wd(st, CAST(i32, wd));
	if (found != NULL) {
		found->dir = str_dup(a, dir);
		return (OsError){0};
	}
	WatchDir *node = arena_item(a, WatchDir);
	*node = (WatchDir){ .wd = CAST(i32, wd), .dir = str_dup(a, dir), .next = st->head };
	st->head = node;
	return (OsError){0};
}

static OsError
os_watch_remove(Os *os, iptr watch, Str dir, Arena scratch)
{
	UNUSED(os); UNUSED(scratch);
	WatchState *st = (WatchState *)watch;
	if (st == NULL) {
		return err_fail(S("watcher is closed"));
	}
	for (WatchDir **link = &st->head; *link != NULL; link = &(*link)->next) {
		if (!str_eq((*link)->dir, dir)) {
			continue;
		}
		// an EINVAL here means the kernel already dropped it (IN_IGNORED)
		if (inotify_rm_watch(st->fd, (*link)->wd) != 0 && errno != EINVAL) {
			return err_of(errno);
		}
		*link = (*link)->next; // the node stays in the arena, unlinked
		return (OsError){0};
	}
	return (OsError){0}; // already gone is success
}

static i32
watch_flags_of(u32 mask)
{
	i32 flags = 0;
	if (mask & (IN_MODIFY | IN_CLOSE_WRITE)) {
		flags |= WATCH_CHANGED;
	}
	if (mask & IN_CREATE) {
		flags |= WATCH_CREATED;
	}
	if (mask & (IN_DELETE | IN_DELETE_SELF)) {
		flags |= WATCH_DELETED;
	}
	if (mask & (IN_MOVED_FROM | IN_MOVE_SELF)) {
		flags |= WATCH_MOVED_FROM;
	}
	if (mask & IN_MOVED_TO) {
		flags |= WATCH_MOVED_TO;
	}
	if (mask & IN_ISDIR) {
		flags |= WATCH_ISDIR;
	}
	return flags;
}

static OsWatchEvents
os_watch_drain(Os *os, iptr watch, WatchEvent *evs, Size max, Arena *a)
{
	UNUSED(os);
	OsWatchEvents ret = {0};
	WatchState *st = (WatchState *)watch;
	if (st == NULL) {
		ret.err = err_fail(S("watcher is closed"));
		return ret;
	}
	if (max <= 0) {
		return ret;
	}
	for (;;) {
		// hand out what is already buffered before reading more, so a
		// drain never reads past `max` into the void: leftovers stay in
		// pend for the next drain
		while (st->pend_len >= 16 && ret.len < max) {
			struct inotify_event *e = (struct inotify_event *)st->pend;
			u32 mask = e->mask;
			Size name_len = CAST(Size, e->len);
			Size evsize = 16 + name_len;
			if (name_len > st->pend_cap || evsize > st->pend_len) {
				break; // incomplete event: needs more bytes from the kernel
			}
			// an overflow event carries wd -1: emit it, never look it up
			WatchDir *node = NULL;
			if (!(mask & IN_Q_OVERFLOW)) {
				node = e->wd >= 0 ? watch_find_wd(st, e->wd) : NULL;
			}
			if (mask & IN_Q_OVERFLOW) {
				evs[ret.len++] = (WatchEvent){ .flags = WATCH_OVERFLOW };
			} else if (mask & IN_IGNORED) {
				// the kernel dropped this watch itself; just forget it
				if (node != NULL) {
					WatchDir **link = &st->head;
					while (*link != node) {
						link = &(*link)->next;
					}
					*link = node->next;
				}
			} else if (node != NULL) {
				Str path;
				if (name_len > 0) {
					Size nlen = 0;
					while (nlen < name_len && e->name[nlen] != '\0') {
						++nlen;
					}
					Str name = { (u8 *)e->name, CAST(Size, nlen) };
					path = path_join(a, node->dir, name);
				} else {
					path = str_dup(a, node->dir); // a *_SELF event names the dir itself
				}
				evs[ret.len++] = (WatchEvent){ .path = path, .flags = watch_flags_of(mask) };
			}
			// an unknown wd names nothing we know: consume and move on
			Size rest = st->pend_len - evsize;
			for (Size i = 0; i < rest; ++i) {
				st->pend[i] = st->pend[evsize + i];
			}
			st->pend_len = rest;
		}
		if (ret.len >= max) {
			break;
		}
		ssize_t nread = read(st->fd, st->pend + st->pend_len,
			CAST(size_t, st->pend_cap - st->pend_len));
		if (nread < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno != EAGAIN) {
				ret.err = err_of(errno);
			}
			break; // EAGAIN: nothing more pending right now
		}
		if (nread == 0) {
			break;
		}
		st->pend_len += nread;
	}
	return ret;
}
