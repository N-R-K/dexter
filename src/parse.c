// source parsing boundary (included by dexter.c); tree-sitter lands here

#include <tree_sitter/api.h>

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

enum { LANG_NONE = 0, LANG_C, LANG_CPP, LANG_COUNT };

typedef const TSLanguage *GrammarFn(void);

static const struct { Str lib; Str symbol; } LANG_LIBS[LANG_COUNT] = {
	[LANG_C] = { S("libtree-sitter-c"), S("tree_sitter_c") },
};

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
static void   emit(ParseCtx *c, TSNode n, u8 kind, u8 attr, Str scope);
static void   walk(ParseCtx *c, TSNode n, TSNode skip, Str scope);
static void   walk_children(ParseCtx *c, TSNode n, TSNode skip, Str scope);
static void   handle_call(ParseCtx *c, TSNode fn, Str scope);
static void   handle_assign(ParseCtx *c, TSNode n, Str scope);
static bool   declaration_extern(ParseCtx *c, TSNode n);
static Parsed parsed_finish(ParseCtx *c);
static OsError parse_init_langs(Os *os, Arena *a, StrVec files, GrammarFn **langs);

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
// as `skip` so the walk does not reach it again as a plain use. an empty scope
// is no scope (-1); a named one is interned in the same table as record names
static void
emit(ParseCtx *c, TSNode n, u8 kind, u8 attr, Str scope)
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
	i32 sidx = -1;
	if (scope.s != NULL && scope.len > 0) {
		sidx = CAST(i32, c->names.len);
		*vec_push(&c->names, c->a) = scope;
	}
	Rec *r = vec_push(&c->recs, c->a);
	r->name = idx;
	r->scope = sidx;
	r->line = CAST(u32, p.row + 1); // tree-sitter points are 0-based
	r->col = CAST(u16, MIN((u64)p.column + 1, (u64)MAXOF(u16)));
	r->kind = kind;
	r->attr = attr;
}

static void
walk_children(ParseCtx *c, TSNode n, TSNode skip, Str scope)
{
	u32 count = ts_node_named_child_count(n);
	for (u32 i = 0; i < count; ++i) {
		walk(c, ts_node_named_child(n, i), skip, scope);
	}
}

// x(...), s->fn(...): the callee is a call, everything else is walked normally
static void
handle_call(ParseCtx *c, TSNode fn, Str scope)
{
	if (ts_node_is_null(fn)) {
		return;
	}
	if (type_is(fn, S("identifier"))) {
		emit(c, fn, PK_FUNC, PA_CALL, scope);
	} else if (type_is(fn, S("field_expression"))) {
		TSNode arg = field(fn, S("argument"));
		emit(c, field(fn, S("field")), PK_FUNC, PA_CALL, scope);
		if (!ts_node_is_null(arg)) {
			walk(c, arg, (TSNode){0}, scope);
		}
	} else {
		walk(c, fn, (TSNode){0}, scope);
	}
}

// the left side of an assignment (or the argument of ++/--): a write target
static void
handle_assign(ParseCtx *c, TSNode n, Str scope)
{
	if (ts_node_is_null(n)) {
		return;
	}
	if (type_is(n, S("identifier"))) {
		emit(c, n, PK_NAME, PA_ASSIGN, scope);
	} else if (type_is(n, S("field_expression"))) {
		TSNode arg = field(n, S("argument"));
		emit(c, field(n, S("field")), PK_FIELD, PA_ASSIGN, scope);
		if (!ts_node_is_null(arg)) {
			walk(c, arg, (TSNode){0}, scope);
		}
	} else if (type_is(n, S("pointer_expression"))) {
		TSNode arg = field(n, S("argument"));
		if (!ts_node_is_null(arg)) {
			handle_assign(c, arg, scope);
		}
	} else {
		walk(c, n, (TSNode){0}, scope);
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
// walked except that one node, so a declarator's name is not also a use.
// `scope` is the enclosing function name (empty at file scope); a struct or
// union body replaces it with the tag (or the typedef name, see the
// type_definition case) for its fields, and an enum body keeps it, so enum
// constants are scoped to where they are written, never to the enum
static void
walk(ParseCtx *c, TSNode n, TSNode skip, Str scope)
{
	if (ts_node_is_null(n) || n.id == skip.id) {
		return;
	}
	if (type_is(n, S("function_definition"))) {
		TSNode name = decl_name(field(n, S("declarator")));
		Str fname = ts_node_is_null(name) ? (Str){0} : node_span(c->src, name);
		emit(c, name, PK_FUNC, PA_DEF, (Str){0});
		// the return type is written at file scope; only the declarator and
		// body belong to the function
		TSNode ty = field(n, S("type"));
		u32 count = ts_node_named_child_count(n);
		for (u32 i = 0; i < count; ++i) {
			TSNode ch = ts_node_named_child(n, i);
			walk(c, ch, name, ch.id == ty.id ? scope : fname);
		}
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
					(fn || ext) ? PA_DECL : PA_DEF, scope);
				walk(c, ch, name, scope);
			} else {
				walk(c, ch, skip, scope);
			}
		}
		return;
	}
	if (type_is(n, S("field_declaration"))) {
		TSNode name = decl_name(field(n, S("declarator")));
		emit(c, name, PK_FIELD, PA_DEF, scope);
		walk_children(c, n, name, scope);
		return;
	}
	if (type_is(n, S("parameter_declaration"))) {
		TSNode name = decl_name(field(n, S("declarator")));
		emit(c, name, PK_PARAM, PA_DEF, scope);
		walk_children(c, n, name, scope);
		return;
	}
	if (type_is(n, S("type_definition"))) {
		TSNode name = decl_name(field(n, S("declarator")));
		Str tname = ts_node_is_null(name) ? (Str){0} : node_span(c->src, name);
		emit(c, name, PK_TYPE, PA_DEF, scope);
		// an anonymous struct or union takes the typedef name as its fields'
		// scope; a named tag wins inside the specifier case below
		TSNode ty = field(n, S("type"));
		bool anon = !ts_node_is_null(ty) &&
			(type_is(ty, S("struct_specifier")) || type_is(ty, S("union_specifier"))) &&
			ts_node_is_null(field(ty, S("name")));
		u32 count = ts_node_named_child_count(n);
		for (u32 i = 0; i < count; ++i) {
			TSNode ch = ts_node_named_child(n, i);
			if (anon && ch.id == ty.id) {
				walk_children(c, ch, (TSNode){0}, tname);
			} else {
				walk(c, ch, name, scope);
			}
		}
		return;
	}
	if (type_is(n, S("struct_specifier")) || type_is(n, S("union_specifier"))) {
		TSNode body = field(n, S("body"));
		TSNode name = field(n, S("name"));
		// an anonymous body keeps the enclosing scope: a local struct's
		// fields are the function's, a nested union's are the outer tag's
		Str tag = ts_node_is_null(name) ? scope : node_span(c->src, name);
		// a bare tag mention (`struct S *p;`) is a declaration, a written-out
		// body is the definition; the tag itself keeps the enclosing scope
		emit(c, name, PK_TYPE, ts_node_is_null(body) ? PA_DECL : PA_DEF, scope);
		walk_children(c, n, name, tag);
		return;
	}
	if (type_is(n, S("enum_specifier"))) {
		TSNode body = field(n, S("body"));
		TSNode name = field(n, S("name"));
		emit(c, name, PK_TYPE, ts_node_is_null(body) ? PA_DECL : PA_DEF, scope);
		walk_children(c, n, name, scope);
		return;
	}
	if (type_is(n, S("enumerator"))) {
		TSNode name = field(n, S("name"));
		emit(c, name, PK_ENUM, PA_DEF, scope);
		walk_children(c, n, name, scope);
		return;
	}
	if (type_is(n, S("preproc_def")) || type_is(n, S("preproc_function_def"))) {
		TSNode name = field(n, S("name"));
		emit(c, name, PK_MACRO, PA_DEF, scope);
		walk_children(c, n, name, scope);
		return;
	}
	if (type_is(n, S("call_expression"))) {
		TSNode fn = field(n, S("function"));
		handle_call(c, fn, scope);
		walk_children(c, n, fn, scope);
		return;
	}
	if (type_is(n, S("assignment_expression"))) {
		TSNode left = field(n, S("left"));
		handle_assign(c, left, scope);
		walk_children(c, n, left, scope);
		return;
	}
	if (type_is(n, S("update_expression"))) {
		TSNode arg = field(n, S("argument"));
		handle_assign(c, arg, scope);
		walk_children(c, n, arg, scope);
		return;
	}
	if (type_is(n, S("field_expression"))) {
		TSNode arg = field(n, S("argument"));
		emit(c, field(n, S("field")), PK_FIELD, PA_USE, scope);
		if (!ts_node_is_null(arg)) {
			walk(c, arg, skip, scope);
		}
		return;
	}
	if (type_is(n, S("identifier")) || type_is(n, S("type_identifier")) ||
	    type_is(n, S("field_identifier"))) {
		emit(c, n, PK_NAME, PA_USE, scope);
		return;
	}
	walk_children(c, n, skip, scope);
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
		if (r->scope >= 0) {
			ASSERT(CAST(Size, r->scope) < n);
			r->scope = CAST(i32, strs_bsearch(uniq, nu, c->names.data[r->scope]));
			ASSERT(r->scope >= 0);
		}
	}
	ret.names = uniq;
	ret.nnames = nu;
	ret.recs = c->recs.data;
	ret.nrecs = c->recs.len;
	return ret;
}

//// entry

// resolve (os_symbol) and ABI-validate the grammars parse_source extracts,
// among those present in `files` (via EXTS/lang_of); fills the caller's
// zeroed `langs` table at each loaded language's enum slot. runs before any
// parallel parse stage: the table is read-only after
static OsError
parse_init_langs(Os *os, Arena *a, StrVec files, GrammarFn **langs)
{
	bool needed[LANG_COUNT] = {0};
	for (Size i = 0; i < files.len; ++i) {
		u8 lang = lang_of(files.data[i]);
		if (lang < LANG_COUNT) {
			needed[lang] = true;
		}
	}
	for (Size lang = 0; lang < LANG_COUNT; ++lang) {
		if (!needed[lang] || LANG_LIBS[lang].lib.s == NULL) {
			continue;
		}
		OsSymbol s = os_symbol(os, a, LANG_LIBS[lang].lib, LANG_LIBS[lang].symbol);
		if (!err_ok(s.err)) {
			return s.err;
		}
		GrammarFn *fn = (GrammarFn *)s.sym;
		TSParser *probe = ts_parser_new();
		if (probe == NULL) {
			return err_fail(S("cannot create parser"));
		}
		const TSLanguage *grammar = fn(); // set_language accepts a NULL language
		if (grammar == NULL || !ts_parser_set_language(probe, grammar)) {
			ts_parser_delete(probe);
			return err_fail(S("incompatible grammar"));
		}
		ts_parser_delete(probe);
		langs[lang] = fn;
	}
	return (OsError){0};
}

static Parsed
parse_source(GrammarFn *langs[], Arena *a, Str rel, Str src)
{
	Parsed none = {0};
	// C++ is selected above but its extraction rules are not written yet;
	// anything else is not a language we speak. Both index as empty.
	if (lang_of(rel) != LANG_C || langs[LANG_C] == NULL) {
		return none;
	}
	TSParser *parser = ts_parser_new();
	if (parser == NULL) {
		return none;
	}
	if (!ts_parser_set_language(parser, langs[LANG_C]())) {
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
	walk(&c, ts_tree_root_node(tree), (TSNode){0}, (Str){0});

	ts_tree_delete(tree);
	ts_parser_delete(parser);
	return parsed_finish(&c);
}
