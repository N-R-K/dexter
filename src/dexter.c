// portable core: included by main_posix.c, never compiled alone

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t    u8;
typedef uint16_t   u16;
typedef uint32_t   u32;
typedef uint64_t   u64;
typedef int8_t     i8;
typedef int16_t    i16;
typedef int32_t    i32;
typedef int64_t    i64;
typedef ptrdiff_t  Size;
typedef intptr_t   iptr;

#define SIZEOF(...)  ((Size)sizeof(__VA_ARGS__))
#define ARRLEN(...)  (SIZEOF(__VA_ARGS__) / SIZEOF(0[__VA_ARGS__]))
#define MAXOF(T)     ((T)-1 < 1 ? ((((T)1 << (SIZEOF(T) * 8 - 2)) - 1) * 2 + 1) : (T)-1)
#define MINOF(T)     ((T)-1 < 1 ? (T)(0 - MAXOF(T) - 1) : (T)0)
#define MIN(A, B)    ((A) < (B) ? (A) : (B))
#define MAX(A, B)    ((A) > (B) ? (A) : (B))
#define S(X)         ((Str){ (u8 *)(X), SIZEOF(X) - 1 })
#define SC(X)        { (u8 *)(X), SIZEOF(X) - 1 }

#ifdef __GNUC__
	// compile debug builds with -fsanitize=undefined -fsanitize-trap
	#define ASSERT(X)  ((X) ? (void)0 : __builtin_unreachable())
#else
	#define ASSERT(X)  ((void)0)
#endif
// unsigned comparisons keep both bounds exact and -Wtype-limits-clean
// X is evaluated more than once: pass a value or variable
#define CAST(T, X)   (ASSERT( \
	(X) > 0 \
		? (u64)(X) - 1 < (u64)MAXOF(T) \
		: (u64)0 - (u64)(X) <= (u64)0 - (u64)MINOF(T) \
	), (T)(X))

#include "core.c"
#include "utils.c"
#include "segment.c"
#include "parse.c"
#include "sync.c"
#include "query.c"

//// entry

static int
dexter_run(Os *os, AppCtx *ctx)
{
	Arena scratch = ctx->mem;
	Out *err = out_create(&scratch, os, 2, 4096);
	if (ctx->nargs < 1) {
		out_str(err, S(
			"usage: dexter <command> [options]\n"
			"\n"
			"commands:\n"
			"  sync    [-q] [--root DIR] [--path PATH]   reindex the sources under DIR\n"
			"  def     [--root DIR] [--path PATH] NAME   jump to the definition of NAME\n"
			"  refs    [--root DIR] [--path PATH] NAME   list every occurrence of NAME\n"
			"  callers [--root DIR] [--path PATH] NAME   list every caller of NAME\n"
			"  vim-highlight [--root DIR] [--path PATH]   print the cached highlight file path\n"));
		out_flush(err);
		return 2;
	}

	Str cmd = ctx->args[0];
	Str *args = ctx->args + 1;
	Size nargs = ctx->nargs - 1;
	if (str_eq(cmd, S("sync"))) {
		return cmd_sync(os, ctx, args, nargs);
	}
	if (str_eq(cmd, S("def"))) {
		return cmd_def(os, ctx, args, nargs);
	}
	if (str_eq(cmd, S("refs"))) {
		return cmd_refs(os, ctx, args, nargs);
	}
	if (str_eq(cmd, S("callers"))) {
		return cmd_callers(os, ctx, args, nargs);
	}
	if (str_eq(cmd, S("vim-highlight"))) {
		return cmd_vim_highlight(os, ctx, args, nargs);
	}

	out_str(err, S(
		"usage: dexter <command> [options]\n"
		"\n"
		"commands:\n"
		"  sync    [-q] [--root DIR]   reindex the sources under DIR\n"
		"  def     [--root DIR] NAME   jump to the definition of NAME\n"
		"  refs    [--root DIR] NAME   list every occurrence of NAME\n"
		"  callers [--root DIR] NAME   list every caller of NAME\n"
		"  vim-highlight [--root DIR] [--path PATH]   print the cached highlight file path\n"));
	out_flush(err);
	return 2;
}
