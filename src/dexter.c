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
#define UNUSED(X)    ((void)(X))
#define NOP()        ((void)0)

#ifdef __GNUC__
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

#include "dexter.h"
#include "core.c"
#include "utils.c"
#include "segment.c"
#include "sort.c"
#include "parse.c"
#include "sync.c"
#include "query.c"
#include "session.c"

//// entry

static const Str CLI_USAGE = S(
	"usage: dexter <command> [options]\n"
	"\n"
	"commands:\n"
	"  init [ROOT]                          initialize ROOT's local index\n"
	"  def  [--path PATH] [--at L:C] NAME   jump to the definition of NAME\n"
	"  refs [--path PATH] [--at L:C] NAME   list every occurrence of NAME\n"
	"  assign [--path PATH] [--at L:C] NAME list assignment sites of NAME\n"
	"  callers [--path PATH] NAME           list every caller of NAME\n"
	"  session [--path PATH] [ROOT]         long-lived server over stdin/stdout\n"
	"  vim-highlight [--path PATH]          print the cached highlight file path\n"
	"\n"
	"common options:\n"
	"  -h, --help                           print this usage text and exit\n"
	"  -v, --version                        print version and exit\n"
);

static const Str CLI_VERSION = S(
	"dexter v0.0.0\n"
	"Copyright (C) 2026 NRK.\n"
	"License: public domain (Unlicense) <https://unlicense.org>\n"
	"Upstream: <https://github.com/N-R-K/dexter>\n"
);

// rc 0 answers on stdout, anything else is the usage bail-out on stderr
static int
print_bail(AppCtx *ctx, int rc, Str s)
{
	Out *o = rc == 0 ? ctx->out : ctx->err;
	out_str(o, s);
	out_flush(o);
	return rc == 0 && o->err ? 1 : rc;
}

static int
dexter_run(Os *os, AppCtx *ctx)
{
	ctx->out = out_create(&ctx->mem, os, 1, 1 << 14);
	ctx->err = out_create(&ctx->mem, os, 2, 4096);
	ctx->work = ctx->mem; // one-shot commands allocate from the whole block
	Out *err = ctx->err;

	enum { CMD_NONE, CMD_INIT, CMD_SESSION, CMD_DEF, CMD_REFS, CMD_CALLERS, CMD_ASSIGN, CMD_VIM_HIGHLIGHT };
	Str cmd = ctx->nargs > 0 ? ctx->args[0] : (Str){0};
	int id = CMD_NONE;
	if (str_eq(cmd, S("init"))) {
		id = CMD_INIT;
	} else if (str_eq(cmd, S("session"))) {
		id = CMD_SESSION;
	} else if (str_eq(cmd, S("def"))) {
		id = CMD_DEF;
	} else if (str_eq(cmd, S("refs"))) {
		id = CMD_REFS;
	} else if (str_eq(cmd, S("callers"))) {
		id = CMD_CALLERS;
	} else if (str_eq(cmd, S("assign"))) {
		id = CMD_ASSIGN;
	} else if (str_eq(cmd, S("vim-highlight"))) {
		id = CMD_VIM_HIGHLIGHT;
	}
	bool named = id == CMD_DEF || id == CMD_REFS || id == CMD_CALLERS || id == CMD_ASSIGN;
	bool cmd_valid = id != CMD_NONE;

	Cli cli = {0};
	OptCtx o = { .args = ctx->args + cmd_valid, .nargs = ctx->nargs - cmd_valid };
	while (opt_next(&o)) {
		Str arg = {0};
		if (id != CMD_INIT && opt(&o, 0, S("path")) && opt_arg(&o, &arg)) {
			cli.path = arg;
		} else if ((id == CMD_DEF || id == CMD_REFS || id == CMD_ASSIGN) && opt(&o, 0, S("at")) &&
		           opt_arg(&o, &arg))
		{
			AtHit at = at_parse(arg);
			if (!at.ok) {
				out_str(err, S("dexter: option `--at`: invalid LINE:COL\n"));
				out_flush(err);
				return 2;
			}
			cli.at_line = at.line;
			cli.at_col = at.col;
			cli.has_at = true;
		} else if (opt(&o, 'h', S("help"))) {
			return print_bail(ctx, 0, CLI_USAGE);
		} else if (opt(&o, 'v', S("version"))) {
			return print_bail(ctx, 0, CLI_VERSION);
		}
	}
	if (o.err) {
		out_strv(err, S("dexter: option `"), o.flag, S("`: "),
		         OPT_ERR_MSG[o.err], S("\n"));
		out_flush(err);
		return 2;
	}
	if (!cmd_valid) {
		// an empty first argument is the usage bail-out, not a subcommand
		if (cmd.len > 0 && !str_match(cmd, S("-"), STR_PREFIX)) {
			out_strv(err, S("dexter: unknown subcommand: "), cmd, S("\n"));
		}
		return print_bail(ctx, 2, CLI_USAGE);
	}
	if (named) {
		if (o.nargs != 1) {
			out_strv(err, S("dexter: "), cmd, S(" needs one NAME\n"));
			out_flush(err);
			return 2;
		}
		cli.name = o.args[0];
	} else if (id == CMD_INIT || id == CMD_SESSION) {
		if (o.nargs > 1) {
			out_strv(err, S("dexter: "), cmd, S(" accepts at most one ROOT\n"));
			out_flush(err);
			return 2;
		}
		if (id == CMD_SESSION && cli.path.s != NULL && o.nargs == 1) {
			out_strv(err, S("dexter: "), cmd, S(" accepts --path or ROOT, not both\n"));
			out_flush(err);
			return 2;
		}
		if (o.nargs == 1) {
			cli.root = o.args[0];
		}
	} else if (o.nargs > 0) {
		out_strv(err, S("dexter: unexpected argument: "), o.args[0], S("\n"));
		out_flush(err);
		return 2;
	}

	switch (id) {
	case CMD_INIT:          return cmd_init(os, ctx, cli);
	case CMD_SESSION:       return cmd_session(os, ctx, cli);
	case CMD_DEF:           return cmd_lookup(os, ctx, cli, Q_DEF);
	case CMD_REFS:          return cmd_lookup(os, ctx, cli, Q_ALL);
	case CMD_CALLERS:       return cmd_lookup(os, ctx, cli, Q_CALL);
	case CMD_ASSIGN:        return cmd_lookup(os, ctx, cli, Q_ASSIGN);
	case CMD_VIM_HIGHLIGHT: return cmd_vim_highlight(os, ctx, cli);
	default:                ASSERT(0); break;
	}
	return 2;
}
