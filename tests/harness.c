// The test harness every suite includes: the counters, the checks and the arena
// a case runs in. Included after the code under test, never compiled alone: it
// needs Str, Arena and str_eq from it.

#include <stdio.h>
#include <string.h>

static int checks, failures;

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
check_str(Str got, Str want)
{
	++checks;
	if (!str_eq(got, want)) {
		++failures;
		fprintf(stderr, "FAIL got \"%.*s\" want \"%.*s\"\n",
			(int)got.len, (char *)got.s, (int)want.len, (char *)want.s);
	}
}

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

// ASSERTs len < cap, copies, NUL-terminates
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
static int
test_result(char *what)
{
	if (!failures) {
		return 0;
	}
	fprintf(stderr, "%s: %d checks, %d failed\n", what, checks, failures);
	return 1;
}
