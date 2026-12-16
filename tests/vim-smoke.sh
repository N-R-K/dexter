#!/bin/sh
# Headless Vim check of the glue in editors/vim: 'tagfunc' navigation, the quickfix
# queries, the highlight list, and the automatic refresh behind every query. The
# fixture is a local `.dexter` that `dexter init` built once, up front. Vim is no
# dependency of the core, so a missing vim or binary is a skip with one note, not
# a failure. Usage: vim-smoke.sh BIN [main|slow] -- one shard per invocation;
# dev.mk's vim-test-main/-slow targets run the two shards under make's -j.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
bin=${1:-./dexter-debug}
case $bin in
/*) ;;
*) bin=$root/$bin ;;
esac
shard=${2:-main}
case $shard in
main|slow) ;;
*) echo "FAIL vim-test: shard $shard is not main or slow" >&2; exit 1 ;;
esac

if ! command -v vim >/dev/null 2>&1; then
	echo "skip vim-test: no vim" >&2
	exit 0
fi
if [ ! -x "$bin" ]; then
	if [ $# -ge 1 ]; then
		echo "FAIL vim-test: explicit binary $bin is not executable" >&2
		exit 1
	fi
	echo "skip vim-test: no $bin" >&2
	exit 0
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

proj=$tmp/proj
mkdir -p "$proj/src" "$proj/.git"
cat >"$proj/src/a.c" <<'EOF'
int alpha(int x);

int alpha(int x)
{
	return x + 1;
}

int beta(void)
{
	return alpha(1);
}

int gamma(void)
{
	return alpha(2) + beta();
}

static int lonely(void)
{
	return 0;
}
#define MAGIC 7
typedef int Widget;
enum Color { RED, GREEN };
int m = MAGIC;
int StaleName;
EOF

cat >"$proj/src/b.c" <<'EOF'
int shared;

int sf(void)
{
    int shared = 1;
    return shared;
}

int sg(void)
{
    int shared = 2;
    return shared;
}
EOF

cat >"$proj/src/toggle.c" <<'EOF'
int togglesym(int x)
{
	return x + 1;
}
EOF

mkdir -p "$tmp/outside"
cat >"$tmp/outside/x.c" <<'EOF'
int outsym(int x)
{
	return x + 1;
}
EOF

# sibling project whose path exercises uri_encode()/uri_decode(): a space,
# multi-byte UTF-8 and a literal %41 in the directory name
mkdir -p "$tmp/pr ojé%41/src"
cat >"$tmp/pr ojé%41/src/w.c" <<'EOF'
int websym(int x)
{
	return x;
}

int useweb(void)
{
	return websym(1);
}
EOF

# the index is local and built by an explicit init: no HOME/XDG injection, no
# global cache, and nothing left for a query to index lazily
"$bin" init "$proj" >/dev/null
"$bin" init "$tmp/pr ojé%41" >/dev/null

# a shim that delays only the session subcommand, so the smoke can pin the
# 256 ms cancel, the busy fail-fast and the drain recovery headlessly. The
# marker beside the shim records when the delay ends, so a wait can anchor
# on the spawn actually completing instead of a deadline guessed past it
cat >"$tmp/dexter-shim" <<'EOF'
#!/bin/sh
if [ "$1" = session ]; then
	sleep 0.4
	touch "$(dirname "$0")/session-started"
fi
exec "$DEXTER_BIN" "$@"
EOF
chmod +x "$tmp/dexter-shim"

# a shim speaking protocol version 99, so the smoke can pin the greeting
# mismatch path: one clear message, session killed, query misses
cat >"$tmp/dexter-badver" <<'EOF'
#!/bin/sh
printf '.\thello\t99\t/tmp\n'
exec sleep 5
EOF
chmod +x "$tmp/dexter-badver"

# a shim that logs every invocation, so the no-.dexter case can prove the
# highlight lookup spawned nothing (a silent failure would pass without it)
cat >"$tmp/dexter-count" <<EOF
#!/bin/sh
echo "\$@" >>"$tmp/dexter-count.log"
exec "$bin" "\$@"
EOF
chmod +x "$tmp/dexter-count"

# -u NONE leaves 'loadplugins' off, so ask for the plugin on the runtimepath;
# the test then talks to the plugin as any other user's Vim would. One shard
# per invocation: main is the a.c narrative, slow the delayed-session block.
# Each invocation builds its own fixture above, so the shards share nothing
# and dev.mk can schedule them as separate targets under make's -j.
DEXTER_BIN=$bin DEXTER_SHIM=$tmp/dexter-shim DEXTER_BADVER=$tmp/dexter-badver DEXTER_COUNT_SHIM=$tmp/dexter-count DEXTER_PROJ=$proj DEXTER_SHARD=$shard \
	vim -es -N -u NONE -i NONE --cmd "set runtimepath^=$root/editors/vim" --cmd 'set loadplugins' \
		-S "$here/vim-smoke.vim"

# main only: User DexterSetup fires at the end of plugin load, before the first file:
# defined in --cmd (before plugins source), its veto leaves the opened
# file's 'tagfunc' unset. This is the auto-loaded install's config path.
if [ "$shard" = main ]; then
	vim -es -N -u NONE -i NONE --cmd "set runtimepath^=$root/editors/vim" --cmd 'set loadplugins' \
		--cmd "autocmd User DexterSetup call g:DexterOptionsSet({'bind_tagfunc': 0})" \
		"$proj/src/toggle.c" \
		-c "call writefile([&l:tagfunc], '$tmp/user-setup.out')" -c 'qall!'
	test -f "$tmp/user-setup.out"
	test -z "$(cat "$tmp/user-setup.out")"
fi
