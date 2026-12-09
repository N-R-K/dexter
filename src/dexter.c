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

static const Str CLI_USAGE = S(
	"usage: dexter <command> [options]\n"
	"\n"
	"commands:\n"
	"  sync    [-q] [--root DIR] [--path PATH]   reindex the sources under DIR\n"
	"  def     [--root DIR] [--path PATH] NAME   jump to the definition of NAME\n"
	"  refs    [--root DIR] [--path PATH] NAME   list every occurrence of NAME\n"
	"  callers [--root DIR] [--path PATH] NAME   list every caller of NAME\n"
	"  vim-highlight [--root DIR] [--path PATH]   print the cached highlight file path\n");

static int
dexter_run(Os *os, AppCtx *ctx)
{
	Out *err = out_create(&ctx->mem, os, 2, 4096);

	enum { CMD_NONE, CMD_SYNC, CMD_DEF, CMD_REFS, CMD_CALLERS, CMD_VIM_HIGHLIGHT };
	Str cmd = ctx->nargs > 0 ? ctx->args[0] : (Str){0};
	int id = CMD_NONE;
	if (str_eq(cmd, S("sync"))) {
		id = CMD_SYNC;
	} else if (str_eq(cmd, S("def"))) {
		id = CMD_DEF;
	} else if (str_eq(cmd, S("refs"))) {
		id = CMD_REFS;
	} else if (str_eq(cmd, S("callers"))) {
		id = CMD_CALLERS;
	} else if (str_eq(cmd, S("vim-highlight"))) {
		id = CMD_VIM_HIGHLIGHT;
	}
	if (id == CMD_NONE) {
		out_str(err, CLI_USAGE);
		out_flush(err);
		return 2;
	}
	bool named = id == CMD_DEF || id == CMD_REFS || id == CMD_CALLERS;

	Cli cli = {0};
	OptCtx o = { .args = ctx->args + 1, .nargs = ctx->nargs - 1 };
	while (opt_next(&o)) {
		Str arg = {0};
		if (opt(&o, 0, S("root")) && opt_arg(&o, &arg)) {
			cli.root = arg;
		} else if (opt(&o, 0, S("path")) && opt_arg(&o, &arg)) {
			cli.path = arg;
		} else if (opt(&o, 'q', S("quiet"))) {
			if (id != CMD_SYNC) {
				out_strv(err, S("dexter: option `"), o.flag,
					S("`: only valid on sync\n"));
				out_flush(err);
				return 2;
			}
			cli.quiet = true;
		}
	}
	if (o.err) {
		out_strv(err, S("dexter: option `"), o.flag, S("`: "),
			OPT_ERR_MSG[o.err], S("\n"));
		out_flush(err);
		return 2;
	}
	if (named) {
		if (o.nargs != 1) {
			out_strv(err, S("dexter: "), cmd, S(" needs one NAME\n"));
			out_flush(err);
			return 2;
		}
		cli.name = o.args[0];
	} else if (o.nargs > 0) {
		out_strv(err, S("dexter: unexpected argument: "), o.args[0], S("\n"));
		out_flush(err);
		return 2;
	}

	switch (id) {
	case CMD_SYNC:          return cmd_sync(os, ctx, cli);
	case CMD_DEF:           return cmd_def(os, ctx, cli);
	case CMD_REFS:          return cmd_refs(os, ctx, cli);
	case CMD_CALLERS:       return cmd_callers(os, ctx, cli);
	case CMD_VIM_HIGHLIGHT: return cmd_vim_highlight(os, ctx, cli);
	}
	return 2;
}
