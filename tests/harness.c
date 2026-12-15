// the test harness every suite includes: the counters, the checks and the arena
// a case runs in. Included after the code under test, never compiled alone: it
// needs Str, Arena and str_eq from it.

#include <stdio.h>
#include <string.h>

static int checks, failures, skips;

static void
check_at(bool ok, char *what, char *file, int line)
{
	++checks;
	if (!ok) {
		++failures;
		fprintf(stderr, "FAIL %s:%d: %s\n", file, line, what);
	}
}
#define CHECK(COND) check_at(!!(COND), #COND, __FILE__, __LINE__)
#define check(OK, WHAT) check_at(!!(OK), (WHAT), __FILE__, __LINE__)

static void
print_escaped(Str s)
{
	u8 *p = s.s;
	// a long want (a whole spawn capture) must not flood the log: the length
	// says more than byte 40000 does
	Size show = s.len < 160 ? s.len : 160;
	for (Size i = 0; i < show; ++i) {
		u8 c = *p++;
		if (c == '\n') {
			fprintf(stderr, "\\n");
		} else if (c == '\t') {
			fprintf(stderr, "\\t");
		} else if (c == '\r') {
			fprintf(stderr, "\\r");
		} else if (c == '"' || c == '\\') {
			fprintf(stderr, "\\%c", c);
		} else if (c >= 32 && c < 127) {
			fprintf(stderr, "%c", c);
		} else {
			fprintf(stderr, "\\x%02X", c);
		}
	}
	if (s.len > show) {
		fprintf(stderr, "...<%lld bytes total>", (long long)s.len);
	}
}

static void
check_str_at(Str got, Str want, char *file, int line)
{
	++checks;
	if (!str_eq(got, want)) {
		++failures;
		fprintf(stderr, "FAIL %s:%d: got \"", file, line);
		print_escaped(got);
		fprintf(stderr, "\" want \"");
		print_escaped(want);
		fprintf(stderr, "\"\n");
	}
}
#define check_str(GOT, WANT) check_str_at((GOT), (WANT), __FILE__, __LINE__)

// a whole test function that checks nothing proves nothing: run it through
// this so deleting or emptying a test cannot stay green. it proves the call
// tree made at least one check (or took a counted skip) — helper checks
// count too, so it cannot prove assertions inside survived, only that the
// test is not literally empty
#define RUN_TEST(NAME, CALL) do { \
	int before_ = checks, skips_before_ = skips; \
	CALL; \
	check_at(checks > before_ || skips > skips_before_, "test ran: " NAME, __FILE__, __LINE__); \
} while (0)

// byte copy with no terminator; the caller owns bounds and offsets
static void
buf_put(void *dst, const void *src, Size n)
{
	u8 *d = dst;
	const u8 *s = src;
	for (Size i = 0; i < n; ++i) {
		d[i] = s[i];
	}
}

static void
buf_put_cstr(char *dst, Size cap, Str s)
{
	ASSERT(s.len < cap);
	buf_put(dst, s.s, s.len);
	dst[s.len] = '\0';
}

// a check inside a case table's loop: its own condition is not a literal, so
// the failure names the table and the row the condition came from
static void
check_row(bool ok, char *table, Size i, char *file, int line)
{
	++checks;
	if (!ok) {
		++failures;
		fprintf(stderr, "FAIL %s:%d: %s[%d]\n", file, line, table, (int)i);
	}
}
#define CHECK_ROW(TABLE, I, COND) \
	check_row(!!(COND), (TABLE), (I), __FILE__, __LINE__)

// every case gets the same arena, filled with 0x55 so a read of memory no case
// wrote is visible
enum { TEST_ARENA_SIZE = 1 << 20 };
static u8 test_mem[TEST_ARENA_SIZE];

static Arena
fresh_arena(void)
{
	memset(test_mem, 0x55, sizeof(test_mem));
	return arena_create(test_mem, TEST_ARENA_SIZE);
}

// the suite's exit status: the counts go to stderr only when something failed
// or a case was skipped (a skip keeps the exit green but never silent)
static int
test_result(char *what)
{
	if (!failures && !skips) {
		return 0;
	}
	fprintf(stderr, "%s: %d checks, %d failed, %d skipped\n", what, checks, failures, skips);
	return failures ? 1 : 0;
}
