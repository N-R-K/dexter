// source parsing boundary (included by dexter.c); tree-sitter lands here

#include <tree_sitter/api.h>

// the grammar entry points are declared here, not in a header; a dlopen loader
// (see doc/PLAN.md) replaces the two externs later without touching the parser
extern const TSLanguage *tree_sitter_c(void);
extern const TSLanguage *tree_sitter_cpp(void);

//// declarations

// what a name is: the symbol kind for a definition/declaration, the best guess
// for a reference
enum {
	PK_NAME = 0, // a plain name, or a reference whose kind is unknown
	PK_FUNC,
	PK_TYPE,
	PK_VAR,
	PK_FIELD,
	PK_ENUM,
	PK_MACRO,
	PK_PARAM,
};

// how a name appears
enum {
	PA_NONE = 0,
	PA_DEF,
	PA_DECL,
	PA_CALL,
	PA_USE,
	PA_ASSIGN,
};

enum { LANG_NONE = 0, LANG_C, LANG_CPP };

typedef struct { Rec *data; Size len, cap; } RecVec;

typedef struct {
	Arena  *a;
	Str     src;
	StrVec  names; // one entry per record while building, deduped at the end
	RecVec  recs;
} ParseCtx;

static u8     lang_of(Str rel);
static Str    node_span(Str src, TSNode n);
static bool   type_is(TSNode n, Str t);
static TSNode field(TSNode n, Str name);
static bool   field_is(TSNode n, u32 i, Str name);
static bool   node_text_is(Str src, TSNode n, Str lit);
static TSNode decl_name(TSNode d);
static bool   declarator_is_function(TSNode d);
static void   emit(ParseCtx *c, TSNode n, u8 kind, u8 attr);
static void   walk(ParseCtx *c, TSNode n, TSNode skip);
static void   walk_children(ParseCtx *c, TSNode n, TSNode skip);
static void   handle_call(ParseCtx *c, TSNode fn);
static void   handle_assign(ParseCtx *c, TSNode n);
static bool   declaration_extern(ParseCtx *c, TSNode n);
static Parsed parsed_finish(ParseCtx *c);

//// helpers

static u8
lang_of(Str rel)
{
	// .h defaults to C (see doc/PLAN.md); C++ is selected but not extracted yet
	static const struct { Str ext; u8 lang; } EXTS[] = {
		{ SC(".c"),   LANG_C },
		{ SC(".h"),   LANG_C },
		{ SC(".cc"),  LANG_CPP },
		{ SC(".cpp"), LANG_CPP },
		{ SC(".cxx"), LANG_CPP },
		{ SC(".hh"),  LANG_CPP },
		{ SC(".hpp"), LANG_CPP },
		{ SC(".hxx"), LANG_CPP },
	};
	for (Size i = 0; i < ARRLEN(EXTS); ++i) {
		if (str_match(rel, EXTS[i].ext, STR_TAIL)) {
			return EXTS[i].lang;
		}
	}
	return LANG_NONE;
}

// the bytes a node covers, empty when the range is outside the source
static Str
node_span(Str src, TSNode n)
{
	u32 beg = ts_node_start_byte(n);
	u32 end = ts_node_end_byte(n);
	if (end < beg) {
		return (Str){0};
	}
	Size len = CAST(Size, end - beg);
	if ((Size)beg + len > src.len) {
		return (Str){0};
	}
	return str_grab(str_shave(src, CAST(Size, beg), STR_HEAD), len, STR_HEAD);
}

static bool
type_is(TSNode n, Str t)
{
	return str_eq(str_from_cstr(ts_node_type(n)), t);
}

static TSNode
field(TSNode n, Str name)
{
	return ts_node_child_by_field_name(n, (const char *)name.s, CAST(u32, name.len));
}

static bool
field_is(TSNode n, u32 i, Str name)
{
	const char *f = ts_node_field_name_for_child(n, i);
	return f != NULL && str_eq(str_from_cstr(f), name);
}

static bool
node_text_is(Str src, TSNode n, Str lit)
{
	return str_eq(node_span(src, n), lit);
}

// the identifier a declarator declares, through pointers, arrays, parentheses
// and a trailing function part
static TSNode
decl_name(TSNode d)
{
	TSNode cur = d;
	while (!ts_node_is_null(cur)) {
		if (type_is(cur, S("identifier")) || type_is(cur, S("type_identifier")) ||
		    type_is(cur, S("field_identifier"))) {
			return cur;
		}
		TSNode next = field(cur, S("declarator"));
		if (ts_node_is_null(next)) {
			next = ts_node_named_child(cur, 0);
		}
		if (ts_node_is_null(next) || next.id == cur.id) {
			break;
		}
		cur = next;
	}
	return (TSNode){0};
}

static bool
declarator_is_function(TSNode d)
{
	TSNode cur = d;
	while (!ts_node_is_null(cur)) {
		if (type_is(cur, S("function_declarator"))) {
			return true;
		}
		TSNode next = field(cur, S("declarator"));
		if (ts_node_is_null(next)) {
			break;
		}
		cur = next;
	}
	return false;
}

// one record per named occurrence; a definition's own name node is passed down
// as `skip` so the walk does not reach it again as a plain use
static void
emit(ParseCtx *c, TSNode n, u8 kind, u8 attr)
{
	if (ts_node_is_null(n)) {
		return;
	}
	Str name = node_span(c->src, n);
	if (name.len <= 0) {
		return;
	}
	TSPoint p = ts_node_start_point(n);
	i32 idx = CAST(i32, c->names.len);
	*vec_push(&c->names, c->a) = name;
	Rec *r = vec_push(&c->recs, c->a);
	r->name = idx;
	r->line = CAST(u32, p.row + 1); // tree-sitter points are 0-based
	r->col = CAST(u16, MIN((u64)p.column + 1, (u64)MAXOF(u16)));
	r->kind = kind;
	r->attr = attr;
}

static void
walk_children(ParseCtx *c, TSNode n, TSNode skip)
{
	u32 count = ts_node_named_child_count(n);
	for (u32 i = 0; i < count; ++i) {
		walk(c, ts_node_named_child(n, i), skip);
	}
}

// x(...), s->fn(...): the callee is a call, everything else is walked normally
static void
handle_call(ParseCtx *c, TSNode fn)
{
	if (ts_node_is_null(fn)) {
		return;
	}
	if (type_is(fn, S("identifier"))) {
		emit(c, fn, PK_FUNC, PA_CALL);
	} else if (type_is(fn, S("field_expression"))) {
		TSNode arg = field(fn, S("argument"));
		emit(c, field(fn, S("field")), PK_FUNC, PA_CALL);
		if (!ts_node_is_null(arg)) {
			walk(c, arg, (TSNode){0});
		}
	} else {
		walk(c, fn, (TSNode){0});
	}
}

// the left side of an assignment (or the argument of ++/--): a write target
static void
handle_assign(ParseCtx *c, TSNode n)
{
	if (ts_node_is_null(n)) {
		return;
	}
	if (type_is(n, S("identifier"))) {
		emit(c, n, PK_NAME, PA_ASSIGN);
	} else if (type_is(n, S("field_expression"))) {
		TSNode arg = field(n, S("argument"));
		emit(c, field(n, S("field")), PK_FIELD, PA_ASSIGN);
		if (!ts_node_is_null(arg)) {
			walk(c, arg, (TSNode){0});
		}
	} else if (type_is(n, S("pointer_expression"))) {
		TSNode arg = field(n, S("argument"));
		if (!ts_node_is_null(arg)) {
			handle_assign(c, arg);
		}
	} else {
		walk(c, n, (TSNode){0});
	}
}

static bool
declaration_extern(ParseCtx *c, TSNode n)
{
	u32 count = ts_node_child_count(n);
	for (u32 i = 0; i < count; ++i) {
		TSNode ch = ts_node_child(n, i);
		if (type_is(ch, S("storage_class_specifier")) &&
		    node_text_is(c->src, ch, S("extern"))) {
			return true;
		}
	}
	return false;
}

// `skip` is a node already emitted as a definition: everything below it is
// walked except that one node, so a declarator's name is not also a use
static void
walk(ParseCtx *c, TSNode n, TSNode skip)
{
	if (ts_node_is_null(n) || n.id == skip.id) {
		return;
	}
	if (type_is(n, S("function_definition"))) {
		TSNode name = decl_name(field(n, S("declarator")));
		emit(c, name, PK_FUNC, PA_DEF);
		walk_children(c, n, name);
		return;
	}
	if (type_is(n, S("declaration"))) {
		// every declarator declares something; a function declarator without a
		// body is a prototype, and an extern variable is a declaration too
		bool ext = declaration_extern(c, n);
		u32 count = ts_node_child_count(n);
		for (u32 i = 0; i < count; ++i) {
			TSNode ch = ts_node_child(n, i);
			if (field_is(n, i, S("declarator"))) {
				TSNode name = decl_name(ch);
				bool fn = declarator_is_function(ch);
				emit(c, name, fn ? PK_FUNC : PK_VAR,
					(fn || ext) ? PA_DECL : PA_DEF);
				walk(c, ch, name);
			} else {
				walk(c, ch, skip);
			}
		}
		return;
	}
	if (type_is(n, S("field_declaration"))) {
		TSNode name = decl_name(field(n, S("declarator")));
		emit(c, name, PK_FIELD, PA_DEF);
		walk_children(c, n, name);
		return;
	}
	if (type_is(n, S("parameter_declaration"))) {
		TSNode name = decl_name(field(n, S("declarator")));
		emit(c, name, PK_PARAM, PA_DEF);
		walk_children(c, n, name);
		return;
	}
	if (type_is(n, S("type_definition"))) {
		TSNode name = decl_name(field(n, S("declarator")));
		emit(c, name, PK_TYPE, PA_DEF);
		walk_children(c, n, name);
		return;
	}
	if (type_is(n, S("struct_specifier")) || type_is(n, S("union_specifier")) ||
	    type_is(n, S("enum_specifier"))) {
		TSNode body = field(n, S("body"));
		TSNode name = field(n, S("name"));
		// a bare tag mention (`struct S *p;`) is a declaration, a written-out
		// body is the definition
		emit(c, name, PK_TYPE, ts_node_is_null(body) ? PA_DECL : PA_DEF);
		walk_children(c, n, name);
		return;
	}
	if (type_is(n, S("enumerator"))) {
		TSNode name = field(n, S("name"));
		emit(c, name, PK_ENUM, PA_DEF);
		walk_children(c, n, name);
		return;
	}
	if (type_is(n, S("preproc_def")) || type_is(n, S("preproc_function_def"))) {
		TSNode name = field(n, S("name"));
		emit(c, name, PK_MACRO, PA_DEF);
		walk_children(c, n, name);
		return;
	}
	if (type_is(n, S("call_expression"))) {
		TSNode fn = field(n, S("function"));
		handle_call(c, fn);
		walk_children(c, n, fn);
		return;
	}
	if (type_is(n, S("assignment_expression"))) {
		TSNode left = field(n, S("left"));
		handle_assign(c, left);
		walk_children(c, n, left);
		return;
	}
	if (type_is(n, S("update_expression"))) {
		TSNode arg = field(n, S("argument"));
		handle_assign(c, arg);
		walk_children(c, n, arg);
		return;
	}
	if (type_is(n, S("field_expression"))) {
		TSNode arg = field(n, S("argument"));
		emit(c, field(n, S("field")), PK_FIELD, PA_USE);
		if (!ts_node_is_null(arg)) {
			walk(c, arg, skip);
		}
		return;
	}
	if (type_is(n, S("identifier")) || type_is(n, S("type_identifier")) ||
	    type_is(n, S("field_identifier"))) {
		emit(c, n, PK_NAME, PA_USE);
		return;
	}
	walk_children(c, n, skip);
}

// the record's name index is the name-table offset only after segment_write
// remaps it, so names come out sorted, unique and arena-owned here
static Parsed
parsed_finish(ParseCtx *c)
{
	Parsed ret = {0};
	Size n = c->names.len;
	if (n == 0) {
		return ret;
	}
	Str *uniq = arena_array(c->a, Str, n);
	for (Size i = 0; i < n; ++i) {
		uniq[i] = c->names.data[i];
	}
	sort_str(uniq, n);
	Size nu = 0;
	for (Size i = 0; i < n; ++i) {
		if (i > 0 && str_eq(uniq[i], uniq[i - 1])) {
			continue;
		}
		uniq[nu++] = str_dup(c->a, uniq[i]); // the table outlives the source
	}
	for (Size i = 0; i < c->recs.len; ++i) {
		Rec *r = &c->recs.data[i];
		ASSERT(r->name >= 0 && CAST(Size, r->name) < n);
		r->name = CAST(i32, strs_bsearch(uniq, nu, c->names.data[r->name]));
		ASSERT(r->name >= 0);
	}
	ret.names = uniq;
	ret.nnames = nu;
	ret.recs = c->recs.data;
	ret.nrecs = c->recs.len;
	return ret;
}

//// entry

static Parsed
parse_source(Os *os, Arena *a, Str rel, Str src)
{
	(void)os;
	Parsed none = {0};
	// C++ is selected above but its extraction rules are not written yet;
	// anything else is not a language we speak. Both index as empty.
	if (lang_of(rel) != LANG_C) {
		return none;
	}
	TSParser *parser = ts_parser_new();
	if (parser == NULL) {
		return none;
	}
	if (!ts_parser_set_language(parser, tree_sitter_c())) {
		ts_parser_delete(parser);
		return none;
	}
	TSTree *tree = ts_parser_parse_string(parser, NULL, (const char *)src.s,
		CAST(u32, src.len));
	if (tree == NULL) {
		ts_parser_delete(parser);
		return none;
	}

	// syntax errors are advisory: the tree-sitter tree still carries whatever
	// parsed, so the walk is best-effort and never fatal
	ParseCtx c = {0};
	c.a = a;
	c.src = src;
	walk(&c, ts_tree_root_node(tree), (TSNode){0});

	ts_tree_delete(tree);
	ts_parser_delete(parser);
	return parsed_finish(&c);
}
