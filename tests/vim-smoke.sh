#!/bin/sh
# Headless Vim check of the glue in etc/vim: 'tagfunc' navigation, the quickfix
# queries, the lazy first sync and the sync on save. Vim is no dependency of the
# core, so a missing vim or binary is a skip with one note, not a failure.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
bin=${1:-./dexter-debug}
case $bin in
/*) ;;
*) bin=$root/$bin ;;
esac

if ! command -v vim >/dev/null 2>&1; then
	echo "skip vim-test: no vim" >&2
	exit 0
fi
if [ ! -x "$bin" ]; then
	echo "skip vim-test: no $bin" >&2
	exit 0
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# a cache and home of its own, so the user's index is never touched
export XDG_CACHE_HOME="$tmp/cache" HOME="$tmp"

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

# -u NONE leaves 'loadplugins' off, so ask for the plugin on the runtimepath;
# the test then talks to the plugin as any other user's Vim would
DEXTER_BIN=$bin DEXTER_PROJ=$proj \
	vim -es -N -u NONE -i NONE --cmd "set runtimepath^=$root/etc/vim" --cmd 'set loadplugins' \
		-S "$here/vim-smoke.vim"
