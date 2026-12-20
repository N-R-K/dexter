include Makefile

# drop the release strip: sanitizer reports need the symbol table
LDFLAGS := $(filter-out -s,$(LDFLAGS))

WARNINGS += -Wshadow -Wconversion
# Each binary is one translation unit that #includes its parts, so only the
# compiler knows what it is built from: -MMD -MP makes it write that list to
# <unit>.d, which this file includes back at the end.
DEPS = -MMD -MP
# Tests and the debug binary always carry sanitizers and a trap on undefined
# behavior; none of them is a benchmark, so nothing gets a release build.
DEBUG = -O0 -g3 -DDEBUG -fsanitize=address,undefined -fsanitize-trap=undefined -fno-omit-frame-pointer
# TSan cannot share a binary with ASan; this suite is the race check for the
# parallel refresh (per-worker arenas, outcomes written to disjoint slots)
TSAN = -O1 -g -DDEBUG -fsanitize=thread -fno-omit-frame-pointer
# one target per suite, so `make -j test` runs them together
SUITES = tests/test tests/posix-test tests/posix-test-tsan

.PHONY: test test-lite lint analyze analyze-gcc analyze-clang-tidy hooks dev-clean smoke vim-test vim-test-main vim-test-slow $(addsuffix .run,$(SUITES))

dexter-debug: src/dexter.h $(wildcard src/*.c)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(DEBUG) $(DEPS) $(LDFLAGS) -o $@ src/main_posix.c $(LDLIBS)

tests/test: tests/test.c tests/harness.c src/dexter.h $(wildcard src/*.c)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(DEBUG) $(DEPS) $(LDFLAGS) -o $@ tests/test.c $(LDLIBS) -ltree-sitter-c -ltree-sitter-cpp

tests/posix-test: tests/posix-test.c tests/harness.c src/dexter.h $(wildcard src/*.c)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(DEBUG) $(DEPS) $(LDFLAGS) -o $@ tests/posix-test.c $(LDLIBS)

tests/posix-test-tsan: tests/posix-test.c tests/harness.c src/dexter.h $(wildcard src/*.c)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(TSAN) $(DEPS) $(LDFLAGS) -o $@ tests/posix-test.c $(LDLIBS)

# the first suite runs the core over a fake platform, the second the real POSIX
# seam against a temporary directory of its own, so -j is safe
test: $(addsuffix .run,$(SUITES)) smoke vim-test

# the fast loop while editing: the fake-platform suite alone; test stays the gate
test-lite: tests/test.run

# one rule for all of them: make skips implicit rule search for a .PHONY target,
# so a plain `%.run: %` would quietly run nothing. The fresh directory goes to
# every suite as argv[1] (the fake-platform suite ignores it) and is removed
# whatever the binary's exit, a sanitizer trap included, so -j stays safe
$(addsuffix .run,$(SUITES)): %.run: %
	@d=$$(mktemp -d /tmp/dexter-posix-XXXXXX) || exit 1; \
	./$* $$d; status=$$?; \
	rm -rf $$d; \
	exit $$status

# only the compiled binary proves it boots: --help and --version answer at
# exit 0, a bare invocation is a usage error at exit 2. Both streams are
# merged here, which stream each lands on is pinned by the suites
smoke: dexter-debug
	@check() { \
		want_rc=$$1; want=$$2; shift 2; \
		got=$$(./dexter-debug "$$@" 2>&1); status=$$?; \
		if [ $$status -ne $$want_rc ]; then \
			echo "FAIL smoke: $${*:-bare} exit $$status, want $$want_rc"; exit 1; \
		fi; \
		case "$$got" in \
		"$$want"*) ;; \
		*) echo "FAIL smoke: $${*:-bare} output does not start '$$want'"; exit 1;; \
		esac; \
	}; \
	check 0 "usage: dexter" --help; \
	check 0 "dexter v" --version; \
	check 2 "usage: dexter"

# the glue in editors/vim is Vim9script, so its check is a headless Vim rather than
# a compiler; without vim on the box the script prints its one note and exits 0.
# two shards as separate targets, each building its own fixture, so make's -j
# schedules them against the suites instead of serially inside one recipe
vim-test: vim-test-main vim-test-slow

vim-test-main vim-test-slow: vim-test-%: dexter-debug
	@./tests/vim-smoke.sh ./dexter-debug $*

# Reminders the compiler cannot give, over the change at hand: a clean run is
# silent, and whatever it prints is worth acting on before a commit. Run
# together with `analyze` in one invocation (see AGENTS.md). lint.sh never
# fails; lint-man.sh fails on the rule it owns
lint: hooks
	@./etc/lint.sh
	@./etc/lint-man.sh

analyze:
	@$(MAKE) -k --no-print-directory -f etc/dev.mk analyze-gcc analyze-clang-tidy

# the unity TU is the only compile unit: analyzing it covers every src/*.c
analyze-gcc:
	gcc src/main_posix.c -o /dev/null -c $(CPPFLAGS) $(WARNINGS) -fanalyzer \
		-Ofast -fwhole-program -Werror

analyze-clang-tidy:
	@command -v clang-tidy >/dev/null || { echo "analyze-clang-tidy: clang-tidy not found (Alpine: apk add clang22-extra-tools)" >&2; exit 1; }
	clang-tidy --config-file=./etc/.clang-tidy --warnings-as-errors='*' \
		src/main_posix.c --quiet -- -std=c11 $(CPPFLAGS)

# git never clones hooks, so a fresh clone has none: link the tracked
# commit-msg hook in. Best-effort like lint itself: no repo, no-op; a
# pre-existing regular-file hook is left alone with a warning, never
# overwritten. The absolute target self-heals on the next lint run if
# the clone moves.
hooks:
	@dir=$$(git rev-parse --git-path hooks 2>/dev/null) || exit 0; \
	if [ -e $$dir/commit-msg ] && [ ! -L $$dir/commit-msg ]; then \
		echo "hooks: $$dir/commit-msg exists and is not a symlink; leaving it alone" >&2; exit 0; \
	fi; \
	ln -sf $(CURDIR)/etc/git-hooks/commit-msg $$dir/commit-msg

dev-clean:
	rm -f dexter-debug $(SUITES)
	rm -f dexter-debug.d tests/*.d

clean: dev-clean

# dependency files from the compiler: an edit to a source rebuilds exactly the
# binaries built from it, and nothing above lists that by hand
-include dexter-debug.d $(wildcard tests/*.d)
