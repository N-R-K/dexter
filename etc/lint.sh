#!/bin/sh
# Reminders for the conventions the compiler cannot check, over the change at
# hand: the unstaged and staged diff, or HEAD's own patch when the tree is
# clean. It never fails: it names the line and what to think about, on stderr,
# and exits 0. See "Arena stomping" and "Out Params" in the nrk-style pitfalls.

set -u

diff=$(git diff HEAD -- src tests 2>/dev/null)
if [ -z "$diff" ]; then
	diff=$(git show --format= HEAD -- src tests 2>/dev/null)
fi
if [ -z "$diff" ]; then
	exit 0
fi

printf '%s\n' "$diff" | awk '
# every char of the line, counting the parentheses a signature may wrap over
function parens(s,   i, d) {
	d = 0
	for (i = 1; i <= length(s); ++i) {
		if (substr(s, i, 1) == "(") {
			d++
		} else if (substr(s, i, 1) == ")") {
			d--
		}
	}
	return d
}

function report(at, msg) {
	printf "%s:%d: %s\n", file, at, msg
}

# a signature is complete: only a definition that takes an arena by pointer is
# worth a word, and only its author knows whether the arena is a result
function settled(   name) {
	if (depth > 0) {
		return
	}
	if (sig ~ /Arena[ \t]*\*/ && sig !~ /\)[ \t]*;/) {
		name = sig
		sub(/[ \t]*\(.*/, "", name)
		report(at, name " takes `Arena *`: does it return arena data? a function that does not takes `Arena scratch` by value")
	}
	sig = ""
	depth = 0
}

/^\+\+\+ / {
	file = substr($0, 7)
	sub(/^b\//, "", file)
	next
}

/^@@ / {
	match($0, /\+[0-9]+/)
	line = substr($0, RSTART + 1, RLENGTH - 1) - 1
	sig = ""
	depth = 0
	next
}

/^\+/ {
	t = substr($0, 2)
	line++
	if (t ~ /(^|[^A-Za-z0-9_])Arena[ \t]+a([^A-Za-z0-9_]|$)/) {
		report(line, "an Arena named `a`: `a` is the permanent arena, a scratch copy is `scratch`")
	}
	# `.s[` reaches past the str_* helpers (and their asserts) to the bytes
	if (t ~ /\.s[ \t]*\[|->s[ \t]*\[/) {
		report(line, "direct `Str` indexing: nrk-style violation. use `str_` helpers, adding one if needed.")
	}
	if (depth > 0) {
		sig = sig " " t
		depth += parens(t)
		settled()
	} else if (t ~ /^[A-Za-z_][A-Za-z0-9_]*[ \t]*\(/) {
		# the name at column 0 with its return type above is how a definition
		# starts here, so this is one and a wrapping parameter list follows
		sig = t
		at = line
		depth = parens(t)
		settled()
	}
	next
}

/^ / {
	line++
	next
}
' >&2

exit 0
