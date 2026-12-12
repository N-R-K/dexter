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
	[LANG_C]   = { S("libtree-sitter-c"), S("tree_sitter_c") },
	[LANG_CPP] = { S("libtree-sitter-cpp"), S("tree_sitter_cpp") },
};

typedef struct {
	Arena  *a;
	Str     src;
	NameBag names; // one entry per record while building, deduped at the end
	RecBag  recs;
	// the walk emits one scope's records contiguously, so the last pushed
	// scope stands for the run; {NULL, 0} never equals a non-empty scope
	Str     last_scope;
	i32     last_scope_idx;
} ParseCtx;

typedef struct { i32 loaded; OsError err[LANG_COUNT]; } InitLangsRes;

static u8     lang_of(Str rel);
static Str    node_span(Str src, TSNode n);
static bool   type_is(TSNode n, Str t);
static TSNode field(TSNode n, Str name);
static bool   node_has_error(TSNode n);
static TSNode qual_tail(TSNode n);
static TSNode decl_name(TSNode d);
static TSNode decl_qualified(TSNode d);
static bool   declarator_is_function(TSNode d);
static bool   declarator_is_method(TSNode d);
static Str    operator_cast_name(ParseCtx *c, TSNode n);
static void   emit(ParseCtx *c, TSNode n, u8 kind, u8 attr, Str scope);
static void   emit_named(ParseCtx *c, Str name, TSNode colnode, u8 kind, u8 attr, Str scope);
static void   emit_both(ParseCtx *c, TSNode tail, TSNode qual, u8 kind, u8 attr, Str scope);
static void   walk(ParseCtx *c, TSNode n, TSNode skip, Str scope);
static void   walk_children(ParseCtx *c, TSNode n, TSNode skip, Str scope);
static void   handle_call(ParseCtx *c, TSNode fn, Str scope);
static void   walk_targs(ParseCtx *c, TSNode n, Str scope);
static void   handle_assign(ParseCtx *c, TSNode n, Str scope);
static bool   declaration_extern(ParseCtx *c, TSNode n);
static Parsed parsed_finish(ParseCtx *c);
static InitLangsRes parse_init_langs(Os *os, Arena *a, StrVec files, GrammarFn **langs);

//// helpers

static u8
lang_of(Str rel)
{
	// .h defaults to C (see docs/PLAN.md)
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
	Size beg = CAST(Size, ts_node_start_byte(n));
	Size end = CAST(Size, ts_node_end_byte(n));
	if (end < beg) {
		return (Str){0};
	}
	Size len = end - beg;
	if (beg + len > src.len) {
		return (Str){0};
	}
	return str_grab(str_shave(src, beg, STR_HEAD), len, STR_HEAD);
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

// a qualified name the grammar misparsed (`Widget::operator bool`) carries an
// ERROR below it; such names extract nothing rather than a wrong half
static bool
node_has_error(TSNode n)
{
	if (ts_node_is_null(n)) {
		return false;
	}
	if (type_is(n, S("ERROR"))) {
		return true;
	}
	Size count = CAST(Size, ts_node_named_child_count(n));
	for (Size i = 0; i < count; ++i) {
		if (node_has_error(ts_node_named_child(n, CAST(u32, i)))) {
			return true;
		}
	}
	return false;
}

// the innermost name of a qualified_identifier chain, descending `name`
// (and through a template instantiation to its bare name)
static TSNode
qual_tail(TSNode n)
{
	TSNode cur = n;
	while (!ts_node_is_null(cur) &&
	       (type_is(cur, S("qualified_identifier")) ||
		type_is(cur, S("template_function")) ||
		type_is(cur, S("template_type")))) {
		cur = field(cur, S("name"));
	}
	return cur;
}

// the identifier a declarator declares, through pointers, arrays, parentheses
// and a trailing function part; a qualified_identifier descends through its
// `name` field to the tail, and one carrying an ERROR declares nothing
static TSNode
decl_name(TSNode d)
{
	TSNode cur = d;
	while (!ts_node_is_null(cur)) {
		if (type_is(cur, S("identifier")) || type_is(cur, S("type_identifier")) ||
		    type_is(cur, S("field_identifier")) ||
		    type_is(cur, S("destructor_name")) || type_is(cur, S("operator_name")) ||
		    type_is(cur, S("operator_cast"))) {
			return cur;
		}
		TSNode next = (TSNode){0};
		if (type_is(cur, S("qualified_identifier"))) {
			if (node_has_error(cur)) {
				return (TSNode){0};
			}
			next = field(cur, S("name"));
		} else {
			next = field(cur, S("declarator"));
			if (ts_node_is_null(next)) {
				next = ts_node_named_child(cur, 0);
			}
		}
		if (ts_node_is_null(next) || next.id == cur.id) {
			break;
		}
		cur = next;
	}
	return (TSNode){0};
}

// the outermost qualified_identifier on a declarator chain, empty when the
// declared name is unqualified (or the qualified one carries an ERROR)
static TSNode
decl_qualified(TSNode d)
{
	TSNode cur = d;
	while (!ts_node_is_null(cur)) {
		if (type_is(cur, S("qualified_identifier"))) {
			return node_has_error(cur) ? (TSNode){0} : cur;
		}
		if (type_is(cur, S("identifier")) || type_is(cur, S("type_identifier")) ||
		    type_is(cur, S("field_identifier")) ||
		    type_is(cur, S("destructor_name")) || type_is(cur, S("operator_name"))) {
			return (TSNode){0};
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

// an in-class member function: some function_declarator on the chain has a
// field name or operator as its own declarator. A fn-pointer field
// (`void (*fp)(int)`) has none — its name sits under a parenthesized
// declarator with no function part of its own — while a method returning
// a function pointer (`void (*make())(int)`) has one inside the parens
static bool
declarator_is_method(TSNode d)
{
	TSNode cur = d;
	while (!ts_node_is_null(cur)) {
		if (type_is(cur, S("function_declarator"))) {
			TSNode inner = field(cur, S("declarator"));
			if (!ts_node_is_null(inner) &&
			    (type_is(inner, S("field_identifier")) ||
			     type_is(inner, S("operator_name")))) {
				return true;
			}
			cur = inner;
			continue;
		}
		if (type_is(cur, S("parenthesized_declarator"))) {
			cur = ts_node_named_child(cur, 0);
			continue;
		}
		TSNode next = field(cur, S("declarator"));
		if (ts_node_is_null(next)) {
			break;
		}
		cur = next;
	}
	return false;
}

static Str
str_rtrim_ws(Str s)
{
	while (s.len > 0) {
		Str last = str_grab(s, 1, STR_TAIL);
		if (!str_eq(last, S(" ")) && !str_eq(last, S("\t")) &&
		    !str_eq(last, S("\n")) && !str_eq(last, S("\r"))) {
			break;
		}
		s = str_grab(s, s.len - 1, STR_HEAD);
	}
	return s;
}

// an operator_cast node's span covers the conversion's declarator too
// (`operator bool() const`): the name ends where its declarator begins
static Str
operator_cast_name(ParseCtx *c, TSNode n)
{
	Str span = node_span(c->src, n);
	TSNode decl = field(n, S("declarator"));
	Size cut;
	if (!ts_node_is_null(decl)) {
		cut = CAST(Size, ts_node_start_byte(decl) - ts_node_start_byte(n));
	} else {
		cut = str_index(span, '(', 0x0);
	}
	if (cut < 0 || cut > span.len) {
		cut = span.len;
	}
	return str_rtrim_ws(str_grab(span, cut, STR_HEAD));
}

// one record per named occurrence; a definition's own name node is passed down
// as `skip` so the walk does not reach it again as a plain use. an empty scope
// is no scope (-1); a named one is interned in the same table as record names.
// `colnode` supplies the position: a qualified name's full record sits on its
// tail's column, so `def draw` and `def Widget::draw` land in the same place
static void
emit_named(ParseCtx *c, Str name, TSNode colnode, u8 kind, u8 attr, Str scope)
{
	if (ts_node_is_null(colnode) || name.len <= 0) {
		return;
	}
	TSPoint p = ts_node_start_point(colnode);
	i32 idx = CAST(i32, c->names.len);
	NameEnt ne = { name.s, CAST(i32, name.len), idx };
	*bag_push(&c->names, c->a) = ne;
	i32 sidx = -1;
	if (scope.s != NULL && scope.len > 0) {
		if (str_eq(scope, c->last_scope)) {
			sidx = c->last_scope_idx;
		} else {
			sidx = CAST(i32, c->names.len);
			NameEnt se = { scope.s, CAST(i32, scope.len), sidx };
			*bag_push(&c->names, c->a) = se;
			c->last_scope = scope;
			c->last_scope_idx = sidx;
		}
	}
	Rec *r = bag_push(&c->recs, c->a);
	r->name = idx;
	r->scope = sidx;
	r->line = CAST(i32, CAST(Size, p.row) + 1); // tree-sitter points are 0-based
	r->col = CAST(u16, MIN((u64)p.column + 1, (u64)MAXOF(u16)));
	r->kind = kind;
	r->attr = attr;
}

static void
emit(ParseCtx *c, TSNode n, u8 kind, u8 attr, Str scope)
{
	if (ts_node_is_null(n)) {
		return;
	}
	emit_named(c, node_span(c->src, n), n, kind, attr, scope);
}

// a qualified occurrence records both spellings at the one site: the tail
// (`draw`) and the whole qualified name (`Widget::draw`). A conversion
// operator's span runs past its name (`operator bool() const`), so both
// spellings are cut where the tail's own name ends
static void
emit_both(ParseCtx *c, TSNode tail, TSNode qual, u8 kind, u8 attr, Str scope)
{
	if (ts_node_is_null(tail)) {
		return;
	}
	bool cast = type_is(tail, S("operator_cast"));
	Str tname = cast ? operator_cast_name(c, tail) : node_span(c->src, tail);
	emit_named(c, tname, tail, kind, attr, scope);
	if (!ts_node_is_null(qual) && qual.id != tail.id) {
		Str qname = node_span(c->src, qual);
		if (cast) {
			Size cut = qname.len - node_span(c->src, tail).len + tname.len;
			qname = str_rtrim_ws(str_grab(qname, cut, STR_HEAD));
		}
		emit_named(c, qname, tail, kind, attr, scope);
	}
}

static void
walk_children(ParseCtx *c, TSNode n, TSNode skip, Str scope)
{
	Size count = CAST(Size, ts_node_named_child_count(n));
	for (Size i = 0; i < count; ++i) {
		walk(c, ts_node_named_child(n, CAST(u32, i)), skip, scope);
	}
}

// uses inside template argument lists under `n` (a qualified name's scope
// and tail are otherwise unwalked): `std::vector<Widget>` still uses Widget
static void
walk_targs(ParseCtx *c, TSNode n, Str scope)
{
	if (ts_node_is_null(n)) {
		return;
	}
	if (type_is(n, S("template_argument_list"))) {
		walk_children(c, n, (TSNode){0}, scope);
		return;
	}
	Size count = CAST(Size, ts_node_named_child_count(n));
	for (Size i = 0; i < count; ++i) {
		walk_targs(c, ts_node_named_child(n, CAST(u32, i)), scope);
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
	} else if (type_is(fn, S("qualified_identifier"))) {
		if (node_has_error(fn)) {
			return;
		}
		emit_both(c, qual_tail(fn), fn, PK_FUNC, PA_CALL, scope);
		walk_targs(c, fn, scope);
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
	Size count = CAST(Size, ts_node_child_count(n));
	for (Size i = 0; i < count; ++i) {
		TSNode ch = ts_node_child(n, CAST(u32, i));
		if (type_is(ch, S("storage_class_specifier")) &&
		    str_eq(node_span(c->src, ch), S("extern"))) {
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
		TSNode decl = field(n, S("declarator"));
		TSNode name = decl_name(decl);
		Str fname = ts_node_is_null(name) ? (Str){0} : node_span(c->src, name);
		// a conversion operator's name is its trimmed head, body scope too;
		// emit_both cuts the recorded names the same way
		if (!ts_node_is_null(name) && type_is(name, S("operator_cast"))) {
			fname = operator_cast_name(c, name);
		}
		emit_both(c, name, decl_qualified(decl), PK_FUNC, PA_DEF, (Str){0});
		// the return type is written at file scope; only the declarator and
		// body belong to the function
		TSNode ty = field(n, S("type"));
		Size count = CAST(Size, ts_node_named_child_count(n));
		for (Size i = 0; i < count; ++i) {
			TSNode ch = ts_node_named_child(n, CAST(u32, i));
			walk(c, ch, name, ch.id == ty.id ? scope : fname);
		}
		return;
	}
	if (type_is(n, S("declaration"))) {
		// every declarator declares something; a function declarator without a
		// body is a prototype, and an extern variable is a declaration too
		bool ext = declaration_extern(c, n);
		Size count = CAST(Size, ts_node_child_count(n));
		for (Size i = 0; i < count; ++i) {
			TSNode ch = ts_node_child(n, CAST(u32, i));
			const char *fname = ts_node_field_name_for_child(n, CAST(u32, i));
			if (fname != NULL && str_eq(str_from_cstr(fname), S("declarator"))) {
				if (type_is(ch, S("operator_cast"))) {
					emit_named(c, operator_cast_name(c, ch), ch,
						PK_FUNC, PA_DECL, scope);
					walk(c, ch, (TSNode){0}, scope);
				} else {
					TSNode name = decl_name(ch);
					bool fn = declarator_is_function(ch);
					emit_both(c, name, decl_qualified(ch),
						fn ? PK_FUNC : PK_VAR,
						(fn || ext) ? PA_DECL : PA_DEF, scope);
					walk(c, ch, name, scope);
				}
			} else {
				walk(c, ch, skip, scope);
			}
		}
		return;
	}
	if (type_is(n, S("field_declaration"))) {
		TSNode decl = field(n, S("declarator"));
		TSNode name = decl_name(decl);
		bool method = declarator_is_method(decl);
		emit(c, name, method ? PK_FUNC : PK_FIELD,
			method ? PA_DECL : PA_DEF, scope);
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
		// an anonymous struct, union or class takes the typedef name as its
		// fields' scope; a named tag wins inside the specifier case below
		TSNode ty = field(n, S("type"));
		bool anon = !ts_node_is_null(ty) &&
			(type_is(ty, S("struct_specifier")) ||
			 type_is(ty, S("union_specifier")) ||
			 type_is(ty, S("class_specifier"))) &&
			ts_node_is_null(field(ty, S("name")));
		Size count = CAST(Size, ts_node_named_child_count(n));
		for (Size i = 0; i < count; ++i) {
			TSNode ch = ts_node_named_child(n, CAST(u32, i));
			if (anon && ch.id == ty.id) {
				walk_children(c, ch, (TSNode){0}, tname);
			} else {
				walk(c, ch, name, scope);
			}
		}
		return;
	}
	if (type_is(n, S("alias_declaration"))) {
		TSNode name = field(n, S("name"));
		emit(c, name, PK_TYPE, PA_DEF, scope);
		walk_children(c, n, name, scope);
		return;
	}
	if (type_is(n, S("struct_specifier")) || type_is(n, S("union_specifier")) ||
	    type_is(n, S("class_specifier"))) {
		TSNode body = field(n, S("body"));
		TSNode name = field(n, S("name"));
		// an explicit specialization (`class Box<double>`) takes its
		// template's name, so `def Box` finds every specialization
		if (!ts_node_is_null(name) && type_is(name, S("template_type"))) {
			name = field(name, S("name"));
		}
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
	if (type_is(n, S("template_parameter_list"))) {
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
	if (type_is(n, S("qualified_identifier"))) {
		TSNode tail = qual_tail(n);
		// a definition site already recorded this tail (decl_name's node)
		if (node_has_error(n) || (!ts_node_is_null(skip) && tail.id == skip.id)) {
			return;
		}
		emit_both(c, tail, n, PK_NAME, PA_USE, scope);
		walk_targs(c, n, scope);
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
// remaps it, so names come out sorted and unique here. sorting the building
// bag by text destroys the raw order the records index into, so each entry
// carries its raw slot (`orig`) and the walk below records raw -> unique in
// a bag of i32 while collecting the survivors into the finished StrBag.
// names slice the source and must be consumed before its arena is rewound;
// the sole consumer, segment_write, runs in this same per-file pass
static Parsed
parsed_finish(ParseCtx *c)
{
	Parsed ret = {0};
	Size n = c->names.len;
	if (n == 0) {
		return ret;
	}
	sort_nameent(&c->names);
	I32Bag perm = {0};
	for (Size i = 0; i < n; ++i) {
		*bag_push(&perm, c->a) = 0;
	}
	StrBag uniq = {0};
	Str prev = {0};
	bool have_prev = false;
	Size u = 0;
	for (Size i = 0; i < n; ++i) {
		NameEnt e = *bag_at(&c->names, i);
		Str text = { e.s, e.len };
		if (!have_prev || !str_eq(text, prev)) {
			Str *slot = bag_push(&uniq, c->a);
			*slot = text;
			prev = text;
			have_prev = true;
			++u;
		}
		i32 *dst = bag_at(&perm, e.orig);
		*dst = CAST(i32, u - 1);
	}
	for (Size i = 0; i < c->recs.len; ++i) {
		Rec *r = bag_at(&c->recs, i);
		ASSERT(r->name >= 0 && CAST(Size, r->name) < n);
		i32 rank = *bag_at(&perm, CAST(Size, r->name));
		r->name = rank;
		if (r->scope >= 0) {
			ASSERT(CAST(Size, r->scope) < n);
			r->scope = *bag_at(&perm, CAST(Size, r->scope));
		}
	}
	ret.names = uniq; // len = unique count
	ret.recs = c->recs;
	return ret;
}

//// entry

// resolve (os_symbol) and ABI-validate the grammars parse_source extracts,
// among those present in `files` (via EXTS/lang_of); fills the caller's
// zeroed `langs` table at each loaded language's enum slot. runs before any
// parallel parse stage: the table is read-only after
static InitLangsRes
parse_init_langs(Os *os, Arena *a, StrVec files, GrammarFn **langs)
{
	InitLangsRes ret = {0};
	bool needed[LANG_COUNT] = {0};
	for (Size i = 0; i < files.len; ++i) {
		u8 lang = lang_of(files.data[i]);
		if (lang < LANG_COUNT) {
			needed[lang] = true;
		}
	}
	// a language whose grammar will not load is skipped, not fatal: the
	// caller reports it and drops that language's files from the index
	for (Size lang = 0; lang < LANG_COUNT; ++lang) {
		if (!needed[lang] || LANG_LIBS[lang].lib.s == NULL) {
			continue;
		}
		OsSymbol s = os_symbol(os, a, LANG_LIBS[lang].lib, LANG_LIBS[lang].symbol);
		if (!err_ok(s.err)) {
			ret.err[lang] = s.err;
			continue;
		}
		GrammarFn *fn = (GrammarFn *)s.sym;
		TSParser *probe = ts_parser_new();
		if (probe == NULL) {
			ret.err[lang] = err_fail(S("cannot create parser"));
			continue;
		}
		const TSLanguage *grammar = fn(); // set_language accepts a NULL language
		if (grammar == NULL || !ts_parser_set_language(probe, grammar)) {
			ts_parser_delete(probe);
			ret.err[lang] = err_fail(S("incompatible grammar"));
			continue;
		}
		ts_parser_delete(probe);
		langs[lang] = fn;
		ret.loaded |= (i32)1 << lang;
	}
	return ret;
}

static Parsed
parse_source(GrammarFn *langs[], Arena *a, Str rel, Str src)
{
	Parsed none = {0};
	// callers bound src via read_source_file; the i32 offsets/lines below need it
	ASSERT(src.len <= MAXOF(i32));
	// an unspoken language, or one whose grammar failed to load, indexes empty
	u8 lang = lang_of(rel);
	if (lang == LANG_NONE || langs[lang] == NULL) {
		return none;
	}
	TSParser *parser = ts_parser_new();
	if (parser == NULL) {
		return none;
	}
	if (!ts_parser_set_language(parser, langs[lang]())) {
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
