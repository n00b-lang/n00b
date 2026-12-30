#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE 1

#include "preprocessor.h"
#include "compiler_embed.h"
#include "compiler_tu.h"
#include "compiler_lower.h"
#include "diagnostics.h"
#include <stdarg.h>

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ir/interval.h"
#include "lib/alloc.h"
#include "lib/buffer.h"
#include "diag/diagnostics.h"
#include "lib/list.h"
#include "lib/os.h"
#include "lib/tree.h"
#include "parse/annot_walk.h"
#include "parse/rewrite.h"
#include "parse/token.h"
#include "parse/tree_util.h"
#include "parse/tree_visit.h"
#include "unicode/encoding.h"

typedef enum {
    PP_INVALID,
    PP_BOOL,
    PP_INT,
    PP_FLOAT,
    PP_STRING,
    PP_ANY,
} pp_kind_t;

typedef enum {
    PP_STYLE_FUNCTION,
    PP_STYLE_OR,
    PP_STYLE_AND,
    PP_STYLE_NOT,
    PP_STYLE_NIL,
    PP_STYLE_ELIF,
    PP_STYLE_BLOCK,
    PP_STYLE_RECORD,
    PP_STYLE_RETURN,
    PP_STYLE_BOOL,
    PP_STYLE_CASE_DEFAULT,
    PP_STYLE_KEYWORD_SEPARATOR,
    PP_STYLE_RANGE_OPEN,
    PP_STYLE_RANGE_CLOSED,
    PP_STYLE_SET_COUNT,
} pp_style_set_t;

typedef struct {
    pp_style_set_t set;
    core_string_t preference;
    core_string_t spelling;
    core_string_t concept;
    bool preferred;
} pp_spelling_info_t;

#define S(literal) CORE_STRING_STATIC(literal)
static const pp_spelling_info_t pp_spellings[PP_SPELL_COUNT] = {
    [PP_SPELL_FUNC]         = {PP_STYLE_FUNCTION, S("function"), S("func"), S("function declarations"), true},
    [PP_SPELL_FN]           = {PP_STYLE_FUNCTION, S("function"), S("fn"), S("function declarations"), false},
    [PP_SPELL_FUNCTION]     = {PP_STYLE_FUNCTION, S("function"), S("function"), S("function declarations"), false},
    [PP_SPELL_OR]           = {PP_STYLE_OR, S("or"), S("or"), S("logical or"), true},
    [PP_SPELL_PIPE_PIPE]    = {PP_STYLE_OR, S("or"), S("||"), S("logical or"), false},
    [PP_SPELL_AND]          = {PP_STYLE_AND, S("and"), S("and"), S("logical and"), true},
    [PP_SPELL_AMP_AMP]      = {PP_STYLE_AND, S("and"), S("&&"), S("logical and"), false},
    [PP_SPELL_BANG]         = {PP_STYLE_NOT, S("not"), S("!"), S("logical negation"), true},
    [PP_SPELL_NOT]          = {PP_STYLE_NOT, S("not"), S("not"), S("logical negation"), false},
    [PP_SPELL_NIL]          = {PP_STYLE_NIL, S("nil"), S("nil"), S("the nil value"), true},
    [PP_SPELL_NULL]         = {PP_STYLE_NIL, S("nil"), S("null"), S("the nil value"), false},
    [PP_SPELL_PY_NONE]      = {PP_STYLE_NIL, S("nil"), S("None"), S("the nil value"), false},
    [PP_SPELL_ELIF]         = {PP_STYLE_ELIF, S("else-if"), S("elif"), S("else-if clauses"), true},
    [PP_SPELL_ELSEIF]       = {PP_STYLE_ELIF, S("else-if"), S("elseif"), S("else-if clauses"), false},
    [PP_SPELL_ELSE_IF]      = {PP_STYLE_ELIF, S("else-if"), S("else if"), S("else-if clauses"), false},
    [PP_SPELL_BRACES]       = {PP_STYLE_BLOCK, S("block"), S("{}"), S("blocks"), true},
    [PP_SPELL_INDENT]       = {PP_STYLE_BLOCK, S("block"), S(":"), S("blocks"), false},
    [PP_SPELL_RECORD]       = {PP_STYLE_RECORD, S("record"), S("record"), S("record declarations"), true},
    [PP_SPELL_STRUCT]       = {PP_STYLE_RECORD, S("record"), S("struct"), S("record declarations"), false},
    [PP_SPELL_ARROW]        = {PP_STYLE_RETURN, S("return-type"), S("->"), S("function return types"), true},
    [PP_SPELL_RETURN_COLON] = {PP_STYLE_RETURN, S("return-type"), S("return:"), S("function return types"), false},
    [PP_SPELL_TRUE]         = {PP_STYLE_BOOL, S("bool"), S("true"), S("boolean literals"), true},
    [PP_SPELL_PY_TRUE]      = {PP_STYLE_BOOL, S("bool"), S("True"), S("boolean literals"), false},
    [PP_SPELL_CASE_ELSE]    = {PP_STYLE_CASE_DEFAULT, S("case-default"), S("else"), S("default cases"), true},
    [PP_SPELL_CASE_DEFAULT] = {PP_STYLE_CASE_DEFAULT, S("case-default"), S("default"), S("default cases"), false},
    [PP_SPELL_KW_SEPARATOR] = {PP_STYLE_KEYWORD_SEPARATOR, S("keyword-parameters"), S("**"), S("keyword parameter separators"), true},
    [PP_SPELL_KW_OMITTED]   = {PP_STYLE_KEYWORD_SEPARATOR, S("keyword-parameters"), S("none"), S("keyword parameter separators"), false},
    [PP_SPELL_RANGE_DOTS]   = {PP_STYLE_RANGE_OPEN, S("range"), S(".."), S("half-open ranges"), true},
    [PP_SPELL_RANGE_UNTIL_DOTS] = {PP_STYLE_RANGE_OPEN, S("range"), S("..<"), S("half-open ranges"), false},
    [PP_SPELL_RANGE_COLON]  = {PP_STYLE_RANGE_OPEN, S("range"), S(":"), S("half-open ranges"), false},
    [PP_SPELL_RANGE_DOT_EQ] = {PP_STYLE_RANGE_CLOSED, S("range"), S("..="), S("closed ranges"), true},
    [PP_SPELL_RANGE_TO]     = {PP_STYLE_RANGE_CLOSED, S("range"), S("to"), S("closed ranges"), false},
};
#undef S

typedef struct {
    pp_kind_t kind;
    union {
        bool boolean;
        __int128 integer;
        double real;
        core_string_t string;
    } as;
} pp_value_t;

typedef struct {
    core_string_t name;
    core_string_t module;
    parse_tree_t *declaration;
    pp_value_t value;
    bool eligible;
} pp_binding_t;
core_list_decl(pp_binding_t);

typedef enum {
    PP_MODULE_VISITING,
    PP_MODULE_DONE,
} pp_module_visit_t;

typedef struct {
    core_translation_unit_t *unit;
    parse_tree_t *tree;
    pp_module_visit_t visit;
    bool cyclic;
    bool succeeded;
} pp_module_t;
core_list_decl(pp_module_t);
core_list_decl(size_t);

typedef struct {
    parse_tree_t *parent;
    parse_tree_t *statement;
} pp_deferred_stmt_t;
core_list_decl(pp_deferred_stmt_t);

typedef enum {
    PP_OP_NONE,
    PP_OP_ADD,
    PP_OP_MULTIPLY,
    PP_OP_DIVIDE,
    PP_OP_REMAINDER,
    PP_OP_BIT_AND,
    PP_OP_BIT_OR,
    PP_OP_BIT_XOR,
    PP_OP_SHIFT,
    PP_OP_COMPARE,
    PP_OP_AND,
    PP_OP_OR,
    PP_OP_BINARY_COUNT,
    PP_OP_NOT = PP_OP_BINARY_COUNT,
    PP_OP_PREFIX,
    PP_OP_PAREN,
    PP_OP_WORD,
    PP_OP_SYMBOL,
    PP_FORMALS,
    PP_POSITIONAL_PARAM,
    PP_VARARGS_PARAM,
    PP_KEYWORD_PARAM,
} pp_class_t;

static const struct {
    core_string_t name;
    pp_class_t op;
} classified_nonterms[] = {
    {CORE_STRING_STATIC("plus-op"), PP_OP_ADD},
    {CORE_STRING_STATIC("minus-op"), PP_OP_ADD},
    {CORE_STRING_STATIC("multiply-op"), PP_OP_MULTIPLY},
    {CORE_STRING_STATIC("divide-op"), PP_OP_DIVIDE},
    {CORE_STRING_STATIC("remainder-op"), PP_OP_REMAINDER},
    {CORE_STRING_STATIC("amp-op"), PP_OP_BIT_AND},
    {CORE_STRING_STATIC("pipe-op"), PP_OP_BIT_OR},
    {CORE_STRING_STATIC("xor-op"), PP_OP_BIT_XOR},
    {CORE_STRING_STATIC("left-shift-op"), PP_OP_SHIFT},
    {CORE_STRING_STATIC("right-shift-op"), PP_OP_SHIFT},
    {CORE_STRING_STATIC("equality-op"), PP_OP_COMPARE},
    {CORE_STRING_STATIC("compare-op"), PP_OP_COMPARE},
    {CORE_STRING_STATIC("and-op"), PP_OP_AND},
    {CORE_STRING_STATIC("or-op"), PP_OP_OR},
    {CORE_STRING_STATIC("not-op"), PP_OP_NOT},
    {CORE_STRING_STATIC("unary-expr"), PP_OP_PREFIX},
    {CORE_STRING_STATIC("tuple-or-paren"), PP_OP_PAREN},
    {CORE_STRING_STATIC("formals"), PP_FORMALS},
    {CORE_STRING_STATIC("trait-formals"), PP_FORMALS},
    {CORE_STRING_STATIC("pos-param"), PP_POSITIONAL_PARAM},
    {CORE_STRING_STATIC("vargs-param"), PP_VARARGS_PARAM},
    {CORE_STRING_STATIC("default-param"), PP_KEYWORD_PARAM},
};

#define PP_CLASSIFIED_NONTERMS \
    (sizeof(classified_nonterms) / sizeof(classified_nonterms[0]))

typedef struct {
    parse_grammar_t *grammar;
    parse_grammar_t *class_grammar;
    parse_nonterm_t *classes[PP_CLASSIFIED_NONTERMS];
    core_translation_unit_t *unit;
    core_list_t(pp_binding_t) bindings;
    core_list_t(core_string_t) owned_strings;
    core_list_t(pp_module_t) modules;
    core_list_t(size_t) module_stack;
    const n00bb_preprocessor_options_t *options;
    bool cycle_warning_emitted;
    bool type_only;
    struct tm utc_time;
    bool time_initialized;
    bool failed;
    bool debug_validated;
} pp_context_t;

struct n00bb_preprocessor_t {
    pp_context_t context;
};

static void
pp_error(pp_context_t *ctx, parse_tree_t *at, n00bb_diag_t id,
         n00bb_text_t text, n00bb_args_t args);
static void pp_internal(pp_context_t *ctx, parse_tree_t *at,
                        const char *what);
static core_string_t node_text(pp_context_t *ctx, parse_tree_t *node);
static void pp_warn_cycle_dependency(pp_context_t *ctx,
                                    parse_tree_t *at,
                                    core_string_t module);
bool n00bb_preprocessor_builtin_name(core_string_t name);
static bool validate_expr_forms(pp_context_t *ctx, parse_tree_t *node);
static bool process_embed_invocation(pp_context_t *ctx, parse_tree_t *node,
                                     bool raw);
static bool evaluate_when_condition(pp_context_t *ctx,
                                    parse_tree_t *condition,
                                    bool *selected);
static core_string_t builtin_name(pp_context_t *ctx, parse_tree_t *node);
static bool process_module(pp_context_t *ctx, core_translation_unit_t *unit,
                           parse_tree_t *tree);
static pp_spelling_t style_spelling(pp_context_t *ctx, parse_tree_t *node);

static core_string_t
own_string(pp_context_t *ctx, core_string_t value)
{
    if (value.data) core_list_push(ctx->owned_strings, value);
    return value;
}

static int
hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool
decode_quoted_literal(core_string_t raw, char quote, core_buffer_t *buffer)
{
    if (!buffer || !raw.data || raw.u8_bytes < 2 || raw.data[0] != quote
        || raw.data[raw.u8_bytes - 1] != quote) return false;
    for (size_t i = 1; i + 1 < raw.u8_bytes; i++) {
        unsigned char c = raw.data[i];
        if (c != '\\') {
            core_buffer_putc(buffer, (char)c);
            continue;
        }
        if (++i + 1 >= raw.u8_bytes) goto invalid;
        c = raw.data[i];
        switch (c) {
        case 'a': core_buffer_putc(buffer, '\a'); break;
        case 'b': core_buffer_putc(buffer, '\b'); break;
        case 'f': core_buffer_putc(buffer, '\f'); break;
        case 'n': core_buffer_putc(buffer, '\n'); break;
        case 'r': core_buffer_putc(buffer, '\r'); break;
        case 't': core_buffer_putc(buffer, '\t'); break;
        case 'v': core_buffer_putc(buffer, '\v'); break;
        case '0': core_buffer_putc(buffer, '\0'); break;
        case '\\': core_buffer_putc(buffer, '\\'); break;
        case '"': core_buffer_putc(buffer, '"'); break;
        case '\'': core_buffer_putc(buffer, '\''); break;
        case '[': core_buffer_putc(buffer, '['); break;
        case 0xc2:
            if (i + 2 >= raw.u8_bytes) goto invalid;
            if ((unsigned char)raw.data[i + 1] != 0xab
                && (unsigned char)raw.data[i + 1] != 0xbb) goto invalid;
            core_buffer_append(buffer, raw.data + i, 2);
            i++;
            break;
        case 'x':
        case 'u':
        case 'U': {
            int count = c == 'x' ? 2 : c == 'u' ? 4 : 8;
            uint32_t cp = 0;
            if (i + (size_t)count + 1 >= raw.u8_bytes) goto invalid;
            for (int k = 0; k < count; k++) {
                int digit = hex_digit((unsigned char)raw.data[++i]);
                if (digit < 0) goto invalid;
                cp = (cp << 4) | (uint32_t)digit;
            }
            char encoded[4];
            if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
                goto invalid;
            uint32_t length = unicode_utf8_encode(cp, encoded);
            core_buffer_append(buffer, encoded, length);
            break;
        }
        default: goto invalid;
        }
    }
    return true;
invalid:
    return false;
}

bool
n00bb_decode_string_literal(core_string_t raw, core_buffer_t *buffer)
{
    return decode_quoted_literal(raw, '"', buffer);
}

bool
n00bb_decode_char_literal(core_string_t raw, uint32_t *scalar)
{
    if (!scalar) return false;
    core_buffer_t *decoded = core_buffer_empty();
    if (!decoded) return false;
    bool valid = decode_quoted_literal(raw, '\'', decoded)
        && decoded->byte_len > 0 && decoded->byte_len <= UINT32_MAX;
    uint32_t position = 0;
    int32_t value = valid ? unicode_utf8_decode(decoded->data,
        (uint32_t)decoded->byte_len, &position) : -1;
    valid = value >= 0 && position == decoded->byte_len;
    if (valid) *scalar = (uint32_t)value;
    core_buffer_free(decoded);
    return valid;
}

static bool
decode_quoted_string(pp_context_t *ctx, core_string_t raw,
                     core_string_t *decoded)
{
    core_buffer_t *buffer = core_buffer_empty();
    if (!n00bb_decode_string_literal(raw, buffer)) {
        core_buffer_free(buffer);
        pp_internal(ctx, nullptr, "could not decode a string literal escape");
        return false;
    }
    size_t length = buffer->byte_len;
    char *data = core_buffer_take(buffer);
    *decoded = own_string(ctx, core_string_borrow(data, length));
    return true;
}

static core_string_t
node_name(parse_grammar_t *g, parse_tree_t *node)
{
    return node && !core_tree_is_leaf(node)
        ? parse_tree_nt_name(g, node) : (core_string_t){0};
}

static bool
node_named(parse_grammar_t *g, parse_tree_t *node, core_string_t name)
{
    return core_string_eq(node_name(g, node), name);
}

#define is_name(g, node, lit) node_named((g), (node), CORE_STRING_STATIC(lit))

static core_string_t leaf_text(pp_context_t *ctx, parse_tree_t *node);

static pp_kind_t
primitive_annotation_kind(pp_context_t *ctx, parse_tree_t *type)
{
    parse_tree_t *first = type ? core_tree_first_leaf_node(type) : nullptr;
    if (!first || first != parse_tree_scan_leaves(type, true, nullptr, nullptr))
        return PP_INVALID;
    core_string_t name = leaf_text(ctx, first);
    pp_kind_t kind = PP_INVALID;
    if (core_string_eq(name, CORE_STRING_STATIC("bool"))) kind = PP_BOOL;
    else if (core_string_eq(name, CORE_STRING_STATIC("string"))) kind = PP_STRING;
    else if (core_string_eq(name, CORE_STRING_STATIC("float"))
             || core_string_eq(name, CORE_STRING_STATIC("f64"))
             || core_string_eq(name, CORE_STRING_STATIC("f32"))) kind = PP_FLOAT;
    else if (core_string_eq(name, CORE_STRING_STATIC("int"))
             || core_string_eq(name, CORE_STRING_STATIC("uint")))
        kind = PP_INT;
    if (kind == PP_INVALID && name.u8_bytes >= 2
        && (name.data[0] == 'i' || name.data[0] == 'u')) {
        size_t digit = name.data[1] == ':' ? 2 : 1;
        bool valid = digit < name.u8_bytes;
        for (size_t i = digit; valid && i < name.u8_bytes; i++)
            valid = name.data[i] >= '0' && name.data[i] <= '9';
        if (valid) kind = PP_INT;
    }
    return kind;
}

static core_string_t
leaf_text(pp_context_t *ctx, parse_tree_t *node)
{
    parse_token_info_t *token = parse_node_token(node);
    if (!token) return (core_string_t){0};
    core_option_t(core_string_t) value = parse_token_value(token);
    if (core_option_is_set(value))
        return core_option_get(value);
    core_string_t source = core_source_file_contents(&ctx->unit->source);
    size_t size = core_source_file_size(&ctx->unit->source);
    size_t start = parse_token_start_byte(token);
    size_t end = parse_token_end_byte(token);
    if (start > end || end > size)
        return (core_string_t){0};
    return core_string_from_raw(source.data + start, (int64_t)(end - start));
}

static core_string_t
first_leaf_text(pp_context_t *ctx, parse_tree_t *node)
{
    parse_tree_t *leaf = node ? core_tree_first_leaf_node(node) : nullptr;
    return leaf ? leaf_text(ctx, leaf) : (core_string_t){0};
}

static core_string_t
canonical_logical_spelling(core_string_t spelling)
{
    if (core_string_eq(spelling, CORE_STRING_STATIC("&&")))
        return CORE_STRING_STATIC("and");
    if (core_string_eq(spelling, CORE_STRING_STATIC("||")))
        return CORE_STRING_STATIC("or");
    if (core_string_eq(spelling, CORE_STRING_STATIC("not")))
        return CORE_STRING_STATIC("!");
    return spelling;
}

static pp_class_t
nonterm_class(const pp_context_t *ctx, parse_tree_t *node)
{
    parse_nonterm_t *nt = parse_tree_nonterm(ctx->grammar, node);
    for (size_t i = 0; nt && i < PP_CLASSIFIED_NONTERMS; i++)
        if (ctx->classes[i] == nt) return classified_nonterms[i].op;
    return PP_OP_NONE;
}

static pp_class_t
binary_operator(const pp_context_t *ctx, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node) || core_tree_num_children(node) != 3)
        return PP_OP_NONE;
    pp_class_t op = nonterm_class(ctx, core_tree_child(node, 1));
    return op < PP_OP_BINARY_COUNT ? op : PP_OP_NONE;
}

static bool
nil_spelling(core_string_t spelling)
{
    return core_string_eq(spelling, CORE_STRING_STATIC("nil"))
        || core_string_eq(spelling, CORE_STRING_STATIC("null"))
        || core_string_eq(spelling, CORE_STRING_STATIC("None"));
}

static parse_token_info_t *
last_terminal(parse_tree_t *node)
{
    if (!node) return nullptr;
    if (core_tree_is_leaf(node)) return parse_node_token(node);
    for (size_t i = core_tree_num_children(node); i > 0; i--) {
        parse_token_info_t *token = last_terminal(core_tree_child(node, i - 1));
        if (token) return token;
    }
    return nullptr;
}

static core_diag_location_t
node_location(parse_tree_t *node)
{
    parse_token_info_t *first = node ? parse_tree_find_first_terminal(node)
                                     : nullptr;
    parse_token_info_t *last = last_terminal(node);
    if (!first) return (core_diag_location_t){0};
    if (!last || parse_token_endline(last) < parse_token_line(first))
        last = first;
    return (core_diag_location_t){
        .line = parse_token_line(first),
        .column = parse_token_column(first),
        .end_line = parse_token_endline(last),
        .end_column = parse_token_endcol(last),
        .has_location = true,
    };
}

static core_string_t
node_text(pp_context_t *ctx, parse_tree_t *node)
{
    parse_token_info_t *first = node ? parse_tree_find_first_terminal(node)
                                     : nullptr;
    parse_token_info_t *last = last_terminal(node);
    if (!first || !last) return (core_string_t){0};
    core_string_t source = core_source_file_contents(&ctx->unit->source);
    size_t size = core_source_file_size(&ctx->unit->source);
    size_t start = parse_token_start_byte(first);
    size_t end = parse_token_end_byte(last);
    if (start > end || end > size) return (core_string_t){0};
    return core_string_borrow(source.data + start, end - start);
}

static void
pp_error(pp_context_t *ctx, parse_tree_t *at, n00bb_diag_t id,
         n00bb_text_t text, n00bb_args_t args)
{
    n00bb_report(core_translation_unit_diagnostics(ctx->unit), ctx->unit, id,
                 node_location(at), text, args);
    if (n00bb_diag_severity(id) != CORE_DIAG_WARNING) ctx->failed = true;
}

static void
pp_internal(pp_context_t *ctx, parse_tree_t *at, const char *what)
{
    n00bb_internal_error(core_translation_unit_diagnostics(ctx->unit),
                         ctx->unit, node_location(at),
                         "evaluating compile-time code", "%s", what);
    ctx->failed = true;
}

static size_t
integer_prefix(core_string_t text, unsigned *base)
{
    if (!text.data || !text.u8_bytes) return SIZE_MAX;
    size_t i = text.data[0] == '+' || text.data[0] == '-';
    if (i == text.u8_bytes) return SIZE_MAX;
    *base = 10;
    if (i + 2 <= text.u8_bytes && text.data[i] == '0') {
        char prefix = text.data[i + 1];
        if (prefix == 'x' || prefix == 'X') *base = 16, i += 2;
        else if (prefix == 'b' || prefix == 'B') *base = 2, i += 2;
        else if (prefix == 'o' || prefix == 'O') *base = 8, i += 2;
    }
    return i;
}

static bool
parse_integer(core_string_t text, __int128 *out)
{
    unsigned base = 10;
    size_t i = integer_prefix(text, &base);
    if (i >= text.u8_bytes) return false;
    bool negative = text.data[0] == '-';
    unsigned __int128 value = 0;
    unsigned __int128 limit = ((unsigned __int128)1 << 127)
        - (negative ? 0 : 1);
    if (!n00bb_digits_value(text, i, base, limit, &value)) return false;
    *out = negative ? -(__int128)(value - (value == ((unsigned __int128)1 << 127)))
                    : (__int128)value;
    if (negative && value == ((unsigned __int128)1 << 127))
        *out = -((__int128)(((unsigned __int128)1 << 127) - 1)) - 1;
    return true;
}

static bool
integer_syntax(core_string_t text)
{
    unsigned base = 10;
    size_t i = integer_prefix(text, &base);
    if (i == SIZE_MAX) return false;
    bool digit_seen = false;
    for (; i < text.u8_bytes; i++) {
        unsigned char c = (unsigned char)text.data[i];
        if (c == '_') continue;
        int digit = c >= '0' && c <= '9' ? c - '0' : hex_digit(c);
        if (digit < 0 || (unsigned)digit >= base) return false;
        digit_seen = true;
    }
    return digit_seen;
}

static bool
comparison_result(core_string_t op, bool less, bool equal, bool greater,
                  pp_value_t *out)
{
    bool result;
    if (core_string_eq(op, CORE_STRING_STATIC("=="))) result = equal;
    else if (core_string_eq(op, CORE_STRING_STATIC("!="))) result = !equal;
    else if (core_string_eq(op, CORE_STRING_STATIC("<"))) result = less;
    else if (core_string_eq(op, CORE_STRING_STATIC("<="))) result = less || equal;
    else if (core_string_eq(op, CORE_STRING_STATIC(">"))) result = greater;
    else if (core_string_eq(op, CORE_STRING_STATIC(">="))) result = greater || equal;
    else return false;
    *out = (pp_value_t){.kind = PP_BOOL, .as.boolean = result};
    return true;
}

static __int128
int128_minimum(void)
{
    return -(__int128)(((unsigned __int128)1 << 127) - 1) - 1;
}

static bool
checked_left_shift(__int128 value, unsigned shift, __int128 *out)
{
    if (!shift) {
        *out = value;
        return true;
    }
    unsigned __int128 limit = (unsigned __int128)1 << 127;
    unsigned __int128 magnitude = value < 0
        ? (unsigned __int128)0 - (unsigned __int128)value
        : (unsigned __int128)value;
    if (value >= 0) limit--;
    if (magnitude > (limit >> shift)) return false;
    magnitude <<= shift;
    if (value < 0)
        *out = magnitude == ((unsigned __int128)1 << 127)
            ? int128_minimum() : -(__int128)magnitude;
    else *out = (__int128)magnitude;
    return true;
}

typedef enum {
    PP_LOOKUP_NONE,
    PP_LOOKUP_FOUND,
    PP_LOOKUP_INELIGIBLE,
    PP_LOOKUP_AMBIGUOUS,
} pp_lookup_t;

static bool
path_matches_module(core_string_t path, core_string_t module)
{
    if (core_string_eq(path, module)) return true;
    if (path.u8_bytes > module.u8_bytes) {
        size_t offset = path.u8_bytes - module.u8_bytes;
        return path.data[offset - 1] == '.'
            && !memcmp(path.data + offset, module.data, module.u8_bytes);
    }
    if (module.u8_bytes > path.u8_bytes) {
        size_t offset = module.u8_bytes - path.u8_bytes;
        return module.data[offset - 1] == '.'
            && !memcmp(module.data + offset, path.data, path.u8_bytes);
    }
    return false;
}

static pp_lookup_t
local_binding_lookup(pp_context_t *ctx, core_string_t name,
                     pp_value_t *value)
{
    for (size_t i = ctx->bindings.len; i > 0; i--) {
        pp_binding_t *binding = &ctx->bindings.data[i - 1];
        if (core_string_eq(binding->name, name)
            && core_string_eq(binding->module, ctx->unit->module.identifier)) {
            if (!binding->eligible) return PP_LOOKUP_INELIGIBLE;
            *value = binding->value;
            return PP_LOOKUP_FOUND;
        }
    }
    return PP_LOOKUP_NONE;
}

static void
pp_warn_cycle_dependency(pp_context_t *ctx, parse_tree_t *at,
                         core_string_t module)
{
    if (ctx->type_only || ctx->cycle_warning_emitted) return;
    for (size_t i = 0; i < ctx->modules.len; i++) {
        if (!ctx->modules.data[i].cyclic
            || !core_string_eq(module,
                               ctx->modules.data[i].unit->module.identifier))
            continue;
        ctx->cycle_warning_emitted = true;
        pp_error(ctx, at, N00B_DIAG_IMPORT_CYCLE_DEPENDENCY,
            N00B_TEXT_THIS_COMPILE_TIME_VALUE_DEPENDS,
            N00BB_ARGS(ARG_TEXT(module)));
        n00bb_report_note(core_translation_unit_diagnostics(ctx->unit),
            N00B_TEXT_MODULES_IN_A_CYCLE_ARE,
            N00BB_NO_ARGS);
        return;
    }
}

static pp_lookup_t
imported_binding_lookup(pp_context_t *ctx, parse_tree_t *node,
                        core_string_t name,
                        pp_value_t *value)
{
    size_t matches = 0;
    pp_binding_t *match = nullptr;
    for (size_t m = 0; m < core_translation_unit_import_count(ctx->unit); m++) {
        core_translation_unit_t *imported = core_translation_unit_import(
            ctx->unit, m);
        core_string_t module = imported->module.identifier;
        pp_binding_t *latest = nullptr;
        for (size_t i = ctx->bindings.len; i > 0; i--) {
            pp_binding_t *binding = &ctx->bindings.data[i - 1];
            if (core_string_eq(binding->module, module)
                && core_string_eq(binding->name, name)) {
                latest = binding;
                break;
            }
        }
        if (!latest) continue;
        matches++;
        match = latest;
    }
    if (matches > 1) return PP_LOOKUP_AMBIGUOUS;
    if (!match) return PP_LOOKUP_NONE;
    if (!match->eligible) return PP_LOOKUP_INELIGIBLE;
    *value = match->value;
    pp_warn_cycle_dependency(ctx, node, match->module);
    return PP_LOOKUP_FOUND;
}

static bool
collect_name_chain(pp_context_t *ctx, parse_tree_t *node, core_buffer_t *name)
{
    if (is_name(ctx->grammar, node, "primary")
        && core_tree_num_children(node) == 1) {
        parse_tree_t *child = core_tree_child(node, 0);
        if (!core_tree_is_leaf(child)) return false;
        parse_token_info_t *token = parse_node_token(child);
        if (!token || !core_string_eq(parse_terminal_name(ctx->grammar,
                                          parse_token_tid(token)),
                                      CORE_STRING_STATIC("IDENTIFIER")))
            return false;
        core_string_t text = leaf_text(ctx, child);
        core_buffer_append(name, text.data, text.u8_bytes);
        return true;
    }
    if (!is_name(ctx->grammar, node, "postfix-expr")) return false;
    parse_tree_t *dot = nullptr;
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        parse_tree_t *part = core_tree_child(node, i);
        if (core_tree_is_leaf(part)
            && parse_tree_leaf_is(part, CORE_STRING_STATIC("."))) {
            dot = part;
            break;
        }
    }
    if (!dot && core_tree_num_children(node) == 1)
        return collect_name_chain(ctx, core_tree_child(node, 0), name);
    if (dot && core_tree_num_children(node) == 3) {
        parse_tree_t *member = core_tree_child(node, 2);
        parse_token_info_t *token = parse_node_token(member);
        if (!token || !core_string_eq(parse_terminal_name(ctx->grammar,
                                          parse_token_tid(token)),
                                      CORE_STRING_STATIC("IDENTIFIER")))
            return false;
        if (!collect_name_chain(ctx, core_tree_child(node, 0), name)) return false;
        core_buffer_putc(name, '.');
        core_string_t text = leaf_text(ctx, member);
        core_buffer_append(name, text.data, text.u8_bytes);
        return true;
    }
    return false;
}

static bool
postfix_has_token(parse_tree_t *node, core_string_t token)
{
    if (!node || core_tree_is_leaf(node)) return false;
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        parse_tree_t *part = core_tree_child(node, i);
        if (core_tree_is_leaf(part) && parse_tree_leaf_is(part, token))
            return true;
    }
    return false;
}

static pp_lookup_t
qualified_binding_lookup(pp_context_t *ctx, parse_tree_t *node,
                          pp_value_t *value)
{
    core_buffer_t *chain = core_buffer_empty();
    if (!collect_name_chain(ctx, node, chain)) {
        core_buffer_free(chain);
        return PP_LOOKUP_NONE;
    }
    core_string_t chain_text = core_buffer_string(chain);
    int64_t last_dot = core_string_rfind_byte(chain_text, '.');
    if (last_dot < 0) {
        core_buffer_free(chain);
        return PP_LOOKUP_NONE;
    }
    core_string_t module = core_string_slice(chain_text, 0,
                                             (size_t)last_dot);
    core_string_t member = core_string_slice(chain_text,
        (size_t)last_dot + 1, chain_text.u8_bytes - (size_t)last_dot - 1);
    core_string_t target_module = {0};
    bool ambiguous = false;
    core_string_t current = ctx->unit->module.identifier;
    if (path_matches_module(module, current)) target_module = current;
    if (!target_module.data) {
        for (size_t i = 0;
             i < core_translation_unit_import_count(ctx->unit); i++) {
            core_translation_unit_t *imported_unit =
                core_translation_unit_import(ctx->unit, i);
            core_string_t imported = imported_unit->module.identifier;
            if (!path_matches_module(module, imported)) continue;
            if (target_module.data
                && !core_string_eq(target_module, imported)) {
                ambiguous = true;
                break;
            }
            target_module = imported;
        }
    }
    pp_lookup_t result = PP_LOOKUP_NONE;
    if (ambiguous) result = PP_LOOKUP_AMBIGUOUS;
    else if (target_module.data) {
        for (size_t i = ctx->bindings.len; i > 0; i--) {
            pp_binding_t *binding = &ctx->bindings.data[i - 1];
            if (!core_string_eq(target_module, binding->module)
                || !core_string_eq(member, binding->name)) continue;
            if (binding->eligible) {
                *value = binding->value;
                if (!core_string_eq(target_module, current))
                    pp_warn_cycle_dependency(ctx, node, target_module);
                result = PP_LOOKUP_FOUND;
            }
            else result = PP_LOOKUP_INELIGIBLE;
            break;
        }
    }
    core_buffer_free(chain);
    return result;
}

static bool eval_expr(pp_context_t *ctx, parse_tree_t *node,
                      pp_value_t *out);

static size_t
count_expressions(parse_grammar_t *grammar, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return 0;
    if (is_name(grammar, node, "expression")) return 1;
    size_t count = 0;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        count += count_expressions(grammar, core_tree_child(node, i));
    return count;
}

static size_t
builtin_argument_count(pp_context_t *ctx, parse_tree_t *call)
{
    parse_tree_t *args = parse_tree_find_direct_child_by_nt_name(
        ctx->grammar, call, CORE_STRING_STATIC("call-args"));
    if (!args) return 0;
    if (parse_tree_find_direct_child_by_nt_name(ctx->grammar, args,
            CORE_STRING_STATIC("keyword-args"))) return SIZE_MAX;
    return count_expressions(ctx->grammar,
        parse_tree_find_direct_child_by_nt_name(ctx->grammar, args,
            CORE_STRING_STATIC("positional-args")));
}

const core_string_t n00bb_litmod_kinds[] = {
    CORE_STRING_STATIC("set"), CORE_STRING_STATIC("hex"),
    CORE_STRING_STATIC("sequence"), CORE_STRING_STATIC("dict"),
    CORE_STRING_STATIC("int"), CORE_STRING_STATIC("bool"),
    CORE_STRING_STATIC("nil"), CORE_STRING_STATIC("float"),
    CORE_STRING_STATIC("quotes"), CORE_STRING_STATIC("tuple"),
    CORE_STRING_STATIC("record"), CORE_STRING_STATIC("fence"),
};
const size_t n00bb_litmod_kind_count =
    sizeof(n00bb_litmod_kinds) / sizeof(n00bb_litmod_kinds[0]);

static bool
known_litmod_kind(core_string_t kind)
{
    for (size_t i = 0; i < n00bb_litmod_kind_count; i++)
        if (core_string_eq(kind, n00bb_litmod_kinds[i])) return true;
    return false;
}

static bool
register_litmod_declaration(pp_context_t *ctx, parse_tree_t *function)
{
    parse_tree_t *prelude = parse_tree_find_direct_child_by_nt_name(
        ctx->grammar, function, CORE_STRING_STATIC("litmod-prelude"));
    if (!prelude) return true;
    parse_tree_t *kind_node = parse_tree_find_direct_child_by_nt_name(
        ctx->grammar, prelude, CORE_STRING_STATIC("litmod-kind"));
    parse_tree_t *primary = core_tree_child(function, 1);
    core_string_t kind = first_leaf_text(ctx, kind_node);
    if (core_string_eq(kind, CORE_STRING_STATIC("struct")))
        kind = CORE_STRING_STATIC("record");
    if (nil_spelling(kind)) kind = CORE_STRING_STATIC("nil");
    core_string_t function_name = leaf_text(ctx, primary);
    if (!known_litmod_kind(kind)) {
        pp_error(ctx, kind_node, N00B_DIAG_LITMOD_UNKNOWN_KIND,
            N00B_TEXT_IS_NOT_A_LITERAL_KIND,
            N00BB_ARGS(ARG_TEXT(core_string_borrow(kind.data ? kind.data : "",
                                                   (size_t)(kind.u8_bytes)))));
        return false;
    }
    if (!kind.data || !function_name.data || !ctx->options
        || !ctx->options->register_litmod) {
        pp_internal(ctx, function, "could not read a literal modifier declaration");
        return false;
    }
    if (ctx->options->register_litmod(ctx->options->litmod_context,
            ctx->unit, function, function_name, kind)) return true;
    pp_error(ctx, primary, N00B_DIAG_LITMOD_DUPLICATE,
        N00B_TEXT_LITERAL_MODIFIER_FOR_LITERALS_IS_4,
        N00BB_ARGS(ARG_TEXT(function_name), ARG_TEXT(kind)));
    return false;
}

static bool
register_litmod_alias(pp_context_t *ctx, parse_tree_t *statement)
{
    parse_tree_t *alias = parse_tree_find_flat_child_by_nt_name(ctx->grammar,
        statement, CORE_STRING_STATIC("litmod-alias-name"));
    parse_tree_t *target = parse_tree_find_flat_child_by_nt_name(
        ctx->grammar, statement, CORE_STRING_STATIC("litmod-alias-target"));
    if (!alias || !target || !ctx->options
        || !ctx->options->register_litmod_alias) {
        pp_internal(ctx, statement, "could not read a literal modifier alias");
        return false;
    }
    if (ctx->options->register_litmod_alias(ctx->options->litmod_context,
            ctx->unit, statement, first_leaf_text(ctx, alias),
            first_leaf_text(ctx, target)))
        return true;
    pp_internal(ctx, statement, "could not record a literal modifier alias");
    return false;
}

static bool
find_external_definition(pp_context_t *ctx, core_string_t name,
                         core_string_t *raw)
{
    for (size_t i = ctx->options ? ctx->options->definition_count : 0;
         i > 0; i--) {
        core_string_t definition = ctx->options->definitions[i - 1];
        int64_t equals = definition.data
            ? core_string_find_byte(definition, '=') : -1;
        if (equals < 0) {
            if (!core_string_eq(definition, name)) continue;
            *raw = CORE_STRING_STATIC("true");
            return true;
        }
        if (!core_string_eq(core_string_slice(definition, 0,
                                              (size_t)equals), name))
            continue;
        *raw = core_string_slice(definition, (size_t)equals + 1,
                                 definition.u8_bytes - (size_t)equals - 1);
        return true;
    }
    return false;
}

static pp_kind_t
external_definition_kind(core_string_t raw)
{
    if (core_string_eq(raw, CORE_STRING_STATIC("true"))
        || core_string_eq(raw, CORE_STRING_STATIC("false"))) return PP_BOOL;
    __int128 integer;
    if (parse_integer(raw, &integer)) return PP_INT;
    if (integer_syntax(raw)) return PP_INT;
    size_t consumed = 0;
    double ignored = 0;
    bool float_value = core_string_parse_f64(raw, &ignored, &consumed)
        && consumed == raw.u8_bytes
        && (core_string_find_byte(raw, '.') >= 0
            || core_string_find_byte(raw, 'e') >= 0
            || core_string_find_byte(raw, 'E') >= 0);
    return float_value ? PP_FLOAT : PP_STRING;
}

static bool
parse_float_text(core_string_t text, double *value)
{
    char *digits = core_alloc_array(char, text.u8_bytes + 1);
    size_t length = 0;
    for (size_t i = 0; i < text.u8_bytes; i++)
        if (text.data[i] != '_') digits[length++] = text.data[i];
    size_t consumed = 0;
    errno = 0;
    bool valid = core_string_parse_f64(core_string_borrow(digits, length),
                                       value, &consumed)
        && consumed == length && errno != ERANGE;
    core_free(digits);
    return valid;
}

static bool
parse_literal(pp_context_t *ctx, parse_tree_t *node, pp_value_t *out)
{
    if (is_name(ctx->grammar, node, "simple-lit")) {
        parse_tree_t *leaf = node ? core_tree_first_leaf_node(node) : nullptr;
        parse_token_info_t *token = leaf ? parse_node_token(leaf) : nullptr;
        if (!token) return false;
        if (core_option_is_set(parse_token_postfix_modifier(token))) {
            pp_error(ctx, node, N00B_DIAG_PREPROC_EXPRESSION_FORM,
                N00B_TEXT_A_LITERAL_MODIFIER_CANNOT_BE,
                N00BB_NO_ARGS);
            return false;
        }
        core_string_t terminal = parse_terminal_name(ctx->grammar,
                                                     parse_token_tid(token));
        core_string_t text = leaf_text(ctx, leaf);
        if (core_string_eq(terminal, CORE_STRING_STATIC("INT_LIT"))
            || core_string_eq(terminal, CORE_STRING_STATIC("HEX_LIT"))) {
            __int128 integer;
            if (parse_integer(text, &integer)) {
                *out = (pp_value_t){.kind = PP_INT, .as.integer = integer};
                return true;
            }
            pp_error(ctx, node, N00B_DIAG_PREPROC_INTEGER_RANGE,
                N00B_TEXT_INTEGER_DOES_NOT_FIT_IN,
                N00BB_ARGS(ARG_TEXT(text)));
            return false;
        }
        if (core_string_eq(terminal, CORE_STRING_STATIC("FLOAT_LIT"))) {
            double value = 0.0;
            if (parse_float_text(text, &value)) {
                *out = (pp_value_t){.kind = PP_FLOAT, .as.real = value};
                return true;
            }
            pp_error(ctx, node, N00B_DIAG_PREPROC_FLOAT_RANGE,
                N00B_TEXT_NUMBER_IS_OUTSIDE_THE_RANGE,
                N00BB_ARGS(ARG_TEXT(text)));
            return false;
        }
        if (core_string_eq(terminal, CORE_STRING_STATIC("STRING_LIT"))) {
            core_string_t decoded;
            if (decode_quoted_string(ctx, text, &decoded)) {
                *out = (pp_value_t){.kind = PP_STRING, .as.string = decoded};
                return true;
            }
            pp_internal(ctx, node, "could not decode a string literal");
            return false;
        }
        if (n00bb_bool_spelling(terminal)) {
            *out = (pp_value_t){.kind = PP_BOOL,
                .as.boolean = n00bb_true_spelling(terminal)};
            return true;
        }
        return false;
    }
    if (is_name(ctx->grammar, node, "bool-lit")) {
        core_string_t value = first_leaf_text(ctx, node);
        if (n00bb_true_spelling(value)) {
            *out = (pp_value_t){.kind = PP_BOOL, .as.boolean = true};
            return true;
        }
        if (n00bb_false_spelling(value)) {
            *out = (pp_value_t){.kind = PP_BOOL, .as.boolean = false};
            return true;
        }
    }
    if (is_name(ctx->grammar, node, "int-lit")) {
        core_string_t text = first_leaf_text(ctx, node);
        __int128 integer;
        if (parse_integer(text, &integer)) {
            *out = (pp_value_t){.kind = PP_INT, .as.integer = integer};
            return true;
        }
        pp_error(ctx, node, N00B_DIAG_PREPROC_INTEGER_RANGE,
            N00B_TEXT_INTEGER_DOES_NOT_FIT_IN,
            N00BB_ARGS(ARG_TEXT(text)));
        return false;
    }
    if (is_name(ctx->grammar, node, "float-lit")) {
        core_string_t text = first_leaf_text(ctx, node);
        double value = 0.0;
        if (parse_float_text(text, &value)) {
            *out = (pp_value_t){.kind = PP_FLOAT, .as.real = value};
            return true;
        }
        pp_error(ctx, node, N00B_DIAG_PREPROC_FLOAT_RANGE,
            N00B_TEXT_NUMBER_IS_OUTSIDE_THE_RANGE,
            N00BB_ARGS(ARG_TEXT(text)));
        return false;
    }
    if (is_name(ctx->grammar, node, "string-lit")) {
        parse_tree_t *leaf = node ? core_tree_first_leaf_node(node) : nullptr;
        parse_token_info_t *token = leaf ? parse_node_token(leaf) : nullptr;
        size_t content_start = 0;
        size_t content_end = 0;
        if (token && parse_token_content_span(token, &content_start,
                                              &content_end)) {
            core_string_t source = core_source_file_contents(
                &ctx->unit->source);
            size_t size = core_source_file_size(&ctx->unit->source);
            if (content_start <= content_end && content_end <= size) {
                *out = (pp_value_t){.kind = PP_STRING,
                    .as.string = core_string_from_raw(
                        source.data + content_start,
                        (int64_t)(content_end - content_start))};
                return true;
            }
        }
    }
    return false;
}

static bool
literal_initializer_shape(pp_context_t *ctx, parse_tree_t *node)
{
    if (is_name(ctx->grammar, node, "simple-lit")) return true;
    if (!node || core_tree_is_leaf(node)) return false;
    if (is_name(ctx->grammar, node, "unary-expr")
        && core_tree_num_children(node) == 2) {
        core_string_t op = leaf_text(ctx, core_tree_child(node, 0));
        return (core_string_eq(op, CORE_STRING_STATIC("+"))
                || core_string_eq(op, CORE_STRING_STATIC("-")))
            && literal_initializer_shape(ctx, core_tree_child(node, 1));
    }
    return core_tree_num_children(node) == 1
        && literal_initializer_shape(ctx, core_tree_child(node, 0));
}

static bool
integer_literal_text(pp_context_t *ctx, parse_tree_t *node,
                     core_string_t *text)
{
    while (node && !core_tree_is_leaf(node)
           && !is_name(ctx->grammar, node, "simple-lit")
           && core_tree_num_children(node) == 1)
        node = core_tree_child(node, 0);
    if (!is_name(ctx->grammar, node, "simple-lit")) return false;
    parse_tree_t *leaf = node ? core_tree_first_leaf_node(node) : nullptr;
    parse_token_info_t *token = parse_node_token(leaf);
    if (!token) return false;
    core_string_t terminal = parse_terminal_name(ctx->grammar,
                                                 parse_token_tid(token));
    if (!core_string_eq(terminal, CORE_STRING_STATIC("INT_LIT"))
        && !core_string_eq(terminal, CORE_STRING_STATIC("HEX_LIT")))
        return false;
    *text = leaf_text(ctx, leaf);
    return true;
}

static bool
parse_negated_integer_literal(core_string_t text, __int128 *out)
{
    if (text.u8_bytes && text.data[0] == '-')
        return parse_integer(core_string_borrow(text.data + 1,
                                                text.u8_bytes - 1), out);
    core_buffer_t *signed_text = core_buffer_empty();
    core_buffer_putc(signed_text, '-');
    core_buffer_append(signed_text, text.data, text.u8_bytes);
    core_string_t value = core_string_borrow(signed_text->data,
                                              signed_text->byte_len);
    bool parsed = parse_integer(value, out);
    core_buffer_free(signed_text);
    return parsed;
}

static bool
const_integer_representable(pp_context_t *ctx, parse_tree_t *node)
{
    core_string_t text;
    parse_tree_t *literal_node = node;
    while (literal_node && !core_tree_is_leaf(literal_node)
           && core_tree_num_children(literal_node) == 1
           && !is_name(ctx->grammar, literal_node, "unary-expr"))
        literal_node = core_tree_child(literal_node, 0);
    if (is_name(ctx->grammar, literal_node, "unary-expr")
        && core_tree_num_children(literal_node) == 2
        && parse_tree_leaf_is(core_tree_child(literal_node, 0),
                              CORE_STRING_STATIC("-"))) {
        if (!integer_literal_text(ctx, core_tree_child(literal_node, 1), &text))
            return true;
        __int128 ignored;
        return parse_negated_integer_literal(text, &ignored);
    }
    if (!integer_literal_text(ctx, literal_node, &text)) return true;
    __int128 ignored;
    return parse_integer(text, &ignored);
}

static bool
is_literal_node(parse_grammar_t *g, parse_tree_t *node)
{
    return is_name(g, node, "simple-lit") || is_name(g, node, "bool-lit")
        || is_name(g, node, "int-lit") || is_name(g, node, "float-lit")
        || is_name(g, node, "string-lit");
}

static pp_kind_t
binary_result_kind(core_string_t op, pp_kind_t left, pp_kind_t right)
{
    bool any = left == PP_ANY || right == PP_ANY;
    bool same = left == right || any;
    bool numeric = (left == PP_INT || left == PP_FLOAT || left == PP_ANY)
        && (right == PP_INT || right == PP_FLOAT || right == PP_ANY);
    if ((core_string_eq(op, CORE_STRING_STATIC("and"))
         || core_string_eq(op, CORE_STRING_STATIC("or")))
        && (left == PP_BOOL || left == PP_ANY)
        && (right == PP_BOOL || right == PP_ANY)) return PP_BOOL;
    if ((core_string_eq(op, CORE_STRING_STATIC("=="))
         || core_string_eq(op, CORE_STRING_STATIC("!=")))
        && same && (left == PP_BOOL || left == PP_INT || left == PP_FLOAT
                    || left == PP_STRING || left == PP_ANY)) return PP_BOOL;
    if ((core_string_eq(op, CORE_STRING_STATIC("<"))
         || core_string_eq(op, CORE_STRING_STATIC("<="))
         || core_string_eq(op, CORE_STRING_STATIC(">"))
         || core_string_eq(op, CORE_STRING_STATIC(">=")))
        && same && (left == PP_INT || left == PP_FLOAT || left == PP_ANY))
        return PP_BOOL;
    if ((core_string_eq(op, CORE_STRING_STATIC("+"))
         || core_string_eq(op, CORE_STRING_STATIC("-"))
         || core_string_eq(op, CORE_STRING_STATIC("*"))
         || core_string_eq(op, CORE_STRING_STATIC("/")))
        && same && numeric)
        return left == PP_ANY ? right : left;
    if (core_string_eq(op, CORE_STRING_STATIC("+")) && same
        && (left == PP_STRING || left == PP_ANY)) return PP_STRING;
    if ((core_string_eq(op, CORE_STRING_STATIC("%"))
         || core_string_eq(op, CORE_STRING_STATIC("&"))
         || core_string_eq(op, CORE_STRING_STATIC("^"))
         || core_string_eq(op, CORE_STRING_STATIC("|"))
         || core_string_eq(op, CORE_STRING_STATIC("<<"))
         || core_string_eq(op, CORE_STRING_STATIC(">>")))
        && (left == PP_INT || left == PP_ANY)
        && (right == PP_INT || right == PP_ANY)) return PP_INT;
    return PP_INVALID;
}

static pp_kind_t
const_literal_kind(pp_context_t *ctx, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return PP_INVALID;
    if (is_name(ctx->grammar, node, "simple-lit")) {
        parse_tree_t *leaf = node ? core_tree_first_leaf_node(node) : nullptr;
        parse_token_info_t *token = parse_node_token(leaf);
        if (!token || core_option_is_set(parse_token_postfix_modifier(token)))
            return PP_INVALID;
        core_string_t terminal = parse_terminal_name(ctx->grammar,
                                                     parse_token_tid(token));
        if (core_string_eq(terminal, CORE_STRING_STATIC("INT_LIT"))
            || core_string_eq(terminal, CORE_STRING_STATIC("HEX_LIT")))
            return PP_INT;
        if (core_string_eq(terminal, CORE_STRING_STATIC("FLOAT_LIT")))
            return PP_FLOAT;
        if (core_string_eq(terminal, CORE_STRING_STATIC("STRING_LIT")))
            return PP_STRING;
        if (n00bb_bool_spelling(terminal))
            return PP_BOOL;
        return PP_INVALID;
    }
    if (is_name(ctx->grammar, node, "unary-expr")
        && core_tree_num_children(node) == 2) {
        core_string_t op = leaf_text(ctx, core_tree_child(node, 0));
        if (!core_string_eq(op, CORE_STRING_STATIC("+"))
            && !core_string_eq(op, CORE_STRING_STATIC("-")))
            return PP_INVALID;
        pp_kind_t operand = const_literal_kind(
            ctx, core_tree_child(node, 1));
        return operand == PP_INT || operand == PP_FLOAT
            ? operand : PP_INVALID;
    }
    return core_tree_num_children(node) == 1
        ? const_literal_kind(ctx, core_tree_child(node, 0)) : PP_INVALID;
}

static bool
eval_leaf_identifier(pp_context_t *ctx, parse_tree_t *node, pp_value_t *out)
{
    core_string_t name = leaf_text(ctx, node);
    pp_lookup_t lookup = local_binding_lookup(ctx, name, out);
    if (lookup == PP_LOOKUP_FOUND) return true;
    if (lookup == PP_LOOKUP_NONE) {
        lookup = imported_binding_lookup(ctx, node, name, out);
        if (lookup == PP_LOOKUP_FOUND) return true;
    }
    if (lookup == PP_LOOKUP_AMBIGUOUS) {
        pp_error(ctx, node, N00B_DIAG_PREPROC_AMBIGUOUS_NAME,
            N00B_TEXT_NAMES_A_CONST_IN_MORE,
            N00BB_ARGS(ARG_TEXT(name)));
        n00bb_report_help(core_translation_unit_diagnostics(ctx->unit),
            N00B_TEXT_QUALIFY_IT_WITH_ITS_MODULE,
            N00BB_NO_ARGS);
        return false;
    }
    pp_error(ctx, node, N00B_DIAG_PREPROC_NOT_CONST,
        N00B_TEXT_CANNOT_BE_USED_IN_A,
        N00BB_ARGS(ARG_TEXT(name)));
    n00bb_report_note(core_translation_unit_diagnostics(ctx->unit),
        N00B_TEXT_ONLY_CONST_VALUES_WITH_COMPILE,
        N00BB_NO_ARGS);
    return false;
}

static bool
eval_builtin(pp_context_t *ctx, parse_tree_t *call, pp_value_t *out)
{
    while (call && !core_tree_is_leaf(call)
           && core_tree_num_children(call) == 1
           && !is_name(ctx->grammar, call, "postfix-expr"))
        call = core_tree_child(call, 0);
    parse_tree_t *callee = core_tree_num_children(call)
        ? core_tree_child(call, 0) : nullptr;
    while (callee && !core_tree_is_leaf(callee)
           && core_tree_num_children(callee) == 1)
        callee = core_tree_child(callee, 0);
    core_string_t name = callee && core_tree_is_leaf(callee)
        ? leaf_text(ctx, callee) : (core_string_t){0};
    size_t argument_count = builtin_argument_count(ctx, call);
    bool needs_string =core_string_eq(name, CORE_STRING_STATIC("preproc_env"))
        || core_string_eq(name, CORE_STRING_STATIC("preproc_env_defines"))
        || core_string_eq(name, CORE_STRING_STATIC("preproc_defines"))
        || core_string_eq(name, CORE_STRING_STATIC("preproc_value"))
        || core_string_eq(name, CORE_STRING_STATIC("target_feature"))
        || core_string_eq(name, CORE_STRING_STATIC("compile_warning"))
        || core_string_eq(name, CORE_STRING_STATIC("compile_error"));
    if (argument_count != (needs_string ? 1u : 0u)) {
        pp_error(ctx, call, N00B_DIAG_PREPROC_BUILTIN_ARITY,
                 needs_string ? N00B_TEXT_TAKES_ONE_ARGUMENT
                              : N00B_TEXT_TAKES_NO_ARGUMENTS,
                 N00BB_ARGS(ARG_TEXT(name), ARG_NUMBER(argument_count)));
        return false;
    }
    parse_tree_t *arg = nullptr;
    parse_tree_t *args = parse_tree_find_direct_child_by_nt_name(
        ctx->grammar, call, CORE_STRING_STATIC("call-args"));
    parse_tree_t *positional = args
        ? parse_tree_find_direct_child_by_nt_name(ctx->grammar, args,
            CORE_STRING_STATIC("positional-args")) : nullptr;
    if (positional && core_tree_num_children(positional))
        arg = core_tree_child(positional, 0);
    core_string_t argument = {0};
    if (arg) {
        pp_value_t arg_value;
        if (!eval_expr(ctx, arg, &arg_value)
            || (arg_value.kind != PP_STRING
                && !(ctx->type_only && arg_value.kind == PP_ANY))) {
            pp_error(ctx, call, N00B_DIAG_PREPROC_BUILTIN_ARGUMENT,
                N00B_TEXT_THE_ARGUMENT_OF_MUST_BE,
                N00BB_ARGS(ARG_TEXT(name)));
            return false;
        }
        if (arg_value.kind == PP_STRING) argument = arg_value.as.string;
    }
    if (ctx->type_only) {
        pp_kind_t kind = PP_INVALID;
        if (core_string_eq(name, CORE_STRING_STATIC("compile_warning"))
            || core_string_eq(name, CORE_STRING_STATIC("compile_error"))) {
            *out = (pp_value_t){.kind = PP_INVALID};
            return true;
        }
        if (core_string_eq(name, CORE_STRING_STATIC("target_os"))
            || core_string_eq(name, CORE_STRING_STATIC("target_arch"))
            || core_string_eq(name, CORE_STRING_STATIC("n00b_impl"))
            || core_string_eq(name, CORE_STRING_STATIC("source_dir"))
            || core_string_eq(name, CORE_STRING_STATIC("preproc_env")))
            kind = PP_STRING;
        else if (core_string_eq(name, CORE_STRING_STATIC("target_is_little_endian"))
                 || core_string_eq(name, CORE_STRING_STATIC("target_feature"))
                 || core_string_eq(name, CORE_STRING_STATIC("debug_enabled"))
                 || core_string_eq(name, CORE_STRING_STATIC("preproc_env_defines"))
                 || core_string_eq(name, CORE_STRING_STATIC("preproc_defines")))
            kind = PP_BOOL;
        else if (core_string_eq(name, CORE_STRING_STATIC("preproc_value"))) {
            core_string_t raw = {0};
            kind = argument.data
                ? (find_external_definition(ctx, argument, &raw)
                    ? external_definition_kind(raw) : PP_ANY)
                : PP_ANY;
        }
        else if (n00bb_preprocessor_builtin_name(name)) kind = PP_INT;
        else {
            pp_error(ctx, call, N00B_DIAG_PREPROC_UNKNOWN_FUNCTION,
                N00B_TEXT_CANNOT_BE_CALLED_IN_A,
                N00BB_ARGS(ARG_TEXT(name)));
            return false;
        }
        *out = (pp_value_t){.kind = kind};
        return true;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("compile_warning"))
        || core_string_eq(name, CORE_STRING_STATIC("compile_error"))) {
        if (!arg) {
            pp_error(ctx, call, N00B_DIAG_PREPROC_BUILTIN_ARGUMENT,
                N00B_TEXT_TAKES_ONE_STRING_ARGUMENT,
                N00BB_ARGS(ARG_TEXT(name)));
            return false;
        }
        bool fatal = core_string_eq(name, CORE_STRING_STATIC("compile_error"));
        pp_error(ctx, call, fatal ? N00B_DIAG_COMPILE_ERROR_CALLED
                                  : N00B_DIAG_COMPILE_WARNING_CALLED,
                                      N00B_TEXT_TEXT,
            N00BB_ARGS(ARG_TEXT(argument)));
        *out = (pp_value_t){.kind = PP_INVALID};
        return true;
    }
#define PP_INT(v) do { *out = (pp_value_t){.kind = PP_INT, .as.integer = (v)}; return true; } while (0)
#define PP_STRING(v) do { *out = (pp_value_t){.kind = PP_STRING, .as.string = own_string(ctx, core_string_dup(CORE_STRING_STATIC(v)))}; return true; } while (0)
    bool target_query = core_string_eq(name, CORE_STRING_STATIC("target_os"))
        || core_string_eq(name, CORE_STRING_STATIC("target_arch"))
        || core_string_eq(name, CORE_STRING_STATIC("target_alu"))
        || core_string_eq(name, CORE_STRING_STATIC("target_is_little_endian"));
    core_target_desc_t target;
    if (target_query && !n00bb_output_target_profile(&target)) {
        pp_internal(ctx, call, "the build has no target profile");
        return false;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("target_os"))) {
        int64_t dash = core_string_find_byte(target.triple, '-');
        *out = (pp_value_t){.kind = PP_STRING, .as.string = own_string(ctx,
            core_string_dup(core_string_slice(target.triple,
                (size_t)dash + 1,
                target.triple.u8_bytes - (size_t)dash - 1)))};
        return true;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("target_arch"))) {
        int64_t dash = core_string_find_byte(target.triple, '-');
        size_t length = dash < 0 ? target.triple.u8_bytes : (size_t)dash;
        *out = (pp_value_t){.kind = PP_STRING, .as.string = own_string(ctx,
            core_string_dup(core_string_slice(target.triple, 0, length)))};
        return true;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("target_alu")))
        PP_INT(target.alu_bits);
    if (core_string_eq(name, CORE_STRING_STATIC("target_is_little_endian"))) {
        *out = (pp_value_t){.kind = PP_BOOL,
            .as.boolean = target.endian == CORE_TARGET_LITTLE_ENDIAN};
        return true;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("target_feature"))) {
        if (!n00bb_output_target_profile(&target)) {
            pp_internal(ctx, call, "the build has no target profile");
            return false;
        }
        if (!argument.data || !argument.u8_bytes) {
            pp_error(ctx, call, N00B_DIAG_PREPROC_BUILTIN_ARGUMENT,
                N00B_TEXT_THE_ARGUMENT_OF_MUST_BE,
                N00BB_ARGS(ARG_TEXT(name)));
            return false;
        }
        uint64_t bit = 0;
        *out = (pp_value_t){.kind = PP_BOOL,
            .as.boolean = core_target_feature_named(argument, &bit)
                && (target.enabled_features & bit) != 0};
        return true;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("debug_enabled"))) {
        *out = (pp_value_t){.kind = PP_BOOL,
            .as.boolean = !ctx->options || !ctx->options->release_mode};
        return true;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("preproc_utc_year"))) PP_INT(ctx->utc_time.tm_year + 1900);
    if (core_string_eq(name, CORE_STRING_STATIC("preproc_utc_month"))) PP_INT(ctx->utc_time.tm_mon + 1);
    if (core_string_eq(name, CORE_STRING_STATIC("preproc_utc_day"))) PP_INT(ctx->utc_time.tm_mday);
    if (core_string_eq(name, CORE_STRING_STATIC("preproc_utc_hour"))) PP_INT(ctx->utc_time.tm_hour);
    if (core_string_eq(name, CORE_STRING_STATIC("preproc_utc_minute"))) PP_INT(ctx->utc_time.tm_min);
    if (core_string_eq(name, CORE_STRING_STATIC("preproc_utc_second"))) PP_INT(ctx->utc_time.tm_sec);
    if (core_string_eq(name, CORE_STRING_STATIC("target_os_major"))
        || core_string_eq(name, CORE_STRING_STATIC("target_os_minor"))
        || core_string_eq(name, CORE_STRING_STATIC("target_os_patch"))) {
#if defined(__APPLE__) && defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__)
        core_target_desc_t os_target;
        if (!n00bb_cross_target(&os_target)) {
            int version = __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__;
            if (core_string_eq(name, CORE_STRING_STATIC("target_os_major"))) PP_INT(version / 10000);
            if (core_string_eq(name, CORE_STRING_STATIC("target_os_minor"))) PP_INT((version / 100) % 100);
            PP_INT(version % 100);
        }
#endif
        pp_error(ctx, call, N00B_DIAG_PREPROC_TARGET_QUERY_UNAVAILABLE,
            N00B_TEXT_HAS_NO_VALUE_FOR_THIS,
            N00BB_ARGS(ARG_TEXT(name)));
        return false;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("n00b_major"))) PP_INT(0);
    if (core_string_eq(name, CORE_STRING_STATIC("n00b_minor"))) PP_INT(1);
    if (core_string_eq(name, CORE_STRING_STATIC("n00b_patch"))) PP_INT(0);
    if (core_string_eq(name, CORE_STRING_STATIC("n00b_impl"))) PP_STRING("n00bb");
    if (core_string_eq(name, CORE_STRING_STATIC("source_dir"))) {
        core_string_t path = core_source_file_path(&ctx->unit->source);
        core_string_t resolved = core_os_real_path(path);
        int64_t slash = resolved.data
            ? core_string_rfind_byte(resolved, '/') : -1;
        int64_t backslash = resolved.data
            ? core_string_rfind_byte(resolved, '\\') : -1;
        if (backslash > slash) slash = backslash;
        if (slash < 0) {
            core_free(resolved.data);
            pp_error(ctx, call, N00B_DIAG_PREPROC_NO_SOURCE_DIR,
                N00B_TEXT_SOURCE_DIR_HAS_NO_VALUE,
                N00BB_NO_ARGS);
            return false;
        }
        resolved.u8_bytes = (size_t)slash;
        resolved.data[slash] = 0;
        *out = (pp_value_t){.kind = PP_STRING,
            .as.string = own_string(ctx, resolved)};
        return true;
    }
#undef PP_INT
#undef PP_STRING

    if (needs_string && !arg) {
        pp_error(ctx, call, N00B_DIAG_PREPROC_BUILTIN_ARGUMENT,
            N00B_TEXT_TAKES_ONE_STRING_ARGUMENT,
            N00BB_ARGS(ARG_TEXT(name)));
        return false;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("preproc_env"))
        || core_string_eq(name, CORE_STRING_STATIC("preproc_env_defines"))) {
        core_string_t value = core_os_environment(argument.data ? argument
                                                  : CORE_STRING_STATIC(""));
        bool defines = value.data != nullptr;
        if (core_string_eq(name, CORE_STRING_STATIC("preproc_env_defines"))) {
            core_free(value.data);
            *out = (pp_value_t){.kind = PP_BOOL, .as.boolean = defines};
        }
        else
            *out = (pp_value_t){.kind = PP_STRING,
                .as.string = own_string(ctx, defines ? value
                    : core_string_dup(CORE_STRING_STATIC("")))};
        return true;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("preproc_defines"))
        || core_string_eq(name, CORE_STRING_STATIC("preproc_value"))) {
        core_string_t raw = {0};
        bool defined = find_external_definition(ctx, argument, &raw);
        if (core_string_eq(name, CORE_STRING_STATIC("preproc_defines"))) {
            *out = (pp_value_t){.kind = PP_BOOL, .as.boolean = defined};
            return true;
        }
        if (!defined) {
            pp_error(ctx, call, N00B_DIAG_PREPROC_UNDEFINED_VALUE,
                N00B_TEXT_NO_VALUE_WAS_SUPPLIED_FOR,
                N00BB_ARGS(ARG_TEXT(argument)));
            n00bb_report_help(core_translation_unit_diagnostics(ctx->unit),
                N00B_TEXT_PASS_DEFINE_VALUE_OR_TEST,
                N00BB_ARGS(ARG_TEXT(argument), ARG_TEXT(argument)));
            return false;
        }
        if (core_string_eq(raw, CORE_STRING_STATIC("true"))
            || core_string_eq(raw, CORE_STRING_STATIC("false"))) {
            *out = (pp_value_t){.kind = PP_BOOL,
                .as.boolean = core_string_eq(raw, CORE_STRING_STATIC("true"))};
            return true;
        }
        __int128 integer;
        if (parse_integer(raw, &integer)) {
            *out = (pp_value_t){.kind = PP_INT, .as.integer = integer};
            return true;
        }
        if (integer_syntax(raw)) {
            pp_error(ctx, call, N00B_DIAG_PREPROC_DEFINE_RANGE,
                N00B_TEXT_THE_VALUE_SUPPLIED_FOR_DOES,
                N00BB_ARGS(ARG_TEXT(raw), ARG_TEXT(argument)));
            return false;
        }
        double real = 0;
        size_t consumed = 0;
        errno = 0;
        bool float_value = core_string_parse_f64(raw, &real, &consumed)
            && consumed == raw.u8_bytes
            && (core_string_find_byte(raw, '.') >= 0
                || core_string_find_byte(raw, 'e') >= 0
                || core_string_find_byte(raw, 'E') >= 0);
        if (float_value) {
            if (errno == ERANGE || !isfinite(real)) {
                pp_error(ctx, call, N00B_DIAG_PREPROC_DEFINE_RANGE,
                    N00B_TEXT_THE_VALUE_SUPPLIED_FOR_IS,
                    N00BB_ARGS(ARG_TEXT(raw), ARG_TEXT(argument)));
                return false;
            }
            *out = (pp_value_t){.kind = PP_FLOAT, .as.real = real};
            return true;
        }
        if (raw.u8_bytes && raw.data[0] == '"') {
            core_string_t decoded;
            if (!decode_quoted_string(ctx, raw, &decoded)) return false;
            *out = (pp_value_t){.kind = PP_STRING, .as.string = decoded};
        }
        else *out = (pp_value_t){.kind = PP_STRING,
            .as.string = own_string(ctx, core_string_from_raw(raw.data,
                (int64_t)raw.u8_bytes))};
        return true;
    }
    pp_error(ctx, call, N00B_DIAG_PREPROC_UNKNOWN_FUNCTION,
        N00B_TEXT_CANNOT_BE_CALLED_IN_A,
        N00BB_ARGS(ARG_TEXT(name)));
    return false;
}

static bool
eval_expr(pp_context_t *ctx, parse_tree_t *node, pp_value_t *out)
{
    if (!node) return false;
    if (core_tree_is_leaf(node)) return eval_leaf_identifier(ctx, node, out);

    core_string_t name = node_name(ctx->grammar, node);
    if (is_literal_node(ctx->grammar, node)) {
        if (parse_literal(ctx, node, out)) return true;
        core_string_t literal = node_text(ctx, node);
        pp_error(ctx, node, N00B_DIAG_PREPROC_EXPRESSION_FORM,
            N00B_TEXT_CANNOT_BE_USED_IN_A_2,
            N00BB_ARGS(ARG_TEXT(literal)));
        return false;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("primary"))) {
        if (core_tree_num_children(node) != 1) goto invalid;
        parse_tree_t *child = core_tree_child(node, 0);
        if (core_tree_is_leaf(child)) return eval_leaf_identifier(ctx, child, out);
        return eval_expr(ctx, child, out);
    }
    if (core_string_eq(name, CORE_STRING_STATIC("tuple-or-paren"))) {
        if (core_tree_node_value(node).rule_index == 1) {
            parse_tree_t *inner = parse_tree_find_direct_child_by_nt_name(
                ctx->grammar, node, CORE_STRING_STATIC("expression"));
            if (inner) return eval_expr(ctx, inner, out);
        }
        goto invalid;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("postfix-expr"))) {
        if (core_tree_num_children(node) == 1)
            return eval_expr(ctx, core_tree_child(node, 0), out);
        if (postfix_has_token(node, CORE_STRING_STATIC("."))) {
            pp_lookup_t lookup = qualified_binding_lookup(ctx, node, out);
            if (lookup == PP_LOOKUP_FOUND) return true;
            if (lookup == PP_LOOKUP_AMBIGUOUS) {
                core_string_t qualified = node_text(ctx, node);
                pp_error(ctx, node, N00B_DIAG_PREPROC_AMBIGUOUS_NAME,
                    N00B_TEXT_THE_MODULE_NAMED_IN_MATCHES,
                    N00BB_ARGS(ARG_TEXT(qualified)));
                n00bb_report_help(core_translation_unit_diagnostics(ctx->unit),
                    N00B_TEXT_INCLUDE_ITS_PACKAGE_PATH,
                    N00BB_NO_ARGS);
                return false;
            }
            core_string_t qualified = node_text(ctx, node);
            pp_error(ctx, node, N00B_DIAG_PREPROC_NOT_CONST,
                N00B_TEXT_CANNOT_BE_USED_IN_A,
                N00BB_ARGS(ARG_TEXT(qualified)));
            n00bb_report_note(core_translation_unit_diagnostics(ctx->unit),
                N00B_TEXT_ONLY_CONST_VALUES_WITH_COMPILE,
                N00BB_NO_ARGS);
            return false;
        }
        if (postfix_has_token(node, CORE_STRING_STATIC("(")))
            return eval_builtin(ctx, node, out);
        goto invalid;
    }
    if (core_tree_num_children(node) == 1) {
        parse_tree_t *child = core_tree_child(node, 0);
        if (!core_tree_is_leaf(child)) return eval_expr(ctx, child, out);
    }

    if (core_string_eq(name, CORE_STRING_STATIC("unary-expr"))) {
        if (core_tree_num_children(node) == 2) {
            core_string_t op = canonical_logical_spelling(
                first_leaf_text(ctx, core_tree_child(node, 0)));
            if (core_string_eq(op, CORE_STRING_STATIC("-"))) {
                core_string_t literal_text;
                __int128 signed_value;
                if (integer_literal_text(ctx, core_tree_child(node, 1),
                                         &literal_text)
                    && !parse_integer(literal_text, &signed_value)
                    && parse_negated_integer_literal(literal_text,
                                                     &signed_value)) {
                    *out = (pp_value_t){.kind = PP_INT,
                                        .as.integer = signed_value};
                    return true;
                }
            }
            pp_value_t operand;
            if (!eval_expr(ctx, core_tree_child(node, 1), &operand)) return false;
            if (ctx->type_only) {
                pp_kind_t result = PP_INVALID;
                if (core_string_eq(op, CORE_STRING_STATIC("!"))
                    && (operand.kind == PP_BOOL || operand.kind == PP_ANY))
                    result = PP_BOOL;
                else if ((core_string_eq(op, CORE_STRING_STATIC("+"))
                          || core_string_eq(op, CORE_STRING_STATIC("-")))
                         && (operand.kind == PP_INT
                             || operand.kind == PP_FLOAT
                             || operand.kind == PP_ANY))
                    result = operand.kind;
                if (result == PP_INVALID) {
                    pp_error(ctx, node, N00B_DIAG_PREPROC_OPERAND_TYPE,
                        N00B_TEXT_OPERATOR_CANNOT_BE_APPLIED_TO,
                        N00BB_ARGS(ARG_TEXT(op)));
                    return false;
                }
                *out = (pp_value_t){.kind = result};
                return true;
            }
            if (core_string_eq(op, CORE_STRING_STATIC("!")) && operand.kind == PP_BOOL)
                *out = (pp_value_t){.kind = PP_BOOL, .as.boolean = !operand.as.boolean};
            else if (core_string_eq(op, CORE_STRING_STATIC("+"))
                     && (operand.kind == PP_INT || operand.kind == PP_FLOAT))
                *out = operand;
            else if (core_string_eq(op, CORE_STRING_STATIC("-")) && operand.kind == PP_FLOAT)
                *out = (pp_value_t){.kind = PP_FLOAT, .as.real = -operand.as.real};
            else if (core_string_eq(op, CORE_STRING_STATIC("-")) && operand.kind == PP_INT) {
                if (operand.as.integer == -((__int128)(((unsigned __int128)1 << 127) - 1)) - 1) {
                    pp_error(ctx, node, N00B_DIAG_PREPROC_OVERFLOW,
                        N00B_TEXT_NEGATING_THIS_VALUE_OVERFLOWS_A,
                        N00BB_NO_ARGS);
                    return false;
                }
                *out = (pp_value_t){.kind = PP_INT, .as.integer = -operand.as.integer};
            }
            else {
                pp_error(ctx, node, N00B_DIAG_PREPROC_OPERAND_TYPE,
                    N00B_TEXT_OPERATOR_CANNOT_BE_APPLIED_TO,
                    N00BB_ARGS(ARG_TEXT(op)));
                return false;
            }
            return true;
        }
        if (core_tree_num_children(node) == 1)
            return eval_expr(ctx, core_tree_child(node, 0), out);
    }

    if (binary_operator(ctx, node)) {
        pp_value_t left, right;
        parse_tree_t *operator_node = core_tree_child(node, 1);
        core_string_t op = canonical_logical_spelling(
            first_leaf_text(ctx, operator_node));
        if (!eval_expr(ctx, core_tree_child(node, 0), &left)) return false;
        if (!ctx->type_only && core_string_eq(op, CORE_STRING_STATIC("and"))
            && left.kind == PP_BOOL && !left.as.boolean) {
            *out = left;
            return true;
        }
        if (!ctx->type_only && core_string_eq(op, CORE_STRING_STATIC("or"))
            && left.kind == PP_BOOL && left.as.boolean) {
            *out = left;
            return true;
        }
        if (!eval_expr(ctx, core_tree_child(node, 2), &right)) return false;
        if (ctx->type_only) {
            pp_kind_t result = binary_result_kind(op, left.kind, right.kind);
            if (result == PP_INVALID) {
                pp_error(ctx, node, N00B_DIAG_PREPROC_OPERAND_TYPE,
                    N00B_TEXT_OPERATOR_CANNOT_BE_APPLIED_TO_2,
                    N00BB_ARGS(ARG_TEXT(op)));
                return false;
            }
            *out = (pp_value_t){.kind = result};
            return true;
        }
        if (left.kind == PP_BOOL && right.kind == PP_BOOL) {
            if (core_string_eq(op, CORE_STRING_STATIC("and")))
                *out = (pp_value_t){.kind = PP_BOOL,
                    .as.boolean = left.as.boolean && right.as.boolean};
            else if (core_string_eq(op, CORE_STRING_STATIC("or")))
                *out = (pp_value_t){.kind = PP_BOOL,
                    .as.boolean = left.as.boolean || right.as.boolean};
            else if (core_string_eq(op, CORE_STRING_STATIC("==")))
                *out = (pp_value_t){.kind = PP_BOOL,
                    .as.boolean = left.as.boolean == right.as.boolean};
            else if (core_string_eq(op, CORE_STRING_STATIC("!=")))
                *out = (pp_value_t){.kind = PP_BOOL,
                    .as.boolean = left.as.boolean != right.as.boolean};
            else goto type_error;
            return true;
        }
        if (left.kind == PP_STRING && right.kind == PP_STRING
            && core_string_eq(op, CORE_STRING_STATIC("+"))) {
            if (left.as.string.u8_bytes
                > SIZE_MAX - right.as.string.u8_bytes) {
                pp_error(ctx, node, N00B_DIAG_PREPROC_OVERFLOW,
                    N00B_TEXT_STATIC_STRING_TOO_LARGE, N00BB_NO_ARGS);
                return false;
            }
            core_buffer_t *joined = core_buffer_empty();
            core_buffer_append_string(joined, left.as.string);
            core_buffer_append_string(joined, right.as.string);
            *out = (pp_value_t){.kind = PP_STRING,
                .as.string = own_string(ctx, core_buffer_take_string(joined))};
            return true;
        }
        if (left.kind == PP_STRING && right.kind == PP_STRING
            && (core_string_eq(op, CORE_STRING_STATIC("=="))
                || core_string_eq(op, CORE_STRING_STATIC("!=")))) {
            bool equal = core_string_eq(left.as.string, right.as.string);
            *out = (pp_value_t){.kind = PP_BOOL,
                .as.boolean = core_string_eq(op, CORE_STRING_STATIC("==")) ? equal : !equal};
            return true;
        }
        if (left.kind == PP_FLOAT && right.kind == PP_FLOAT) {
            double a = left.as.real, b = right.as.real;
            if (comparison_result(op, a < b, a == b, a > b, out)) {}
            else if (core_string_eq(op, CORE_STRING_STATIC("+"))) *out = (pp_value_t){.kind=PP_FLOAT,.as.real=a+b};
            else if (core_string_eq(op, CORE_STRING_STATIC("-"))) *out = (pp_value_t){.kind=PP_FLOAT,.as.real=a-b};
            else if (core_string_eq(op, CORE_STRING_STATIC("*"))) *out = (pp_value_t){.kind=PP_FLOAT,.as.real=a*b};
            else if (core_string_eq(op, CORE_STRING_STATIC("/"))) *out = (pp_value_t){.kind=PP_FLOAT,.as.real=a/b};
            else goto type_error;
            return true;
        }
        if (left.kind == PP_INT && right.kind == PP_INT) {
            __int128 a = left.as.integer, b = right.as.integer, result = 0;
            bool overflow = false;
            if (!comparison_result(op, a < b, a == b, a > b, out)) {
                if (core_string_eq(op, CORE_STRING_STATIC("+"))) overflow = __builtin_add_overflow(a,b,&result);
                else if (core_string_eq(op, CORE_STRING_STATIC("-"))) overflow = __builtin_sub_overflow(a,b,&result);
                else if (core_string_eq(op, CORE_STRING_STATIC("*"))) overflow = __builtin_mul_overflow(a,b,&result);
                else if (core_string_eq(op, CORE_STRING_STATIC("/"))) {
                    if (!b) goto arithmetic_error;
                    if (a == -((__int128)(((unsigned __int128)1 << 127)-1))-1 && b == -1) overflow = true;
                    else result = a / b;
                }
                else if (core_string_eq(op, CORE_STRING_STATIC("%"))) {
                    if (!b) goto arithmetic_error;
                    if (a == int128_minimum() && b == -1)
                        overflow = true;
                    else result = a % b;
                }
                else if (core_string_eq(op, CORE_STRING_STATIC("&"))) result = a & b;
                else if (core_string_eq(op, CORE_STRING_STATIC("|"))) result = a | b;
                else if (core_string_eq(op, CORE_STRING_STATIC("^"))) result = a ^ b;
                else if (core_string_eq(op, CORE_STRING_STATIC("<<")) || core_string_eq(op, CORE_STRING_STATIC(">>"))) {
                    if (b < 0 || b >= 128) goto arithmetic_error;
                    unsigned shift = (unsigned)b;
                    if (core_string_eq(op, CORE_STRING_STATIC("<<"))) {
                        if (!checked_left_shift(a, shift, &result))
                            goto arithmetic_error;
                    }
                    else result = a >= 0 ? a >> shift
                        : -1 - ((-1 - a) >> shift);
                }
                else goto type_error;
                if (overflow) goto arithmetic_error;
                *out = (pp_value_t){.kind = PP_INT, .as.integer = result};
            }
            return true;
        }
        goto type_error;
    }

invalid:
    {
        core_string_t text = node_text(ctx, node);
        pp_error(ctx, node, N00B_DIAG_PREPROC_EXPRESSION_FORM,
            N00B_TEXT_CANNOT_BE_USED_IN_A,
            N00BB_ARGS(ARG_TEXT(text)));
    }
    return false;
type_error:
    {
        core_string_t text = node_text(ctx, node);
        pp_error(ctx, node, N00B_DIAG_PREPROC_OPERAND_TYPE,
            N00B_TEXT_APPLIES_AN_OPERATOR_TO_VALUES,
            N00BB_ARGS(ARG_TEXT(text)));
    }
    return false;
arithmetic_error:
    {
        core_string_t text = node_text(ctx, node);
        pp_error(ctx, node, N00B_DIAG_PREPROC_OVERFLOW,
            N00B_TEXT_OVERFLOWS_A_128_BIT_INTEGER,
            N00BB_ARGS(ARG_TEXT(text)));
    }
    return false;
}

static void
remember_const(pp_context_t *ctx, parse_tree_t *decl)
{
    parse_tree_t *prefix = parse_tree_find_direct_child_by_nt_name(
        ctx->grammar, decl, CORE_STRING_STATIC("declaration-prefix"));
    core_string_t binding_kind = first_leaf_text(ctx,
        parse_tree_find_direct_child_by_nt_name(ctx->grammar, prefix,
            CORE_STRING_STATIC("binding-kind")));
    bool is_const = core_string_eq(binding_kind, CORE_STRING_STATIC("const"));
    parse_tree_t *list = parse_tree_find_direct_child_by_nt_name(
        ctx->grammar, decl, CORE_STRING_STATIC("sym-decl-list"));
    if (!list) return;
    for (size_t i = 0; i < core_tree_num_children(list); i++) {
        parse_tree_t *sym = core_tree_child(list, i);
        if (!is_name(ctx->grammar, sym, "sym-decl")) continue;
        if (!core_tree_num_children(sym)) continue;
        parse_tree_t *id = core_tree_child(sym, 0);
        core_string_t name = leaf_text(ctx, id);
        if (core_string_eq(name, CORE_STRING_STATIC("_"))) continue;
        parse_tree_t *expr = nullptr;
        parse_tree_t *type = parse_tree_find_direct_child_by_nt_name(
            ctx->grammar, sym, CORE_STRING_STATIC("type-spec"));
        for (size_t k = 1; k < core_tree_num_children(sym); k++)
            if (is_name(ctx->grammar, core_tree_child(sym, k), "expression"))
                expr = core_tree_child(sym, k);
        pp_binding_t binding = {
            .name = own_string(ctx, core_string_dup(name)),
            .module = own_string(ctx, core_string_dup(
                ctx->unit->module.identifier)),
            .declaration = sym,
        };
        if (is_const && expr) {
            pp_kind_t initializer_kind = const_literal_kind(ctx, expr);
            bool type_matches = initializer_kind != PP_INVALID;
            if (type && type_matches) {
                pp_kind_t declared_kind = primitive_annotation_kind(ctx, type);
                type_matches = declared_kind != PP_INVALID
                    && declared_kind == initializer_kind;
            }
            if (type_matches && literal_initializer_shape(ctx, expr)
                && const_integer_representable(ctx, expr)) {
                pp_value_t value;
                if (eval_expr(ctx, expr, &value)
                    && (value.kind == PP_BOOL || value.kind == PP_INT
                        || value.kind == PP_FLOAT || value.kind == PP_STRING)) {
                    binding.value = value;
                    binding.eligible = true;
                }
            }
        }
        core_list_push(ctx->bindings, binding);
    }
}

typedef struct {
    const char *body;
    const char *else_when;
    const char *otherwise;
} when_form_t;

static const when_form_t body_when = {"body", "else-when-clause",
                                      "ctime-else"};
static const when_form_t top_when = {"top-when-body", "top-else-when-clause",
                                     "top-ctime-else"};

static core_string_t
when_name(const char *name)
{
    return core_string_borrow(name, strlen(name));
}

static parse_tree_t *
selected_when_body(pp_context_t *ctx, parse_tree_t *when,
                   const when_form_t *form)
{
    parse_tree_t *condition = nullptr;
    parse_tree_t *body = nullptr;
    for (size_t i = 0; i < core_tree_num_children(when); i++) {
        parse_tree_t *child = core_tree_child(when, i);
        if (is_name(ctx->grammar, child, "expression") && !condition)
            condition = child;
        else if (node_named(ctx->grammar, child, when_name(form->body))
                 && !body)
            body = child;
    }
    if (!condition || !body) return nullptr;
    bool selected;
    if (!evaluate_when_condition(ctx, condition, &selected)) return nullptr;
    if (selected) return body;

    parse_tree_t *else_when_group = core_tree_num_children(when) > 3
        ? core_tree_child(when, 3) : nullptr;
    for (size_t i = 0; else_when_group
            && i < core_tree_num_children(else_when_group); i++) {
        parse_tree_t *clause = core_tree_child(else_when_group, i);
        if (!node_named(ctx->grammar, clause, when_name(form->else_when)))
            continue;
        parse_tree_t *clause_condition = parse_tree_find_direct_child_by_nt_name(
            ctx->grammar, clause, CORE_STRING_STATIC("expression"));
        parse_tree_t *clause_body = parse_tree_find_direct_child_by_nt_name(
            ctx->grammar, clause, when_name(form->body));
        if (!clause_condition || !clause_body) continue;
        if (!evaluate_when_condition(ctx, clause_condition, &selected))
            return nullptr;
        if (selected) return clause_body;
    }

    parse_tree_t *else_group = core_tree_num_children(when) > 4
        ? core_tree_child(when, 4) : nullptr;
    parse_tree_t *else_clause = else_group
        && core_tree_num_children(else_group) == 1
            ? core_tree_child(else_group, 0) : nullptr;
    if (node_named(ctx->grammar, else_clause, when_name(form->otherwise)))
        return parse_tree_find_direct_child_by_nt_name(ctx->grammar,
            else_clause, when_name(form->body));
    return nullptr;
}

bool
n00bb_preprocessor_builtin_name(core_string_t name)
{
#define S CORE_STRING_STATIC
    static const core_string_t names[] = {
        S("target_os"), S("target_os_major"), S("target_os_minor"),
        S("target_os_patch"), S("target_arch"), S("target_alu"),
        S("target_is_little_endian"), S("target_feature"),
        S("debug_enabled"),
        S("preproc_utc_year"), S("preproc_utc_month"), S("preproc_utc_day"),
        S("preproc_utc_hour"), S("preproc_utc_minute"),
        S("preproc_utc_second"), S("n00b_major"), S("n00b_minor"),
        S("n00b_patch"), S("n00b_impl"), S("source_dir"), S("preproc_env"),
        S("preproc_env_defines"), S("preproc_defines"), S("preproc_value"),
        S("compile_warning"), S("compile_error"),
    };
#undef S
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (core_string_eq(name, names[i])) return true;
    return false;
}

static bool
evaluate_when_condition(pp_context_t *ctx, parse_tree_t *condition,
                        bool *selected)
{
    if (!validate_expr_forms(ctx, condition)) return false;
    pp_value_t value;
    if (!eval_expr(ctx, condition, &value) || ctx->failed) return false;

    pp_value_t inferred;
    size_t owned_mark = ctx->owned_strings.len;
    ctx->type_only = true;
    bool typed = eval_expr(ctx, condition, &inferred);
    ctx->type_only = false;
    for (size_t i = owned_mark; i < ctx->owned_strings.len; i++)
        core_free(ctx->owned_strings.data[i].data);
    ctx->owned_strings.len = owned_mark;
    if (!typed || ctx->failed) return false;
    if (value.kind != PP_BOOL) {
        pp_error(ctx, condition, N00B_DIAG_WHEN_CONDITION_NOT_BOOL,
            N00B_TEXT_THIS_WHEN_CONDITION_IS_NOT,
            N00BB_NO_ARGS);
        return false;
    }
    *selected = value.as.boolean;
    return true;
}

static bool
validate_expr_forms(pp_context_t *ctx, parse_tree_t *node)
{
#define S CORE_STRING_STATIC
    static const core_string_t allowed[] = {
        S("expression"), S("or-expr"), S("and-expr"), S("or-rhs"),
        S("and-rhs"), S("equality-expr"), S("compare-expr"),
        S("bitor-expr"), S("bitxor-expr"), S("bitand-expr"),
        S("shift-expr"), S("add-expr"), S("mul-expr"), S("unary-expr"),
        S("postfix-expr"), S("primary"), S("literal-expr"),
        S("tuple-or-paren"), S("simple-lit"), S("bool-lit"), S("int-lit"),
        S("float-lit"), S("string-lit"), S("call-args"),
        S("positional-args"), S("equality-op"), S("compare-op"),
        S("plus-op"), S("minus-op"), S("multiply-op"), S("divide-op"),
        S("remainder-op"), S("amp-op"), S("pipe-op"), S("xor-op"),
        S("left-shift-op"), S("right-shift-op"), S("or-op"), S("and-op"),
        S("not-op"), S("nil-keyword"),
    };
#undef S
    if (!node || core_tree_is_leaf(node)) return true;
    core_string_t name = node_name(ctx->grammar, node);
    if (!name.data) {
        for (size_t i = 0; i < core_tree_num_children(node); i++)
            if (!validate_expr_forms(ctx, core_tree_child(node, i)))
                return false;
        return true;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("effect-query"))) {
        pp_error(ctx, node, N00B_DIAG_EFFECT_QUESTION_IN_WHEN,
                 N00B_TEXT_QUERY_IN_WHEN, N00BB_NO_ARGS);
        n00bb_report_help(core_translation_unit_diagnostics(ctx->unit),
                          N00B_TEXT_USE_IF_FOR_QUERY, N00BB_NO_ARGS);
        return false;
    }
    bool permitted = false;
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
        if (core_string_eq(name, allowed[i])) {
            permitted = true;
            break;
        }
    }
    if (!permitted) {
        core_string_t text = node_text(ctx, node);
        pp_error(ctx, node, N00B_DIAG_PREPROC_EXPRESSION_FORM,
            N00B_TEXT_CANNOT_BE_USED_IN_A,
            N00BB_ARGS(ARG_TEXT(text)));
        return false;
    }

    if (is_name(ctx->grammar, node, "postfix-expr")) {
        parse_tree_t *operator = nullptr;
        for (size_t i = 0; i < core_tree_num_children(node); i++) {
            parse_tree_t *part = core_tree_child(node, i);
            if (!core_tree_is_leaf(part)) continue;
            if (parse_tree_leaf_is(part, CORE_STRING_STATIC("."))
                || parse_tree_leaf_is(part, CORE_STRING_STATIC("("))
                || parse_tree_leaf_is(part, CORE_STRING_STATIC("["))
                || parse_tree_leaf_is(part, CORE_STRING_STATIC("!"))) {
                operator = part;
                break;
            }
        }
        if (operator && core_tree_is_leaf(operator)
            && parse_tree_leaf_is(operator, CORE_STRING_STATIC("."))) {
            core_buffer_t *chain = core_buffer_empty();
            bool valid = collect_name_chain(ctx, node, chain);
            core_buffer_free(chain);
            if (!valid) {
                core_string_t text = node_text(ctx, node);
                pp_error(ctx, node, N00B_DIAG_PREPROC_EXPRESSION_FORM,
                    N00B_TEXT_CANNOT_BE_USED_IN_A_3,
                    N00BB_ARGS(ARG_TEXT(text)));
                return false;
            }
        }
        else if (operator && core_tree_is_leaf(operator)
                 && parse_tree_leaf_is(operator,
                                       CORE_STRING_STATIC("("))) {
            core_buffer_t *callee = core_buffer_empty();
            bool named = core_tree_num_children(node)
                && collect_name_chain(ctx, core_tree_child(node, 0), callee);
            core_string_t callee_name = core_string_borrow(callee->data,
                                                           callee->byte_len);
            bool valid = named && n00bb_preprocessor_builtin_name(callee_name);
            core_buffer_free(callee);
            if (!valid) {
                core_string_t text = node_text(ctx, node);
                pp_error(ctx, node, N00B_DIAG_PREPROC_UNKNOWN_FUNCTION,
                    N00B_TEXT_CALLS_A_FUNCTION_THAT_IS,
                    N00BB_ARGS(ARG_TEXT(text)));
                return false;
            }
        }
        else if (operator && core_tree_is_leaf(operator)
                 && (parse_tree_leaf_is(operator, CORE_STRING_STATIC("["))
                     || parse_tree_leaf_is(operator,
                                           CORE_STRING_STATIC("!")))) {
            core_string_t text = node_text(ctx, node);
            pp_error(ctx, node, N00B_DIAG_PREPROC_EXPRESSION_FORM,
                N00B_TEXT_CANNOT_BE_USED_IN_A_4,
                N00BB_ARGS(ARG_TEXT(text)));
            return false;
        }
    }
    if (is_name(ctx->grammar, node, "unary-expr")) {
        size_t count = core_tree_num_children(node);
        bool allowed = count == 1;
        if (count == 2) {
            core_string_t op = canonical_logical_spelling(
                first_leaf_text(ctx, core_tree_child(node, 0)));
            allowed = core_string_eq(op, CORE_STRING_STATIC("!"))
                || core_string_eq(op, CORE_STRING_STATIC("-"))
                || core_string_eq(op, CORE_STRING_STATIC("+"));
        }
        if (!allowed) {
            core_string_t text = node_text(ctx, node);
            pp_error(ctx, node, N00B_DIAG_PREPROC_EXPRESSION_FORM,
                N00B_TEXT_CANNOT_BE_USED_IN_A_5,
                N00BB_ARGS(ARG_TEXT(text)));
            return false;
        }
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!validate_expr_forms(ctx, core_tree_child(node, i)))
            return false;
    return true;
}

static core_string_t
builtin_name(pp_context_t *ctx, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return (core_string_t){0};
    if (is_name(ctx->grammar, node, "postfix-expr")) {
        if (core_tree_num_children(node) < 3
            || !parse_tree_leaf_is(core_tree_child(node, 1),
                                   CORE_STRING_STATIC("(")))
            return (core_string_t){0};
        parse_tree_t *callee = core_tree_child(node, 0);
        while (callee && !core_tree_is_leaf(callee)
               && core_tree_num_children(callee) == 1)
            callee = core_tree_child(callee, 0);
        return callee && core_tree_is_leaf(callee)
            ? leaf_text(ctx, callee) : (core_string_t){0};
    }
    if (core_tree_num_children(node) != 1) return (core_string_t){0};
    return builtin_name(ctx, core_tree_child(node, 0));
}

static core_string_t
format_integer(__int128 value)
{
    core_buffer_t *buffer = core_buffer_empty();
    ir_int_append(buffer, value);
    return core_buffer_take_string(buffer);
}

static core_string_t
format_string_literal(core_string_t value)
{
    core_buffer_t *buffer = core_buffer_empty();
    core_buffer_putc(buffer, '"');
    for (size_t i = 0; i < value.u8_bytes; i++) {
        unsigned char c = (unsigned char)value.data[i];
        if (c == '\\' || c == '"') {
            core_buffer_putc(buffer, '\\');
            core_buffer_putc(buffer, (char)c);
        }
        else if (c == '\n') core_buffer_puts(buffer, "\\n");
        else if (c == '\r') core_buffer_puts(buffer, "\\r");
        else if (c == '\t') core_buffer_puts(buffer, "\\t");
        else if (c == '\0') core_buffer_puts(buffer, "\\0");
        else if (c < 0x20 || c == 0x7f) {
            core_buffer_printf(buffer, "\\x%02x", c);
        }
        else core_buffer_putc(buffer, (char)c);
    }
    core_buffer_putc(buffer, '"');
    size_t length = buffer->byte_len;
    char *data = core_buffer_take(buffer);
    return core_string_borrow(data, length);
}

static void
anchor_synthetic_tokens(parse_tree_t *node, const parse_token_info_t *source,
                        const parse_token_info_t *end)
{
    if (!node) return;
    if (core_tree_is_leaf(node)) {
        parse_token_info_t *token = core_tree_leaf_value(node);
        parse_token_copy_location(token, source);
        if (end) {
            parse_token_set_span(token, parse_token_start_byte(source),
                                 parse_token_end_byte(end));
            if (!parse_token_source(token))
                parse_token_set_position(token, parse_token_line(source),
                                         parse_token_column(source),
                                         parse_token_endline(end),
                                         parse_token_endcol(end));
        }
        return;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        anchor_synthetic_tokens(core_tree_child(node, i), source, end);
}

static parse_tree_t *
make_value_literal(pp_context_t *ctx, pp_value_t value)
{
    core_string_t text = {0};
    int32_t simple_rule = 0;
    int64_t token_id = 0;
    parse_tree_t *literal = nullptr;
    if (value.kind == PP_BOOL) {
        text = value.as.boolean ? CORE_STRING_STATIC("true")
                                : CORE_STRING_STATIC("false");
        token_id = parse_terminal_id(ctx->grammar, text);
        parse_tree_t *bool_node = parse_tree_make_nt(
            ctx->grammar, CORE_STRING_STATIC("bool-lit"),
            value.as.boolean ? 0 : 1);
        parse_tree_t *token = parse_tree_make_synthetic_token(token_id, text);
        if (!bool_node || !token || !core_tree_add_child(bool_node, token)) {
            parse_tree_free(bool_node);
            parse_tree_free(token);
            return nullptr;
        }
        literal = bool_node;
        simple_rule = 5;
    }
    else if (value.kind == PP_INT) {
        text = format_integer(value.as.integer);
        token_id = parse_terminal_id(ctx->grammar, CORE_STRING_STATIC("INT_LIT"));
        simple_rule = 0;
    }
    else if (value.kind == PP_FLOAT) {
        if (!isfinite(value.as.real)) return nullptr;
        char number[64];
        int length = snprintf(number, sizeof(number), "%.17g", value.as.real);
        if (length <= 0 || (size_t)length >= sizeof(number)) return nullptr;
        if (!memchr(number, '.', (size_t)length)
            && !memchr(number, 'e', (size_t)length)
            && !memchr(number, 'E', (size_t)length)) {
            if ((size_t)length + 2 >= sizeof(number)) return nullptr;
            number[length++] = '.';
            number[length++] = '0';
            number[length] = '\0';
        }
        text = core_string_from_raw(number, length);
        token_id = parse_terminal_id(ctx->grammar, CORE_STRING_STATIC("FLOAT_LIT"));
        simple_rule = 2;
    }
    else if (value.kind == PP_STRING) {
        text = format_string_literal(value.as.string);
        token_id = parse_terminal_id(ctx->grammar, CORE_STRING_STATIC("STRING_LIT"));
        simple_rule = 3;
    }
    else return nullptr;

    parse_tree_t *simple = parse_tree_make_nt(
        ctx->grammar, CORE_STRING_STATIC("simple-lit"), simple_rule);
    if (!literal) {
        parse_tree_t *token = parse_tree_make_synthetic_token(token_id, text);
        literal = token;
    }
    if (!simple || !literal || !core_tree_add_child(simple, literal)) {
        parse_tree_free(simple);
        parse_tree_free(literal);
        if (value.kind != PP_BOOL) core_free(text.data);
        return nullptr;
    }
    parse_tree_t *primary = parse_tree_make_nt(
        ctx->grammar, CORE_STRING_STATIC("primary"), 0);
    if (!primary || !core_tree_add_child(primary, simple)) {
        parse_tree_free(primary);
        parse_tree_free(simple);
        if (value.kind != PP_BOOL) core_free(text.data);
        return nullptr;
    }
    if (value.kind != PP_BOOL) core_free(text.data);
    return primary;
}

static bool
replace_builtin(pp_context_t *ctx, parse_visit_t *visit)
{
    parse_tree_t *node = visit->node;
    core_string_t name = builtin_name(ctx, node);
    if (!n00bb_preprocessor_builtin_name(name)
        || core_string_eq(name, CORE_STRING_STATIC("compile_warning"))
        || core_string_eq(name, CORE_STRING_STATIC("compile_error")))
        return false;
    pp_value_t value;
    if (!eval_builtin(ctx, node, &value)) return false;
    parse_tree_t *primary = make_value_literal(ctx, value);
    if (!primary) {
        pp_internal(ctx, node, "could not turn a compile-time value into a literal");
        return false;
    }
    parse_token_info_t *source = parse_tree_find_first_terminal(node);
    if (source) {
        parse_tree_t *last = parse_tree_scan_leaves(node, true,
                                                   nullptr, nullptr);
        parse_token_info_t *end = parse_node_token(last);
        anchor_synthetic_tokens(primary, source, end);
    }
    if (is_name(ctx->grammar, node, "primary")) {
        parse_tree_t *old = core_tree_remove_child(node, 0);
        parse_tree_free(old);
        core_tree_node_value(node).rule_index = 0;
        parse_tree_t *simple = core_tree_remove_child(primary, 0);
        parse_tree_free(primary);
        if (!core_tree_add_child(node, simple)) {
            parse_tree_free(simple);
            pp_internal(ctx, node, "could not rewrite a compile-time value as a literal");
            return false;
        }
        return true;
    }
    int32_t primary_rule = parse_grammar_single_child_rule(ctx->grammar,
        CORE_STRING_STATIC("postfix-expr"), CORE_STRING_STATIC("primary"));
    parse_tree_t *call = node;
    while (call && !core_tree_is_leaf(call)
           && !is_name(ctx->grammar, call, "postfix-expr")
           && core_tree_num_children(call) == 1)
        call = core_tree_child(call, 0);
    if (primary_rule < 0 || !call || core_tree_is_leaf(call)
        || !is_name(ctx->grammar, call, "postfix-expr")) {
        parse_tree_free(primary);
        pp_internal(ctx, node, "could not rewrite a compile-time value as a literal");
        return false;
    }
    while (core_tree_num_children(call))
        parse_tree_free(core_tree_remove_child(call, 0));
    core_tree_node_value(call).rule_index = primary_rule;
    if (!core_tree_add_child(call, primary)) {
        parse_tree_free(primary);
        pp_internal(ctx, node, "could not rewrite a compile-time value as a literal");
        return false;
    }
    return true;
}

static size_t
module_state_index(pp_context_t *ctx, core_translation_unit_t *unit)
{
    for (size_t i = 0; i < ctx->modules.len; i++)
        if (core_module_spec_eq(&ctx->modules.data[i].unit->module,
                                &unit->module))
            return i;
    return SIZE_MAX;
}

static void
mark_cycle_backedge(pp_context_t *ctx, size_t target)
{
    for (size_t i = ctx->module_stack.len; i > 0; i--) {
        size_t index = ctx->module_stack.data[i - 1];
        ctx->modules.data[index].cyclic = true;
        if (index == target) return;
    }
}

static parse_tree_t *
module_literal_leaf(pp_context_t *ctx, parse_tree_t *node, core_string_t *modifier)
{
    while (node && !core_tree_is_leaf(node)) {
        if (core_tree_num_children(node) != 1) return nullptr;
        node = core_tree_child(node, 0);
    }
    parse_token_info_t *token = node ? parse_node_token(node) : nullptr;
    if (!token || !core_string_eq(parse_terminal_name(ctx->grammar,
                                      parse_token_tid(token)),
                                  CORE_STRING_STATIC("EMBED"))
        || !core_option_is_set(parse_token_postfix_modifier(token)))
        return nullptr;
    core_string_t name = core_option_get(parse_token_postfix_modifier(token));
    for (size_t i = 0; ctx->options && i < ctx->options->module_modifier_count; i++) {
        if (core_string_eq(name, ctx->options->module_modifiers[i])) {
            *modifier = name;
            return node;
        }
    }
    return nullptr;
}

static parse_tree_t *
import_node(pp_context_t *ctx, core_string_t name)
{
    parse_tree_t *keyword = parse_tree_make_synthetic_token(
        parse_terminal_id(ctx->grammar, CORE_STRING_STATIC("import")),
        CORE_STRING_STATIC("import"));
    parse_tree_t *identifier = parse_tree_make_synthetic_token(
        parse_terminal_id(ctx->grammar, CORE_STRING_STATIC("IDENTIFIER")), name);
    parse_tree_t *chain = parse_tree_make_nt(ctx->grammar,
        CORE_STRING_STATIC("member-chain"), 1);
    parse_tree_t *source = parse_tree_make_nt(ctx->grammar,
        CORE_STRING_STATIC("module-source"), 0);
    parse_tree_t *module = parse_tree_make_nt(ctx->grammar,
        CORE_STRING_STATIC("module-import"), 0);
    parse_tree_t *import = parse_tree_make_nt(ctx->grammar,
        CORE_STRING_STATIC("import-stmt"), 0);
    if (keyword && identifier && chain && source && module && import
        && core_tree_add_child(chain, identifier)) {
        identifier = nullptr;
        if (core_tree_add_child(source, chain)) {
            chain = nullptr;
            if (core_tree_add_child(module, source)) {
                source = nullptr;
                if (core_tree_add_child(import, keyword)) {
                    keyword = nullptr;
                    if (core_tree_add_child(import, module)) return import;
                }
            }
        }
    }
    parse_tree_free(keyword);
    parse_tree_free(identifier);
    parse_tree_free(chain);
    parse_tree_free(source);
    parse_tree_free(module);
    parse_tree_free(import);
    return nullptr;
}

static bool
module_literal_assigned(pp_context_t *ctx, parse_visit_t *visit)
{
    parse_tree_t *list = parse_tree_find_direct_child_by_nt_name(
        ctx->grammar, visit->node, CORE_STRING_STATIC("sym-decl-list"));
    for (size_t i = 0; list && i < core_tree_num_children(list); i++) {
        parse_tree_t *sym = core_tree_child(list, i);
        if (!is_name(ctx->grammar, sym, "sym-decl")) continue;
        for (size_t k = 1; k < core_tree_num_children(sym); k++) {
            parse_tree_t *child = core_tree_child(sym, k);
            core_string_t modifier = {0};
            parse_tree_t *leaf = is_name(ctx->grammar, child, "expression")
                ? module_literal_leaf(ctx, child, &modifier) : nullptr;
            if (leaf) {
                pp_error(ctx, leaf, N00B_DIAG_MODULE_LITERAL_PLACEMENT,
                    N00B_TEXT_A_MODULE_LITERAL_MUST_INITIALIZE,
                    N00BB_NO_ARGS);
                return true;
            }
        }
    }
    return false;
}

static bool
module_literal_statement(pp_context_t *ctx, parse_visit_t *visit,
                         bool module_level)
{
    core_string_t modifier = {0};
    parse_tree_t *expression = core_tree_num_children(visit->node)
        ? core_tree_child(visit->node, 0) : nullptr;
    parse_tree_t *literal = expression
        ? module_literal_leaf(ctx, expression, &modifier) : nullptr;
    if (!literal) return false;
    if (!module_level) {
        pp_error(ctx, literal, N00B_DIAG_MODULE_LITERAL_PLACEMENT,
            N00B_TEXT_A_MODULE_LITERAL_MUST_INITIALIZE_2,
            N00BB_NO_ARGS);
        return true;
    }
    parse_token_info_t *token = parse_node_token(literal);
    core_buffer_t hidden = {0};
    core_buffer_printf(&hidden, "__%.*s_literal_%zu",
        (int)modifier.u8_bytes, modifier.data,
        token ? (size_t)parse_token_line(token) : (size_t)0);
    core_string_t name = store_semantic_string(tu_state(ctx->unit),
        core_buffer_string(&hidden));
    core_buffer_release(&hidden);
    if (!name.data) {
        pp_internal(ctx, literal, "could not name a module literal");
        return true;
    }
    if (!ctx->options->load_module_literal) {
        pp_internal(ctx, literal, "no generator is configured for module literals");
        return true;
    }
    core_translation_unit_t *module = nullptr;
    parse_tree_t *tree = nullptr;
    core_diagnostics_t *diags = core_translation_unit_diagnostics(ctx->unit);
    size_t diagnostic_count = core_diagnostics_count(diags);
    if (!ctx->options->load_module_literal(ctx->options->import_context,
            ctx->grammar, ctx->unit, literal, modifier, name, &module, &tree)
        || !module || !tree) {
        if (core_diagnostics_count(diags) == diagnostic_count)
            pp_internal(ctx, literal, "a module literal failed without a diagnostic");
        else ctx->failed = true;
        return true;
    }
    if (!process_module(ctx, module, tree)) {
        ctx->failed = true;
        return true;
    }
    parse_tree_t *replacement = import_node(ctx, name);
    if (!replacement) {
        pp_internal(ctx, literal, "could not bind a generated module");
        return true;
    }
    n00bb_tu_state_t *state = tu_state(ctx->unit);
    for (size_t i = 0; state && i < state->import_aliases.len; i++)
        if (core_string_eq(state->import_aliases.data[i].name, name))
            state->import_aliases.data[i].injected = true;
    visit->replace = replacement;
    return true;
}

static void
collect_module_sources(parse_grammar_t *grammar, parse_tree_t *node,
                       core_list_t(parse_tree_ptr_t) *out)
{
    if (!node || core_tree_is_leaf(node)) return;
    if (is_name(grammar, node, "module-source")) {
        core_list_push(*out, node);
        return;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        collect_module_sources(grammar, core_tree_child(node, i), out);
}

static bool
process_import(pp_context_t *ctx, parse_tree_t *import,
               parse_tree_t *statement)
{
    if (!ctx->options || !ctx->options->load_import) {
        pp_internal(ctx, statement, "no module loader is configured for imports");
        return false;
    }
    core_translation_unit_t *imported = nullptr;
    parse_tree_t *tree = nullptr;
    core_diagnostics_t *diags = core_translation_unit_diagnostics(ctx->unit);
    size_t diagnostic_count = core_diagnostics_count(diags);
    if (!ctx->options->load_import(ctx->options->import_context,
            ctx->grammar, statement, ctx->unit, &imported, &tree)
        || !imported || !tree) {
        bool reported = core_diagnostics_count(diags) != diagnostic_count
            || (ctx->options->import_failure_reported
                && ctx->options->import_failure_reported(ctx->unit));
        if (!reported)
            pp_internal(ctx, statement, "an import failed without a diagnostic");
        else ctx->failed = true;
        return false;
    }
    if (!core_translation_unit_add_import(ctx->unit, imported)) {
        pp_internal(ctx, statement, "could not record an imported module");
        return false;
    }
    if (ctx->options->record_import
        && !ctx->options->record_import(ctx->options->import_context,
               ctx->grammar, import, statement, ctx->unit, imported)) {
        ctx->failed = true;
        return false;
    }
    size_t index = module_state_index(ctx, imported);
    if (index != SIZE_MAX
        && ctx->modules.data[index].visit == PP_MODULE_VISITING) {
        mark_cycle_backedge(ctx, index);
        return true;
    }
    bool succeeded = process_module(ctx, imported, tree);
    if (!succeeded) ctx->failed = true;
    return succeeded;
}

static parse_tree_t *
bare_annotation(pp_context_t *ctx, parse_tree_t *node)
{
    static const char *const chain[] = {
        "expression", "or-expr", "and-expr", "or-rhs", "and-rhs",
        "equality-expr", "compare-expr", "bitor-expr", "bitxor-expr",
        "bitand-expr", "shift-expr", "add-expr", "mul-expr", "unary-expr",
    };
    if (!node || core_tree_is_leaf(node)) return nullptr;
    if (is_name(ctx->grammar, node, "unary-expr")
        && core_tree_num_children(node) == 3
        && parse_tree_leaf_is(core_tree_child(node, 1),
                              CORE_STRING_STATIC(":")))
        return node;
    bool operator_chain = false;
    for (size_t i = 0; !operator_chain && i < sizeof(chain) / sizeof(*chain);
         i++)
        operator_chain = node_named(ctx->grammar, node,
            core_string_borrow(chain[i], strlen(chain[i])));
    for (size_t i = 0; operator_chain && i < core_tree_num_children(node);
         i++) {
        parse_tree_t *found = bare_annotation(ctx,
                                              core_tree_child(node, i));
        if (found) return found;
    }
    return nullptr;
}

static bool
check_separated_operands(pp_context_t *ctx, parse_tree_t *node)
{
    bool separated = is_name(ctx->grammar, node, "dict-entry")
        || is_name(ctx->grammar, node, "set-entries")
        || is_name(ctx->grammar, node, "slice-contents")
        || is_name(ctx->grammar, node, "range-parts")
        || is_name(ctx->grammar, node, "case-expr-item");
    bool ok = true;
    for (size_t i = 0; separated && i < core_tree_num_children(node); i++) {
        parse_tree_t *child = core_tree_child(node, i);
        if (!is_name(ctx->grammar, child, "expression")) continue;
        parse_tree_t *annotation = bare_annotation(ctx, child);
        if (!annotation) continue;
        pp_error(ctx, annotation, N00B_DIAG_ANNOTATION_AMONG_SEPARATORS,
                 N00B_TEXT_ANNOTATION_AMONG_SEPARATORS, N00BB_NO_ARGS);
        n00bb_report_help(core_translation_unit_diagnostics(ctx->unit),
            N00B_TEXT_PARENTHESIZE_THE_ANNOTATED_EXPRESSION,
            N00BB_ARGS(ARG_TEXT(node_text(ctx, annotation))));
        ok = false;
    }
    return ok;
}

static parse_tree_t *
wrap_node(pp_context_t *ctx, const char *name, int32_t rule,
          parse_tree_t *child)
{
    parse_tree_t *node = child ? parse_tree_make_nt(ctx->grammar,
        core_string_borrow(name, strlen(name)), rule) : nullptr;
    if (node && core_tree_add_child(node, child)) return node;
    parse_tree_free(node);
    return nullptr;
}

static bool
rewrite_annotated_assignment(pp_context_t *ctx, parse_tree_t *node)
{
    if (!is_name(ctx->grammar, node, "assign-stmt")
        || core_tree_num_children(node) != 5
        || !parse_tree_leaf_is(core_tree_child(node, 1),
                               CORE_STRING_STATIC(":")))
        return true;
    parse_tree_t *value = core_tree_remove_child(node, 4);
    parse_tree_t *type = core_tree_remove_child(node, 2);
    parse_tree_t *colon = core_tree_remove_child(node, 1);
    parse_tree_t *open = parse_tree_make_synthetic_token(
        parse_terminal_id(ctx->grammar, CORE_STRING_STATIC("(")),
        CORE_STRING_STATIC("("));
    parse_tree_t *close = parse_tree_make_synthetic_token(
        parse_terminal_id(ctx->grammar, CORE_STRING_STATIC(")")),
        CORE_STRING_STATIC(")"));
    parse_tree_t *paren = parse_tree_make_nt(ctx->grammar,
        CORE_STRING_STATIC("tuple-or-paren"), 1);
    parse_tree_t *annotated = parse_tree_make_nt(ctx->grammar,
        CORE_STRING_STATIC("unary-expr"), 8);
    bool ok = value && type && colon && open && close && paren && annotated
        && core_tree_add_child(paren, open)
        && core_tree_add_child(paren, value)
        && core_tree_add_child(paren, close);
    parse_tree_t *base = ok ? wrap_node(ctx, "postfix-expr", 6,
        wrap_node(ctx, "primary", 13, paren)) : nullptr;
    ok = base && core_tree_add_child(annotated, base)
        && core_tree_add_child(annotated, colon)
        && core_tree_add_child(annotated, type);
    static const struct { const char *name; int32_t rule; } levels[] = {
        {"mul-expr", 3}, {"add-expr", 2},
        {"shift-expr", 2}, {"bitand-expr", 1}, {"bitxor-expr", 1},
        {"bitor-expr", 1}, {"compare-expr", 1}, {"equality-expr", 1},
        {"and-expr", 1}, {"or-expr", 1}, {"expression", 0},
    };
    parse_tree_t *expression = ok ? annotated : nullptr;
    for (size_t i = 0; expression && i < sizeof(levels) / sizeof(*levels);
         i++)
        expression = wrap_node(ctx, levels[i].name, levels[i].rule,
                               expression);
    if (!expression || !core_tree_add_child(node, expression)) {
        pp_internal(ctx, node, "could not rewrite an annotated assignment");
        return false;
    }
    core_tree_node_value(node).rule_index = 0;
    return true;
}

typedef struct {
    parse_tree_t *selected_import_body;
    parse_tree_t *current_body;
    parse_tree_t *revisit_body;
    size_t binding_mark;
    bool scoped_body;
} pp_walk_frame_t;
core_list_decl(pp_walk_frame_t);

typedef struct {
    pp_context_t *ctx;
    core_list_t(pp_walk_frame_t) frames;
} pp_walk_t;

static core_string_t
debug_format(pp_context_t *ctx)
{
    return ctx->options && ctx->options->debug_format.data ? ctx->options->debug_format
        : CORE_STRING_STATIC("debug: %{topic}: %{message}\n");
}

static bool
debug_error(pp_context_t *ctx, parse_tree_t *at, core_string_t message)
{
    pp_error(ctx, at, N00B_DIAG_DEBUG_CHANNEL, N00B_TEXT_TEXT,
             N00BB_ARGS(ARG_TEXT(message)));
    return false;
}

static bool
debug_selected(pp_context_t *ctx, parse_tree_t *at, core_string_t topic,
                bool *enabled)
{
    bool baseline = false, selected = false, explicit = false;
    for (size_t f = 0; ctx->options && f < ctx->options->debug_topic_count; f++) {
        core_string_t list = ctx->options->debug_topics[f];
        for (size_t start = 0; start <= list.u8_bytes;) {
            size_t end = start;
            while (end < list.u8_bytes && list.data[end] != ',') end++;
            size_t left = start, right = end;
            while (left < right && (list.data[left] == ' ' || list.data[left] == '\t')) left++;
            while (right > left && (list.data[right - 1] == ' ' || list.data[right - 1] == '\t')) right--;
            bool include = left == right || list.data[left] != '-';
            if (left < right && (list.data[left] == '+' || list.data[left] == '-')) left++;
            if (left == right)
                return debug_error(ctx, at, CORE_STRING_STATIC("--debug requires nonempty comma-separated topics"));
            core_string_t name = core_string_slice(list, left, right - left);
            if (core_string_eq(name, CORE_STRING_STATIC("all"))) baseline = include;
            else if (core_string_eq(name, topic)) { selected = include; explicit = true; }
            if (end == list.u8_bytes) break;
            start = end + 1;
        }
    }
    *enabled = explicit ? selected : baseline;
    return true;
}

static bool
debug_validate(pp_context_t *ctx, parse_tree_t *at)
{
    if (ctx->debug_validated) return true;
    bool ignored;
    if (!debug_selected(ctx, at, (core_string_t){0}, &ignored)) return false;
    core_string_t format = debug_format(ctx);
    for (size_t i = 0; i + 1 < format.u8_bytes; i++) {
        if (format.data[i] != '%' || format.data[i + 1] != '{') continue;
        size_t size = i + 8 <= format.u8_bytes && !memcmp(format.data + i, "%{topic}", 8) ? 8
            : i + 10 <= format.u8_bytes && !memcmp(format.data + i, "%{message}", 10) ? 10 : 0;
        if (!size) return debug_error(ctx, at,
            CORE_STRING_STATIC("--debug-format supports only %{topic} and %{message} substitutions"));
        i += size - 1;
    }
    ctx->debug_validated = true;
    return true;
}

static parse_tree_t *
debug_argument(pp_context_t *ctx, parse_tree_t *node, size_t *index)
{
    if (!node || core_tree_is_leaf(node)) return nullptr;
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        parse_tree_t *child = core_tree_child(node, i);
        if (is_name(ctx->grammar, child, "expression")) {
            if (!*index) return child;
            (*index)--;
        } else {
            parse_tree_t *found = debug_argument(ctx, child, index);
            if (found) return found;
        }
    }
    return nullptr;
}

static parse_tree_t *
debug_nil_primary(pp_context_t *ctx)
{
    parse_tree_t *keyword = parse_tree_make_nt(
        ctx->grammar, CORE_STRING_STATIC("nil-keyword"), 0);
    parse_tree_t *token = parse_tree_make_synthetic_token(
        parse_terminal_id(ctx->grammar, CORE_STRING_STATIC("nil")),
        CORE_STRING_STATIC("nil"));
    parse_tree_t *simple = parse_tree_make_nt(
        ctx->grammar, CORE_STRING_STATIC("simple-lit"), 6);
    parse_tree_t *primary = parse_tree_make_nt(
        ctx->grammar, CORE_STRING_STATIC("primary"), 0);
    if (!keyword || !token || !simple || !primary
        || !core_tree_add_child(keyword, token)
        || !core_tree_add_child(simple, keyword)
        || !core_tree_add_child(primary, simple)) {
        parse_tree_free(keyword);
        parse_tree_free(token);
        parse_tree_free(simple);
        parse_tree_free(primary);
        return nullptr;
    }
    return primary;
}

static bool
debug_rename_callee(pp_context_t *ctx, parse_tree_t *node)
{
    if (!core_tree_num_children(node)) return false;
    parse_tree_t *parent = node;
    parse_tree_t *at = core_tree_child(node, 0);
    while (at && !core_tree_is_leaf(at)) {
        if (core_tree_num_children(at) != 1) return false;
        parent = at;
        at = core_tree_child(at, 0);
    }
    if (!at || !core_string_eq(parse_tree_leaf_text(at),
                               CORE_STRING_STATIC("debug")))
        return false;
    parse_token_info_t *site = parse_node_token(at);
    parse_tree_t *renamed = parse_tree_make_synthetic_token(
        parse_terminal_id(ctx->grammar, CORE_STRING_STATIC("IDENTIFIER")),
        CORE_STRING_STATIC("__debug_emit"));
    if (!renamed) return false;
    if (site) anchor_synthetic_tokens(renamed, site, site);
    parse_tree_t *old = core_tree_remove_child(parent, 0);
    parse_tree_free(old);
    return core_tree_add_child(parent, renamed);
}

static bool
replace_debug(pp_context_t *ctx, parse_visit_t *visit, parse_tree_t *node)
{
    if (builtin_argument_count(ctx, node) != 2)
        return debug_error(ctx, node, CORE_STRING_STATIC("debug(topic, message) requires two positional arguments"));
    parse_tree_t *args = parse_tree_find_direct_child_by_nt_name(ctx->grammar, node, CORE_STRING_STATIC("call-args"));
    size_t first = 0;
    parse_tree_t *channel = debug_argument(ctx, args, &first);
    pp_value_t topic;
    if (!channel || !validate_expr_forms(ctx, channel) || !eval_expr(ctx, channel, &topic)) return false;
    if (topic.kind != PP_STRING)
        return debug_error(ctx, channel, CORE_STRING_STATIC("the debug topic must be a preprocessor string"));
    if (!debug_validate(ctx, node)) return false;
    bool enabled;
    if (!debug_selected(ctx, node, topic.as.string, &enabled)) return false;
    if (visit->node != node) {
        if (!enabled) visit->remove = true;
        return true;
    }
    parse_tree_t *replacement = nullptr;
    if (!enabled) replacement = debug_nil_primary(ctx);
    else {
        replacement = parse_tree_clone(node);
        if (replacement && !debug_rename_callee(ctx, replacement)) {
            parse_tree_free(replacement);
            replacement = nullptr;
        }
    }
    if (!replacement) { pp_internal(ctx, node, "could not rewrite debug expression"); return false; }
    if (!enabled) {
        parse_token_info_t *site = parse_tree_find_first_terminal(node);
        if (site) anchor_synthetic_tokens(replacement, site, site);
    }
    visit->replace = replacement;
    visit->revisit_replacement = true;
    return true;
}

static parse_visit_outcome_t
preprocess_prepare(parse_visit_t *visit)
{
    pp_walk_t *walk = visit->user;
    pp_context_t *ctx = walk->ctx;
    parse_tree_t *node = visit->node;
    if (ctx->failed) return PARSE_VISIT_ERROR;
    if (!node || core_tree_is_leaf(node)) return PARSE_VISIT_CONTINUE;
    while (walk->frames.len <= (size_t)visit->depth)
        core_list_push(walk->frames, ((pp_walk_frame_t){0}));
    pp_walk_frame_t *frame = &walk->frames.data[visit->depth];
    pp_walk_frame_t *parent = visit->depth > 0
        ? &walk->frames.data[visit->depth - 1] : nullptr;
    if (frame->revisit_body == node
        && is_name(ctx->grammar, node, "top-when-body")) {
        frame->selected_import_body = parent ? parent->selected_import_body
                                             : nullptr;
        frame->current_body = parent ? parent->current_body : nullptr;
        frame->revisit_body = nullptr;
    }
    else if (frame->revisit_body == node) {
        frame->selected_import_body = node;
        frame->current_body = node;
        frame->revisit_body = nullptr;
    }
    else {
        *frame = (pp_walk_frame_t){
            .selected_import_body = parent ? parent->selected_import_body : nullptr,
            .current_body = parent ? parent->current_body : nullptr,
        };
    }
    if (is_name(ctx->grammar, node, "body")) frame->current_body = node;
    frame->scoped_body = is_name(ctx->grammar, node, "body")
        || is_name(ctx->grammar, node, "value-body")
        || is_name(ctx->grammar, node, "try-body");
    frame->binding_mark = ctx->bindings.len;

    if (is_name(ctx->grammar, node, "func-def")
        && !register_litmod_declaration(ctx, node)) return PARSE_VISIT_ERROR;
    if (is_name(ctx->grammar, node, "litmod-alias-stmt")
        && !register_litmod_alias(ctx, node)) return PARSE_VISIT_ERROR;
    if (!rewrite_annotated_assignment(ctx, node)) return PARSE_VISIT_ERROR;
    (void)check_separated_operands(ctx, node);
    if (is_name(ctx->grammar, node, "import-stmt")) {
        if (frame->current_body
            && frame->current_body != frame->selected_import_body) {
            pp_error(ctx, node, N00B_DIAG_IMPORT_PLACEMENT,
                N00B_TEXT_IMPORT_MUST_BE_AT_MODULE,
                N00BB_NO_ARGS);
            return PARSE_VISIT_ERROR;
        }
        core_list_t(parse_tree_ptr_t) sources =
            core_list_new(parse_tree_ptr_t);
        collect_module_sources(ctx->grammar, node, &sources);
        bool imported = sources.len != 0;
        for (size_t i = 0; imported && i < sources.len; i++)
            imported = process_import(ctx, node, sources.data[i]);
        core_list_free(sources);
        if (!imported) return PARSE_VISIT_ERROR;
        return PARSE_VISIT_PRUNE;
    }
    if (is_name(ctx->grammar, node, "assert-stmt")
        && core_string_eq(first_leaf_text(ctx, node),
                          CORE_STRING_STATIC("assert"))
        && ctx->options && ctx->options->release_mode) {
        visit->remove = true;
        return PARSE_VISIT_CONTINUE;
    }
    if (is_name(ctx->grammar, node, "expression-stmt")) {
        parse_tree_t *call = parse_tree_find_direct_child_by_nt_name(ctx->grammar, node, CORE_STRING_STATIC("expression"));
        while (call && !core_tree_is_leaf(call) && core_tree_num_children(call) == 1)
            call = core_tree_child(call, 0);
        if (call && is_name(ctx->grammar, call, "postfix-expr")
            && core_string_eq(builtin_name(ctx, call), CORE_STRING_STATIC("debug"))) {
            if (!replace_debug(ctx, visit, call)) return PARSE_VISIT_ERROR;
            if (visit->remove) return PARSE_VISIT_CONTINUE;
        }
    }
    if (is_name(ctx->grammar, node, "postfix-expr")
        && core_string_eq(builtin_name(ctx, node), CORE_STRING_STATIC("debug")))
        return replace_debug(ctx, visit, node) ? PARSE_VISIT_CONTINUE : PARSE_VISIT_ERROR;
    if (is_name(ctx->grammar, node, "expression-stmt")) {
        parse_tree_t *expression = parse_tree_find_direct_child_by_nt_name(
            ctx->grammar, node, CORE_STRING_STATIC("expression"));
        core_string_t diagnostic_name = {0};
        while (expression && !core_tree_is_leaf(expression)) {
            diagnostic_name = builtin_name(ctx, expression);
            if (core_string_eq(diagnostic_name,
                               CORE_STRING_STATIC("compile_warning"))
                || core_string_eq(diagnostic_name,
                                  CORE_STRING_STATIC("compile_error")))
                break;
            if (core_tree_num_children(expression) != 1) break;
            expression = core_tree_child(expression, 0);
        }
        if (core_string_eq(diagnostic_name,
                           CORE_STRING_STATIC("compile_warning"))
            || core_string_eq(diagnostic_name,
                              CORE_STRING_STATIC("compile_error"))) {
            pp_value_t ignored;
            eval_builtin(ctx, expression, &ignored);
            if (ctx->failed) return PARSE_VISIT_ERROR;
            visit->remove = true;
            return PARSE_VISIT_CONTINUE;
        }
    }
    if (is_name(ctx->grammar, node, "expression-stmt")
        && module_literal_statement(ctx, visit, !frame->current_body))
        return ctx->failed ? PARSE_VISIT_ERROR : PARSE_VISIT_PRUNE;
    if (is_name(ctx->grammar, node, "variable-decl")) {
        if (module_literal_assigned(ctx, visit))
            return PARSE_VISIT_ERROR;
        remember_const(ctx, node);
        if (ctx->failed) return PARSE_VISIT_ERROR;
    }
    core_string_t misplaced = {0};
    if (is_name(ctx->grammar, node, "embed-lit")
        && module_literal_leaf(ctx, node, &misplaced)) {
        pp_error(ctx, node, N00B_DIAG_MODULE_LITERAL_PLACEMENT,
            N00B_TEXT_A_MODULE_LITERAL_CAN_ONLY,
            N00BB_NO_ARGS);
        return PARSE_VISIT_ERROR;
    }
    bool top_level_when = is_name(ctx->grammar, node, "top-when-stmt");
    if (top_level_when || is_name(ctx->grammar, node, "when-stmt")) {
        parse_tree_t *body = selected_when_body(ctx, node,
            top_level_when ? &top_when : &body_when);
        if (ctx->failed) return PARSE_VISIT_ERROR;
        if (!body) {
            visit->remove = true;
            return PARSE_VISIT_CONTINUE;
        }
        parse_tree_t *replacement = parse_tree_clone(body);
        if (!replacement) {
            pp_internal(ctx, node, "could not copy the selected `when` body");
            return PARSE_VISIT_ERROR;
        }
        if (ctx->options && ctx->options->selected_body
            && !ctx->options->selected_body(
                ctx->options->selected_body_context, ctx->unit,
                replacement)) {
            parse_tree_free(replacement);
            pp_internal(ctx, node, "could not keep the selected `when` body");
            return PARSE_VISIT_ERROR;
        }
        frame->revisit_body = replacement;
        visit->replace = replacement;
        visit->revisit_replacement = true;
        return PARSE_VISIT_CONTINUE;
    }
    bool invocation = is_name(ctx->grammar, node, "postfix-expr")
        && postfix_has_token(node, CORE_STRING_STATIC("("));
    core_string_t processor_name = invocation ? builtin_name(ctx, node)
                                               : (core_string_t){0};
    bool embed = core_string_eq(processor_name, CORE_STRING_STATIC("embed"));
    bool embed_bytes = core_string_eq(processor_name,
                                      CORE_STRING_STATIC("embed_bytes"));
    size_t embed_arity = (embed || embed_bytes)
        ? builtin_argument_count(ctx, node) : 0;
    if ((embed || embed_bytes)
        && (embed_arity == 1 || embed_arity == SIZE_MAX)) {
        if (!process_embed_invocation(ctx, node, embed_bytes)
            && !ctx->failed) {
            pp_error(ctx, node, N00B_DIAG_EMBED_PATH_NOT_STRING,
                N00B_TEXT_EMBED_PATH_NOT_STRING, N00BB_NO_ARGS);
        }
        return ctx->failed ? PARSE_VISIT_ERROR : PARSE_VISIT_CONTINUE;
    }
    if (core_string_eq(processor_name, CORE_STRING_STATIC("compile_warning"))
        || core_string_eq(processor_name, CORE_STRING_STATIC("compile_error"))) {
        pp_value_t ignored;
        eval_builtin(ctx, node, &ignored);
        if (ctx->failed) return PARSE_VISIT_ERROR;
    }
    (void)replace_builtin(ctx, visit);
    return ctx->failed ? PARSE_VISIT_ERROR : PARSE_VISIT_CONTINUE;
}

static bool
process_embed_invocation(pp_context_t *ctx, parse_tree_t *node, bool raw)
{
    parse_tree_t *args = parse_tree_find_direct_child_by_nt_name(ctx->grammar,
        node, CORE_STRING_STATIC("call-args"));
    parse_tree_t *positional = args
        ? parse_tree_find_direct_child_by_nt_name(ctx->grammar, args,
            CORE_STRING_STATIC("positional-args")) : nullptr;
    parse_tree_t *argument = positional
        ? parse_tree_find_direct_child_by_nt_name(ctx->grammar, positional,
            CORE_STRING_STATIC("expression")) : nullptr;
    pp_value_t value = {0};
    if (builtin_argument_count(ctx, node) != 1 || !argument
        || !eval_expr(ctx, argument, &value) || ctx->failed) return false;
    if (value.kind != PP_STRING || !value.as.string.u8_bytes) {
        pp_error(ctx, argument, N00B_DIAG_EMBED_PATH_NOT_STRING,
            N00B_TEXT_EMBED_PATH_NOT_STRING, N00BB_NO_ARGS);
        return false;
    }
    core_string_t source = core_os_real_path(
        core_source_file_path(&ctx->unit->source));
    int64_t slash = source.data ? core_string_rfind_byte(source, '/') : -1;
    int64_t backslash = source.data
        ? core_string_rfind_byte(source, '\\') : -1;
    if (backslash > slash) slash = backslash;
    core_string_t joined = {0};
    if (core_os_is_absolute(value.as.string)) {
        joined = core_string_dup(value.as.string);
    }
    else if (slash >= 0) {
        core_string_t directory = core_string_slice(source, 0, (size_t)slash);
        joined = core_os_path_join(directory, value.as.string);
    }
    core_string_t canonical = joined.data
        ? core_os_real_path(joined) : (core_string_t){0};
    if (!canonical.data && joined.data) canonical = core_string_dup(joined);
    char *contents = nullptr;
    size_t size = 0;
    bool read = canonical.data
        && core_os_read_file(canonical, &contents, &size);
    if (!read) {
        core_string_t shown = canonical.data ? canonical : value.as.string;
        pp_error(ctx, node, N00B_DIAG_EMBED_READ_FAILED,
            N00B_TEXT_EMBED_READ_FAILED, N00BB_ARGS(ARG_TEXT(shown)));
    }
    else if (!n00bb_embed_input_add(ctx->unit, node, canonical,
            (uint8_t *)contents, size, raw)) {
        pp_internal(ctx, node, "could not record an embed input");
    }
    core_free(source.data);
    core_free(joined.data);
    core_free(canonical.data);
    return !ctx->failed;
}

static parse_visit_outcome_t
preprocess_after_exit(parse_visit_t *visit)
{
    if (core_tree_is_leaf(visit->node)) return PARSE_VISIT_CONTINUE;
    pp_walk_t *walk = visit->user;
    pp_context_t *ctx = walk->ctx;
    parse_tree_t *node = visit->node;
    pp_walk_frame_t *frame = &walk->frames.data[visit->depth];
    if (!core_tree_num_children(node)
        && (is_name(ctx->grammar, node, "top-level-stmt")
            || is_name(ctx->grammar, node, "body-stmt")
            || is_name(ctx->grammar, node, "expression-stmt")))
        visit->remove = true;
    if (frame->scoped_body) ctx->bindings.len = frame->binding_mark;
    return ctx->failed ? PARSE_VISIT_ERROR : PARSE_VISIT_CONTINUE;
}

typedef enum {
    PP_MIX_OK,
    PP_MIX_AMBIGUOUS,
    PP_MIX_CHAINED,
} pp_mix_t;

#define PP_MIX_ARITHMETIC \
    [PP_OP_ADD] = PP_MIX_AMBIGUOUS, [PP_OP_MULTIPLY] = PP_MIX_AMBIGUOUS, \
    [PP_OP_DIVIDE] = PP_MIX_AMBIGUOUS, [PP_OP_REMAINDER] = PP_MIX_AMBIGUOUS
#define PP_MIX_SHIFT [PP_OP_SHIFT] = PP_MIX_AMBIGUOUS
#define PP_MIX_BITWISE \
    [PP_OP_BIT_AND] = PP_MIX_AMBIGUOUS, [PP_OP_BIT_OR] = PP_MIX_AMBIGUOUS, \
    [PP_OP_BIT_XOR] = PP_MIX_AMBIGUOUS, PP_MIX_SHIFT

static const uint8_t operator_mix[PP_OP_BINARY_COUNT][PP_OP_BINARY_COUNT] = {
    [PP_OP_MULTIPLY] = {[PP_OP_DIVIDE] = PP_MIX_AMBIGUOUS,
                        [PP_OP_REMAINDER] = PP_MIX_AMBIGUOUS},
    [PP_OP_DIVIDE] = {[PP_OP_DIVIDE] = PP_MIX_AMBIGUOUS,
                      [PP_OP_REMAINDER] = PP_MIX_AMBIGUOUS},
    [PP_OP_REMAINDER] = {[PP_OP_MULTIPLY] = PP_MIX_AMBIGUOUS,
                         [PP_OP_DIVIDE] = PP_MIX_AMBIGUOUS,
                         [PP_OP_REMAINDER] = PP_MIX_AMBIGUOUS},
    [PP_OP_BIT_AND] = {PP_MIX_ARITHMETIC, [PP_OP_BIT_OR] = PP_MIX_AMBIGUOUS,
                       [PP_OP_BIT_XOR] = PP_MIX_AMBIGUOUS, PP_MIX_SHIFT},
    [PP_OP_BIT_OR] = {PP_MIX_ARITHMETIC, [PP_OP_BIT_AND] = PP_MIX_AMBIGUOUS,
                      [PP_OP_BIT_XOR] = PP_MIX_AMBIGUOUS, PP_MIX_SHIFT},
    [PP_OP_BIT_XOR] = {PP_MIX_ARITHMETIC, [PP_OP_BIT_AND] = PP_MIX_AMBIGUOUS,
                       [PP_OP_BIT_OR] = PP_MIX_AMBIGUOUS, PP_MIX_SHIFT},
    [PP_OP_SHIFT] = {PP_MIX_ARITHMETIC, PP_MIX_BITWISE},
    [PP_OP_COMPARE] = {[PP_OP_COMPARE] = PP_MIX_CHAINED},
    [PP_OP_AND] = {[PP_OP_OR] = PP_MIX_AMBIGUOUS},
    [PP_OP_OR] = {[PP_OP_AND] = PP_MIX_AMBIGUOUS},
};

typedef struct {
    pp_context_t *ctx;
    core_list_t(pp_deferred_stmt_t) *imports;
    core_list_t(pp_deferred_stmt_t) *deferred;
    uint32_t *spelling_lines;
    core_diag_location_t *spelling_sites;
    core_list_t(parse_tree_ptr_t) case_openers;
    bool ambiguous;
} pp_discovery_t;

static parse_tree_t *
bare_operand(parse_tree_t *node)
{
    while (node && !core_tree_is_leaf(node)
           && core_tree_num_children(node) == 1
           && !core_tree_is_leaf(core_tree_child(node, 0)))
        node = core_tree_child(node, 0);
    return node;
}

static bool
annotation_node(pp_context_t *ctx, parse_tree_t *node)
{
    return node && !core_tree_is_leaf(node)
        && nonterm_class(ctx, node) == PP_OP_PREFIX
        && core_tree_num_children(node) == 3
        && core_tree_is_leaf(core_tree_child(node, 1))
        && core_string_eq(leaf_text(ctx, core_tree_child(node, 1)),
                          CORE_STRING_STATIC(":"));
}

static pp_class_t
prefix_operator(pp_context_t *ctx, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node) || core_tree_num_children(node) < 2
        || nonterm_class(ctx, node) != PP_OP_PREFIX
        || annotation_node(ctx, node))
        return PP_OP_NONE;
    parse_tree_t *first = core_tree_child(node, 0);
    if (nonterm_class(ctx, first) == PP_OP_NOT) return PP_OP_NOT;
    if (core_tree_num_children(node) > 2
        || core_string_eq(leaf_text(ctx, first), CORE_STRING_STATIC("ref")))
        return PP_OP_WORD;
    return PP_OP_SYMBOL;
}

static parse_tree_t *
prefix_operand(parse_tree_t *node)
{
    return core_tree_child(node, core_tree_num_children(node) - 1);
}

static parse_tree_t *
trailing_word_prefix(pp_context_t *ctx, parse_tree_t *node)
{
    for (node = bare_operand(node); node;) {
        if (binary_operator(ctx, node)) {
            node = bare_operand(core_tree_child(node, 2));
            continue;
        }
        pp_class_t prefix = prefix_operator(ctx, node);
        if (prefix == PP_OP_NONE) return nullptr;
        parse_tree_t *operand = bare_operand(prefix_operand(node));
        if (prefix == PP_OP_WORD)
            return nonterm_class(ctx, operand) == PP_OP_PAREN
                ? nullptr : node;
        node = operand;
    }
    return nullptr;
}

static bool
plain_operand(pp_context_t *ctx, parse_tree_t *node)
{
    node = bare_operand(node);
    if (!node) return false;
    size_t count = core_tree_is_leaf(node) ? 0 : core_tree_num_children(node);
    if (count <= 1) return true;
    parse_tree_t *marker = core_tree_child(node, 1);
    if (!core_tree_is_leaf(marker)) return false;
    core_string_t text = leaf_text(ctx, marker);
    if (count == 3 && core_string_eq(text, CORE_STRING_STATIC(".")))
        return plain_operand(ctx, core_tree_child(node, 0));
    return count == 4 && core_string_eq(text, CORE_STRING_STATIC("["))
        && plain_operand(ctx, core_tree_child(node, 0))
        && plain_operand(ctx, core_tree_child(node, 2));
}

static size_t
node_start(parse_tree_t *node)
{
    return parse_token_start_byte(parse_tree_find_first_terminal(node));
}

static size_t
node_end(parse_tree_t *node)
{
    return parse_token_end_byte(last_terminal(node));
}

typedef struct {
    size_t open;
    size_t resume;
    size_t close;
    core_string_t opening;
    core_string_t closing;
} pp_fix_t;

static void
report_fix(pp_context_t *ctx, pp_fix_t fix)
{
    n00bb_edit_t edits[] = {
        {fix.open, fix.resume, fix.opening},
        {fix.close, fix.close, fix.closing},
    };
    n00bb_report_fix(core_translation_unit_diagnostics(ctx->unit), ctx->unit,
                     edits, 2);
}

static pp_fix_t
parenthesize(size_t open, size_t resume, size_t close)
{
    return (pp_fix_t){
        .open = open, .resume = resume, .close = close,
        .opening = CORE_STRING_STATIC("("),
        .closing = CORE_STRING_STATIC(")"),
    };
}

static void
report_ambiguity(pp_discovery_t *discovery, n00bb_diag_t id,
                 core_diag_location_t first, core_diag_location_t second,
                 core_string_t first_text, core_string_t second_text,
                 pp_fix_t left, pp_fix_t right)
{
    pp_context_t *ctx = discovery->ctx;
    core_diagnostics_t *diagnostics =
        core_translation_unit_diagnostics(ctx->unit);
    discovery->ambiguous = true;
    if (!n00bb_report(diagnostics, ctx->unit, id, first,
            N00B_TEXT_AMBIGUOUS_OPERATORS,
            N00BB_ARGS(ARG_TEXT(first_text), ARG_TEXT(second_text))))
        return;
    core_diag_mark(diagnostics, second);
    n00bb_report_help(diagnostics, N00B_TEXT_AMBIGUOUS_OPERATORS_HELP,
                      N00BB_NO_ARGS);
    report_fix(ctx, left);
    report_fix(ctx, right);
}

static void
report_chained_comparison(pp_discovery_t *discovery, parse_tree_t *first,
                          parse_tree_t *second, parse_tree_t *middle)
{
    pp_context_t *ctx = discovery->ctx;
    core_diagnostics_t *diagnostics =
        core_translation_unit_diagnostics(ctx->unit);
    discovery->ambiguous = true;
    if (!n00bb_report(diagnostics, ctx->unit, N00B_DIAG_CHAINED_COMPARISON,
            node_location(first), N00B_TEXT_CHAINED_COMPARISON,
            N00BB_NO_ARGS))
        return;
    core_diag_mark(diagnostics, node_location(second));
    if (!plain_operand(ctx, middle)) {
        n00bb_report_help(diagnostics, N00B_TEXT_CHAINED_COMPARISON_SEPARATELY,
                          N00BB_NO_ARGS);
        return;
    }
    n00bb_report_help(diagnostics, N00B_TEXT_CHAINED_COMPARISON_HELP,
                      N00BB_NO_ARGS);
    core_buffer_t *joined = core_buffer_empty();
    core_buffer_puts(joined, " and ");
    core_buffer_append_string(joined, node_text(ctx, middle));
    core_string_t opening = core_buffer_take_string(joined);
    size_t at = node_end(middle);
    report_fix(ctx, (pp_fix_t){
        .open = at, .resume = at, .close = at, .opening = opening,
    });
    core_free(opening.data);
}

static void
report_operator_mix(pp_discovery_t *discovery, parse_tree_t *parent,
                    parse_tree_t *child, bool left, pp_mix_t mix)
{
    parse_tree_t *first = core_tree_child(left ? child : parent, 1);
    parse_tree_t *second = core_tree_child(left ? parent : child, 1);
    if (mix == PP_MIX_CHAINED) {
        report_chained_comparison(discovery, first, second,
                                  core_tree_child(child, left ? 2 : 0));
        return;
    }
    size_t inner = left ? node_start(core_tree_child(child, 2))
                        : node_end(core_tree_child(child, 0));
    pp_fix_t grouped_left = left
        ? parenthesize(node_start(child), node_start(child), node_end(child))
        : parenthesize(node_start(parent), node_start(parent), inner);
    pp_fix_t grouped_right = left
        ? parenthesize(inner, inner, node_end(parent))
        : parenthesize(node_start(child), node_start(child), node_end(child));
    report_ambiguity(discovery, N00B_DIAG_AMBIGUOUS_OPERATORS,
                     node_location(first), node_location(second),
                     node_text(discovery->ctx, first),
                     node_text(discovery->ctx, second),
                     grouped_left, grouped_right);
}

static void
report_prefix_mix(pp_discovery_t *discovery, parse_tree_t *parent,
                  parse_tree_t *prefix, pp_class_t kind)
{
    size_t count = core_tree_num_children(prefix);
    parse_tree_t *operand = prefix_operand(prefix);
    core_diag_location_t first = node_location(core_tree_child(prefix, 0));
    core_diag_location_t last =
        node_location(core_tree_child(prefix, count - 2));
    first.end_line = last.end_line;
    first.end_column = last.end_column;
    size_t start = node_start(operand);
    size_t keyword_end = node_end(core_tree_child(prefix, count - 2));
    pp_fix_t grouped_left = kind == PP_OP_NOT
        ? parenthesize(node_start(prefix), node_start(prefix),
                       node_end(prefix))
        : parenthesize(keyword_end, start, node_end(prefix));
    pp_fix_t grouped_right = kind == PP_OP_NOT
        ? parenthesize(start, start, node_end(parent))
        : parenthesize(keyword_end, start, node_end(parent));
    parse_tree_t *second = core_tree_child(parent, 1);
    report_ambiguity(discovery, N00B_DIAG_AMBIGUOUS_PREFIX, first,
                     node_location(second),
                     first_leaf_text(discovery->ctx, prefix),
                     node_text(discovery->ctx, second),
                     grouped_left, grouped_right);
}

static parse_tree_t *
trailing_annotation(pp_context_t *ctx, parse_tree_t *node)
{
    for (node = bare_operand(node); node;) {
        if (annotation_node(ctx, node)) return node;
        pp_class_t prefix = prefix_operator(ctx, node);
        if (prefix != PP_OP_SYMBOL && prefix != PP_OP_NOT) return nullptr;
        node = bare_operand(prefix_operand(node));
    }
    return nullptr;
}

static void
report_annotation_mix(pp_discovery_t *discovery, n00bb_diag_t id,
                      parse_tree_t *owner, parse_tree_t *op,
                      parse_tree_t *annotation)
{
    pp_context_t *ctx = discovery->ctx;
    parse_tree_t *colon = core_tree_child(annotation, 1);
    size_t start = node_start(owner);
    pp_fix_t whole = parenthesize(start, start,
                                  node_end(core_tree_child(annotation, 0)));
    pp_fix_t last = parenthesize(node_start(annotation),
                                 node_start(annotation),
                                 node_end(annotation));
    report_ambiguity(discovery, id, node_location(op), node_location(colon),
                     id == N00B_DIAG_AMBIGUOUS_PREFIX
                         ? first_leaf_text(ctx, owner) : node_text(ctx, op),
                     CORE_STRING_STATIC(":"), whole, last);
}

static void
check_operator_mix(pp_discovery_t *discovery, parse_tree_t *node)
{
    pp_context_t *ctx = discovery->ctx;
    pp_class_t op = binary_operator(ctx, node);
    if (!op) return;
    parse_tree_t *left = bare_operand(core_tree_child(node, 0));
    pp_class_t left_op = binary_operator(ctx, left);
    if (left_op && operator_mix[op][left_op]) {
        report_operator_mix(discovery, node, left, true,
                            operator_mix[op][left_op]);
        return;
    }
    if (op == PP_OP_COMPARE && prefix_operator(ctx, left) == PP_OP_NOT) {
        report_prefix_mix(discovery, node, left, PP_OP_NOT);
        return;
    }
    parse_tree_t *word = trailing_word_prefix(ctx, left);
    if (word) {
        report_prefix_mix(discovery, node, word, PP_OP_WORD);
        return;
    }
    parse_tree_t *right = bare_operand(core_tree_child(node, 2));
    pp_class_t right_op = binary_operator(ctx, right);
    if (right_op && operator_mix[op][right_op]) {
        report_operator_mix(discovery, node, right, false,
                            operator_mix[op][right_op]);
        return;
    }
    parse_tree_t *annotation = trailing_annotation(ctx,
                                                   core_tree_child(node, 2));
    if (annotation)
        report_annotation_mix(discovery, N00B_DIAG_AMBIGUOUS_OPERATORS, node,
                              core_tree_child(node, 1), annotation);
}

static void
check_prefixed_annotation(pp_discovery_t *discovery, parse_tree_t *node)
{
    pp_context_t *ctx = discovery->ctx;
    if (prefix_operator(ctx, node) != PP_OP_WORD) return;
    parse_tree_t *annotation = trailing_annotation(ctx,
                                                   prefix_operand(node));
    if (annotation)
        report_annotation_mix(discovery, N00B_DIAG_AMBIGUOUS_PREFIX, node,
                              core_tree_child(node, 0), annotation);
}

static void
collect_formals(pp_context_t *ctx, parse_tree_t *node,
                core_list_t(parse_tree_ptr_t) *formals)
{
    if (!node || core_tree_is_leaf(node)) return;
    pp_class_t kind = nonterm_class(ctx, node);
    if (kind == PP_POSITIONAL_PARAM || kind == PP_VARARGS_PARAM
        || kind == PP_KEYWORD_PARAM) {
        core_list_push(*formals, node);
        return;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        collect_formals(ctx, core_tree_child(node, i), formals);
}

static pp_class_t
formal_kind(pp_context_t *ctx, parse_tree_t *formal)
{
    pp_class_t kind = nonterm_class(ctx, formal);
    if (kind == PP_POSITIONAL_PARAM
        && is_name(ctx->grammar, parse_tree_parent(formal),
                   "marked-keyword-param"))
        return PP_KEYWORD_PARAM;
    return kind;
}

static bool
mode_keyword(core_string_t text)
{
    static const core_string_t modes[] = {
        CORE_STRING_STATIC("in"), CORE_STRING_STATIC("view"),
        CORE_STRING_STATIC("ref"), CORE_STRING_STATIC("modify"), CORE_STRING_STATIC("out"),
        CORE_STRING_STATIC("consume"),
    };
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
        if (core_string_eq(text, modes[i])) return true;
    return false;
}

static core_string_t
formal_name(pp_context_t *ctx, parse_tree_t *formal)
{
    for (size_t i = 0; i < core_tree_num_children(formal); i++) {
        parse_tree_t *child = core_tree_child(formal, i);
        if (!core_tree_is_leaf(child)) continue;
        core_string_t text = leaf_text(ctx, child);
        if (!mode_keyword(text)
            && !core_string_eq(text, CORE_STRING_STATIC("*")))
            return text;
    }
    return (core_string_t){0};
}

static n00bb_text_t
formal_kind_text(pp_class_t kind)
{
    return kind == PP_POSITIONAL_PARAM ? N00B_TEXT_POSITIONAL_PARAMETER_KIND
        : kind == PP_VARARGS_PARAM ? N00B_TEXT_VARARGS_PARAMETER_KIND
        : N00B_TEXT_KEYWORD_PARAMETER_KIND;
}

static int
formal_rank(pp_class_t kind)
{
    return kind == PP_POSITIONAL_PARAM ? 0 : kind == PP_VARARGS_PARAM ? 1 : 2;
}

static bool
report_formal(pp_discovery_t *discovery, n00bb_diag_t id,
              parse_tree_t *formal, n00bb_text_t text, n00bb_args_t args)
{
    pp_context_t *ctx = discovery->ctx;
    discovery->ambiguous = true;
    return n00bb_report(core_translation_unit_diagnostics(ctx->unit),
                        ctx->unit, id, node_location(formal), text, args);
}

static void
report_formal_order(pp_discovery_t *discovery,
                    const core_list_t(parse_tree_ptr_t) *formals,
                    size_t misplaced, size_t ahead)
{
    pp_context_t *ctx = discovery->ctx;
    parse_tree_t *formal = formals->data[misplaced];
    parse_tree_t *before = formals->data[ahead];
    pp_class_t kind = formal_kind(ctx, formal);
    pp_class_t before_kind = formal_kind(ctx, before);
    core_string_t kind_text = n00bb_text(formal_kind_text(kind),
                                         N00BB_NO_ARGS);
    core_string_t before_text = n00bb_text(formal_kind_text(before_kind),
                                           N00BB_NO_ARGS);
    bool reported = report_formal(discovery, N00B_DIAG_PARAMETER_ORDER,
        formal, N00B_TEXT_PARAMETER_MUST_COME_BEFORE,
        N00BB_ARGS(ARG_TEXT(kind_text), ARG_TEXT(formal_name(ctx, formal)),
                   ARG_TEXT(before_text), ARG_TEXT(formal_name(ctx, before))));
    core_free(kind_text.data);
    core_free(before_text.data);
    if (!reported) return;
    core_diagnostics_t *diagnostics =
        core_translation_unit_diagnostics(ctx->unit);
    core_diag_mark(diagnostics, node_location(before));
    n00bb_report_help(diagnostics, N00B_TEXT_PARAMETER_ORDER_HELP,
                      N00BB_NO_ARGS);
    core_buffer_t *ordered = core_buffer_empty();
    for (int rank = 0; rank < 3; rank++)
        for (size_t i = 0; i < formals->len; i++) {
            if (formal_rank(formal_kind(ctx, formals->data[i])) != rank)
                continue;
            if (ordered->byte_len) core_buffer_puts(ordered, ", ");
            core_buffer_append_string(ordered,
                                      node_text(ctx, formals->data[i]));
        }
    core_string_t text = core_buffer_take_string(ordered);
    report_fix(ctx, (pp_fix_t){
        .open = node_start(formals->data[0]),
        .resume = node_end(formals->data[formals->len - 1]),
        .close = node_end(formals->data[formals->len - 1]),
        .opening = text,
    });
    core_free(text.data);
}

static void
check_formals(pp_discovery_t *discovery, parse_tree_t *node)
{
    pp_context_t *ctx = discovery->ctx;
    core_list_t(parse_tree_ptr_t) formals = core_list_new(parse_tree_ptr_t);
    collect_formals(ctx, node, &formals);
    size_t last_varargs = SIZE_MAX, first_varargs = SIZE_MAX;
    size_t first_keyword = SIZE_MAX;
    bool ordered = true;
    for (size_t i = 0; i < formals.len; i++) {
        parse_tree_t *formal = formals.data[i];
        pp_class_t kind = formal_kind(ctx, formal);
        core_string_t name = formal_name(ctx, formal);
        size_t ahead = kind == PP_POSITIONAL_PARAM
            ? (first_varargs < first_keyword ? first_varargs : first_keyword)
            : kind == PP_VARARGS_PARAM ? first_keyword : SIZE_MAX;
        if (ordered && ahead != SIZE_MAX) {
            report_formal_order(discovery, &formals, i, ahead);
            ordered = false;
        }
        if (kind == PP_VARARGS_PARAM && last_varargs != SIZE_MAX
            && report_formal(discovery, N00B_DIAG_PARAMETER_ORDER, formal,
                   N00B_TEXT_SECOND_VARARGS_PARAMETER,
                   N00BB_ARGS(ARG_TEXT(name)))) {
            core_diag_mark(core_translation_unit_diagnostics(ctx->unit),
                           node_location(formals.data[last_varargs]));
            n00bb_report_help(core_translation_unit_diagnostics(ctx->unit),
                N00B_TEXT_SECOND_VARARGS_PARAMETER_HELP,
                N00BB_ARGS(ARG_TEXT(name)));
        }
        core_string_t mode = first_leaf_text(ctx, formal);
        if (kind != PP_POSITIONAL_PARAM
            && (core_string_eq(mode, CORE_STRING_STATIC("ref"))
                || core_string_eq(mode, CORE_STRING_STATIC("modify"))
                || core_string_eq(mode, CORE_STRING_STATIC("out")))) {
            core_string_t kind_text = n00bb_text(formal_kind_text(kind),
                                                 N00BB_NO_ARGS);
            bool reported = report_formal(discovery,
                N00B_DIAG_PARAMETER_MODE, formal,
                N00B_TEXT_MODE_NOT_ALLOWED_ON_PARAMETER,
                N00BB_ARGS(ARG_TEXT(mode), ARG_TEXT(kind_text),
                           ARG_TEXT(name)));
            core_free(kind_text.data);
            if (reported) {
                n00bb_report_help(
                    core_translation_unit_diagnostics(ctx->unit),
                    N00B_TEXT_MODE_NOT_ALLOWED_HELP,
                    N00BB_ARGS(ARG_TEXT(mode)));
                parse_tree_t *keyword = core_tree_child(formal, 0);
                size_t cut = node_start(keyword);
                report_fix(ctx, (pp_fix_t){
                    .open = cut,
                    .resume = node_start(core_tree_child(formal, 1)),
                    .close = node_start(core_tree_child(formal, 1)),
                });
            }
        }
        parse_tree_t *assign = kind == PP_VARARGS_PARAM
            ? child_nt(ctx->grammar, formal, CORE_STRING_STATIC("assign-op"))
            : nullptr;
        if (assign && report_formal(discovery, N00B_DIAG_VARARGS_DEFAULT,
                          formal, N00B_TEXT_VARARGS_HAS_DEFAULT,
                          N00BB_ARGS(ARG_TEXT(name)))) {
            n00bb_report_help(core_translation_unit_diagnostics(ctx->unit),
                              N00B_TEXT_VARARGS_HAS_DEFAULT_HELP,
                              N00BB_NO_ARGS);
            parse_tree_t *before = core_tree_child(formal,
                core_tree_num_children(formal) - 3);
            report_fix(ctx, (pp_fix_t){
                .open = node_end(before),
                .resume = node_end(formal),
                .close = node_end(formal),
            });
        }
        if (kind == PP_VARARGS_PARAM) {
            if (first_varargs == SIZE_MAX) first_varargs = i;
            last_varargs = i;
        }
        if (kind == PP_KEYWORD_PARAM && first_keyword == SIZE_MAX)
            first_keyword = i;
    }
    core_list_free(formals);
}

static bool
contains_keyword_separator(pp_context_t *ctx, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return false;
    if (is_name(ctx->grammar, node, "keyword-separator")) return true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (contains_keyword_separator(ctx, core_tree_child(node, i)))
            return true;
    return false;
}

static pp_spelling_t
style_spelling(pp_context_t *ctx, parse_tree_t *node)
{
    core_string_t text = first_leaf_text(ctx, node);
    if (is_name(ctx->grammar, node, "keyword-separator"))
        return PP_SPELL_KW_SEPARATOR;
    if (is_name(ctx->grammar, node, "default-param")) {
        parse_tree_t *formals = parse_tree_parent(node);
        while (formals && !is_name(ctx->grammar, formals, "formals")
               && !is_name(ctx->grammar, formals, "trait-formals"))
            formals = parse_tree_parent(formals);
        if (formals && !contains_keyword_separator(ctx, formals))
            return PP_SPELL_KW_OMITTED;
    }
    struct {
        const char *nonterminal;
        pp_spelling_t first;
        pp_spelling_t last;
    } static const groups[] = {
        {"function-keyword", PP_SPELL_FUNC, PP_SPELL_FUNCTION},
        {"or-op", PP_SPELL_OR, PP_SPELL_PIPE_PIPE},
        {"and-op", PP_SPELL_AND, PP_SPELL_AMP_AMP},
        {"not-op", PP_SPELL_BANG, PP_SPELL_NOT},
        {"nil-keyword", PP_SPELL_NIL, PP_SPELL_PY_NONE},
        {"record-keyword", PP_SPELL_RECORD, PP_SPELL_STRUCT},
        {"return-sigil", PP_SPELL_ARROW, PP_SPELL_RETURN_COLON},
    };
    for (size_t g = 0; g < sizeof(groups) / sizeof(groups[0]); g++) {
        if (!node_named(ctx->grammar, node,
                        core_string_from_cstr(groups[g].nonterminal))) continue;
        for (pp_spelling_t i = groups[g].first; i <= groups[g].last; i++)
            if (core_string_eq(text, pp_spellings[i].spelling)) return i;
        return PP_SPELL_COUNT;
    }
    if (is_name(ctx->grammar, node, "range-sep")) {
        if (core_string_eq(text, CORE_STRING_STATIC("..")))
            return PP_SPELL_RANGE_DOTS;
        if (core_string_eq(text, CORE_STRING_STATIC("..<")))
            return PP_SPELL_RANGE_UNTIL_DOTS;
        if (core_string_eq(text, CORE_STRING_STATIC("..=")))
            return PP_SPELL_RANGE_DOT_EQ;
        if (core_string_eq(text, CORE_STRING_STATIC("to")))
            return PP_SPELL_RANGE_TO;
        if (core_string_eq(text, CORE_STRING_STATIC(":")))
            return PP_SPELL_RANGE_COLON;
        return PP_SPELL_COUNT;
    }
    if (is_name(ctx->grammar, node, "elif-keyword")) {
        if (core_tree_num_children(node) == 2) return PP_SPELL_ELSE_IF;
        return core_string_eq(text, CORE_STRING_STATIC("elseif"))
            ? PP_SPELL_ELSEIF : PP_SPELL_ELIF;
    }
    if (is_name(ctx->grammar, node, "block-start"))
        return core_string_eq(text, CORE_STRING_STATIC("{"))
            ? PP_SPELL_BRACES : PP_SPELL_INDENT;
    if (is_name(ctx->grammar, node, "return-type"))
        return core_string_eq(text, CORE_STRING_STATIC("->"))
            ? PP_SPELL_ARROW : PP_SPELL_RETURN_COLON;
    if (is_name(ctx->grammar, node, "bool-lit"))
        return core_string_eq(text, CORE_STRING_STATIC("True"))
            || core_string_eq(text, CORE_STRING_STATIC("False"))
            ? PP_SPELL_PY_TRUE : PP_SPELL_TRUE;
    if (is_name(ctx->grammar, node, "case-default-keyword"))
        return core_string_eq(text, CORE_STRING_STATIC("default"))
            ? PP_SPELL_CASE_DEFAULT : PP_SPELL_CASE_ELSE;
    return PP_SPELL_COUNT;
}

static void
default_syntax_preferences(pp_spelling_t preferred[PP_STYLE_SET_COUNT])
{
    for (pp_style_set_t set = 0; set < PP_STYLE_SET_COUNT; set++)
        preferred[set] = PP_SPELL_COUNT;
    for (pp_spelling_t i = 0; i < PP_SPELL_COUNT; i++)
        if (pp_spellings[i].preferred)
            preferred[pp_spellings[i].set] = i;
}

static bool
syntax_preferences(pp_context_t *ctx,
                   pp_spelling_t preferred[PP_STYLE_SET_COUNT],
                   core_string_t *invalid)
{
    default_syntax_preferences(preferred);
    for (size_t p = 0; ctx->options
         && p < ctx->options->syntax_preference_count; p++) {
        core_string_t raw = ctx->options->syntax_preferences[p];
        int64_t split = core_string_find_byte(raw, '=');
        core_string_t preference = split > 0
            ? core_string_borrow(raw.data, (size_t)split) : (core_string_t){0};
        core_string_t spelling = split > 0
            && (size_t)split + 1 < raw.u8_bytes
            ? core_string_borrow(raw.data + split + 1,
                                 raw.u8_bytes - (size_t)split - 1)
            : (core_string_t){0};
        bool found = false;
        for (pp_spelling_t i = 0; preference.data && spelling.data
             && i < PP_SPELL_COUNT; i++) {
            if (!core_string_eq(preference, pp_spellings[i].preference)
                || !core_string_eq(spelling, pp_spellings[i].spelling))
                continue;
            preferred[pp_spellings[i].set] = i;
            found = true;
            break;
        }
        if (!found) {
            if (invalid) *invalid = raw;
            return false;
        }
    }
    return true;
}

static core_diag_location_t
spelling_location(const uint32_t lines[PP_SPELL_COUNT],
                  const core_diag_location_t sites[PP_SPELL_COUNT],
                  pp_spelling_t spelling)
{
    if (sites[spelling].has_location && sites[spelling].line == lines[spelling])
        return sites[spelling];
    return (core_diag_location_t){
        .line = lines[spelling], .column = 1,
        .end_line = lines[spelling], .end_column = 1,
        .has_location = true,
    };
}

static void
report_syntax_spellings(pp_context_t *ctx,
                        const uint32_t lines[PP_SPELL_COUNT],
                        const core_diag_location_t sites[PP_SPELL_COUNT],
                        const pp_spelling_t preferred[PP_STYLE_SET_COUNT])
{
    if (ctx->options && ctx->options->disable_syntax_warnings) return;
    core_diagnostics_t *diagnostics =
        core_translation_unit_diagnostics(ctx->unit);
    for (pp_style_set_t set = 0; set < PP_STYLE_SET_COUNT; set++) {
        size_t count = 0;
        pp_spelling_t latest = PP_SPELL_COUNT;
        for (pp_spelling_t i = 0; i < PP_SPELL_COUNT; i++) {
            if (pp_spellings[i].set != set || !lines[i]) continue;
            count++;
            if (latest == PP_SPELL_COUNT || lines[i] > lines[latest])
                latest = i;
        }
        if (count > 1) {
            core_string_t concept = pp_spellings[latest].concept;
            core_string_t spelling = pp_spellings[latest].spelling;
            core_buffer_t others = {0};
            size_t listed = 0;
            for (pp_spelling_t i = 0; i < PP_SPELL_COUNT; i++) {
                if (pp_spellings[i].set != set || !lines[i] || i == latest)
                    continue;
                if (listed++)
                    core_buffer_printf(&others, "%s",
                                       listed + 1 == count ? " and " : ", ");
                core_buffer_printf(&others, "`%.*s`",
                                   (int)pp_spellings[i].spelling.u8_bytes,
                                   pp_spellings[i].spelling.data);
            }
            n00bb_report(diagnostics, ctx->unit,
                N00B_DIAG_SYNTAX_MIXED_SPELLING,
                spelling_location(lines, sites, latest),
                N00B_TEXT_INCONSISTENT_SPELLING_FOR_HERE_BUT,
                N00BB_ARGS(ARG_TEXT(concept), ARG_TEXT(spelling),
                           ARG_TEXT(core_buffer_string(&others))));
            core_buffer_release(&others);
            for (pp_spelling_t i = 0; i < PP_SPELL_COUNT; i++) {
                if (pp_spellings[i].set != set || !lines[i] || i == latest)
                    continue;
                n00bb_report_secondary(diagnostics, nullptr,
                    spelling_location(lines, sites, i), N00B_TEXT_IS_USED_HERE,
                    N00BB_ARGS(ARG_TEXT(pp_spellings[i].spelling)));
            }
            n00bb_report_help(diagnostics,
                N00B_TEXT_USE_ONE_SPELLING_FOR_THROUGHOUT,
                N00BB_ARGS(ARG_TEXT(concept)));
        }
        else if (count == 1 && latest != preferred[set]
                 && !(set == PP_STYLE_KEYWORD_SEPARATOR
                      && latest == PP_SPELL_KW_OMITTED)) {
            core_string_t concept = pp_spellings[latest].concept;
            core_string_t spelling = pp_spellings[latest].spelling;
            core_string_t wanted = pp_spellings[preferred[set]].spelling;
            n00bb_report(diagnostics, ctx->unit,
                N00B_DIAG_SYNTAX_NONPREFERRED_SPELLING,
                spelling_location(lines, sites, latest),
                N00B_TEXT_IS_NOT_THE_PREFERRED_SPELLING,
                N00BB_ARGS(ARG_TEXT(spelling), ARG_TEXT(concept)));
            n00bb_report_help(diagnostics, N00B_TEXT_WRITE_INSTEAD,
                N00BB_ARGS(ARG_TEXT(wanted)));
        }
    }
}

static void
report_statement_trailing_comma(pp_context_t *ctx, parse_tree_t *node)
{
    if (ctx->options && ctx->options->disable_syntax_warnings) return;
    parse_tree_t *last = node;
    while (!core_tree_is_leaf(last) && core_tree_num_children(last))
        last = core_tree_child(last, core_tree_num_children(last) - 1);
    parse_token_info_t *token = core_tree_is_leaf(last)
        ? parse_node_token(last) : nullptr;
    if (!token || !parse_tree_leaf_is(last, CORE_STRING_STATIC(",")))
        return;
    core_diagnostics_t *diagnostics =
        core_translation_unit_diagnostics(ctx->unit);
    if (n00bb_report(diagnostics, ctx->unit, N00B_DIAG_SYNTAX_TRAILING_COMMA,
            (core_diag_location_t){
                .line = parse_token_line(token),
                .column = parse_token_column(token),
                .end_line = parse_token_endline(token),
                .end_column = parse_token_endcol(token),
                .has_location = true,
            },
            N00B_TEXT_TRAILING_COMMA_ENDS_STATEMENT, N00BB_NO_ARGS))
        n00bb_report_help(diagnostics, N00B_TEXT_REMOVE_THE_COMMA,
                          N00BB_NO_ARGS);
}

static parse_visit_outcome_t
preprocess_discover(parse_visit_t *visit)
{
    pp_discovery_t *discovery = visit->user;
    pp_context_t *ctx = discovery->ctx;
    parse_tree_t *node = visit->node;
    if (ctx->failed) return PARSE_VISIT_ERROR;
    if (!node || core_tree_is_leaf(node)) return PARSE_VISIT_CONTINUE;
    check_operator_mix(discovery, node);
    check_prefixed_annotation(discovery, node);
    if (nonterm_class(ctx, node) == PP_FORMALS) check_formals(discovery, node);
    if (is_name(ctx->grammar, node, "variable-decl")
        || is_name(ctx->grammar, node, "import-stmt"))
        report_statement_trailing_comma(ctx, node);
    while (is_name(ctx->grammar, node, "place")
           && core_tree_num_children(node) == 3
           && is_name(ctx->grammar, core_tree_child(node, 1), "place")) {
        parse_tree_t *close = core_tree_remove_child(node, 2);
        parse_tree_t *inner = core_tree_remove_child(node, 1);
        parse_tree_t *open = core_tree_remove_child(node, 0);
        parse_tree_free(close);
        parse_tree_free(open);
        core_tree_node_value(node).rule_index =
            core_tree_node_value(inner).rule_index;
        while (core_tree_num_children(inner)) {
            parse_tree_t *child = core_tree_remove_child(inner, 0);
            if (!core_tree_add_child(node, child)) {
                parse_tree_free(child);
                parse_tree_free(inner);
                pp_internal(ctx, node, "could not unwrap a parenthesized assignment target");
                return PARSE_VISIT_ERROR;
            }
        }
        parse_tree_free(inner);
    }
    const core_string_t case_blocks[] = {
        CORE_STRING_STATIC("switch-case-block"),
        CORE_STRING_STATIC("typecase-case-block"),
        CORE_STRING_STATIC("case-else"),
        CORE_STRING_STATIC("switch-value-case-block"),
        CORE_STRING_STATIC("typecase-value-case-block"),
        CORE_STRING_STATIC("switch-value-else"),
        CORE_STRING_STATIC("typecase-value-else"),
    };
    for (size_t i = 0; i < sizeof(case_blocks) / sizeof(case_blocks[0]); i++) {
        if (!node_named(ctx->grammar, node, case_blocks[i])) continue;
        parse_tree_t *body = parse_tree_find_direct_child_by_nt_name(
            ctx->grammar, node, CORE_STRING_STATIC("body"));
        if (!body)
            body = parse_tree_find_direct_child_by_nt_name(
                ctx->grammar, node, CORE_STRING_STATIC("value-body"));
        parse_tree_t *opener = body
            ? parse_tree_find_direct_child_by_nt_name(
                  ctx->grammar, body, CORE_STRING_STATIC("block-start"))
            : nullptr;
        if (opener) core_list_push(discovery->case_openers, opener);
        break;
    }
    bool case_opener = false;
    for (size_t i = 0; i < discovery->case_openers.len && !case_opener; i++)
        case_opener = discovery->case_openers.data[i] == node;
    pp_spelling_t spelling = case_opener ? PP_SPELL_COUNT
                                         : style_spelling(ctx, node);
    if (spelling != PP_SPELL_COUNT && !discovery->spelling_lines[spelling]) {
        parse_token_info_t *token = parse_tree_find_first_terminal(node);
        if (token) discovery->spelling_lines[spelling] = parse_token_line(token);
    }
    if (spelling != PP_SPELL_COUNT
        && !discovery->spelling_sites[spelling].has_location) {
        parse_token_info_t *token = parse_tree_find_first_terminal(node);
        if (token)
            discovery->spelling_sites[spelling] = (core_diag_location_t){
                .line = parse_token_line(token),
                .column = parse_token_column(token),
                .end_line = parse_token_endline(token),
                .end_column = parse_token_endcol(token),
                .has_location = true,
            };
    }
    bool in_when_branch = false;
    for (parse_tree_t *at = parse_tree_parent(node); at && !in_when_branch;
         at = parse_tree_parent(at))
        in_when_branch = is_name(ctx->grammar, at, "top-when-body");
    if (is_name(ctx->grammar, node, "top-level-stmt") && !in_when_branch) {
        parse_tree_t *import = parse_tree_find_direct_child_by_nt_name(
            ctx->grammar, node, CORE_STRING_STATIC("import-stmt"));
        if (import) {
            core_list_t(parse_tree_ptr_t) sources =
                core_list_new(parse_tree_ptr_t);
            collect_module_sources(ctx->grammar, import, &sources);
            bool prepared = true;
            for (size_t i = 0; prepared && ctx->options
                 && ctx->options->prepare_import && i < sources.len; i++)
                prepared = ctx->options->prepare_import(
                    ctx->options->import_context, ctx->grammar,
                    sources.data[i], ctx->unit);
            core_list_free(sources);
            if (!prepared) {
                ctx->failed = true;
                return PARSE_VISIT_ERROR;
            }
            if (visit->parent)
                core_list_push(*discovery->imports, ((pp_deferred_stmt_t){
                    .parent = visit->parent, .statement = node,
                }));
        }
        else {
            if (visit->parent)
                core_list_push(*discovery->deferred, ((pp_deferred_stmt_t){
                    .parent = visit->parent, .statement = node,
                }));
        }
        return PARSE_VISIT_CONTINUE;
    }
    return PARSE_VISIT_CONTINUE;
}

static bool
process_deferred_statement(pp_context_t *ctx, parse_tree_walk_t *walk,
                           pp_deferred_stmt_t deferred)
{
    for (size_t i = 0; i < core_tree_num_children(deferred.parent); i++) {
        if (core_tree_child(deferred.parent, i) != deferred.statement) continue;
        parse_tree_walk_run_with_parent(walk, deferred.statement,
                                       deferred.parent, 0, (int32_t)i);
        parse_tree_t *detached;
        while ((detached = parse_tree_walk_take_detached(walk)))
            parse_tree_free(detached);
        return ctx->failed || !parse_tree_walk_failed(walk);
    }
    return false;
}

static bool
block_item(pp_context_t *ctx, parse_tree_t *node)
{
    return is_name(ctx->grammar, node, "body-stmt")
        || is_name(ctx->grammar, node, "value-stmt")
        || is_name(ctx->grammar, node, "package-item")
        || is_name(ctx->grammar, node, "top-level-stmt")
        || is_name(ctx->grammar, node, "pass-stmt");
}

static size_t
count_block_items(pp_context_t *ctx, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return 0;
    if (block_item(ctx, node)) return 1;
    size_t count = 0;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        count += count_block_items(ctx, core_tree_child(node, i));
    return count;
}

static bool
opens_block(pp_context_t *ctx, parse_tree_t *node)
{
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (is_name(ctx->grammar, core_tree_child(node, i), "block-start"))
            return true;
    return false;
}

static void
check_pass_statements(pp_context_t *ctx, parse_tree_t *node,
                      parse_tree_t *block, size_t items)
{
    if (!node || core_tree_is_leaf(node) || ctx->failed) return;
    if (is_name(ctx->grammar, node, "pass-stmt")) {
        if (!block)
            pp_error(ctx, node, N00B_DIAG_SYNTAX_MISPLACED_PASS,
                N00B_TEXT_PASS_CAN_ONLY_BE_THE,
                N00BB_NO_ARGS);
        else if (items > 1)
            pp_error(ctx, node, N00B_DIAG_SYNTAX_MISPLACED_PASS,
                N00B_TEXT_PASS_MUST_BE_THE_ONLY,
                N00BB_NO_ARGS);
        return;
    }
    if (opens_block(ctx, node)) {
        block = node;
        items = 0;
        for (size_t i = 0; i < core_tree_num_children(node); i++) {
            parse_tree_t *child = core_tree_child(node, i);
            if (!is_name(ctx->grammar, child, "block-start")
                && !is_name(ctx->grammar, child, "block-end"))
                items += count_block_items(ctx, child);
        }
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        check_pass_statements(ctx, core_tree_child(node, i), block, items);
}

static bool
process_module(pp_context_t *ctx, core_translation_unit_t *unit,
               parse_tree_t *tree)
{
    size_t index = module_state_index(ctx, unit);
    if (index != SIZE_MAX) {
        pp_module_t *state = &ctx->modules.data[index];
        if (state->visit == PP_MODULE_VISITING) {
            mark_cycle_backedge(ctx, index);
            return true;
        }
        return state->succeeded;
    }
    core_list_push(ctx->modules, ((pp_module_t){
        .unit = unit, .tree = tree, .visit = PP_MODULE_VISITING,
    }));
    index = ctx->modules.len - 1;
    core_list_push(ctx->module_stack, index);

    core_translation_unit_t *previous_unit = ctx->unit;
    bool previous_cycle_warning = ctx->cycle_warning_emitted;
    ctx->unit = unit;
    ctx->cycle_warning_emitted = false;
    pp_spelling_t preferred[PP_STYLE_SET_COUNT];
    core_string_t invalid_preference = {0};
    bool valid_preferences = syntax_preferences(ctx, preferred,
                                                &invalid_preference);
    if (!valid_preferences && ctx->module_stack.len == 1) {
        n00bb_report(core_translation_unit_diagnostics(unit), nullptr,
            N00B_DIAG_INVALID_SYNTAX_PREFERENCE, (core_diag_location_t){},
            N00B_TEXT_SYNTAX_PREFERENCE_IS_NOT_A,
            N00BB_ARGS(ARG_TEXT(invalid_preference)));
        n00bb_report_help(core_translation_unit_diagnostics(unit),
            N00B_TEXT_WRITE_SYNTAX_PREFERENCE_CLASS_SPELLING,
            N00BB_NO_ARGS);
        ctx->failed = true;
    }
    const core_string_t implicit_imports[] = {
        CORE_STRING_STATIC("builtin"),
    };
    for (size_t i = 0; !ctx->failed && ctx->options
         && ctx->options->load_implicit_import
         && i < sizeof(implicit_imports) / sizeof(implicit_imports[0]); i++) {
        if (ctx->options->load_implicit_import(ctx->options->import_context,
                ctx->grammar, unit, implicit_imports[i])) continue;
        if (!core_diagnostics_failed(core_translation_unit_diagnostics(unit)))
            pp_internal(ctx, tree, "could not load the implicit `builtin` import");
        ctx->failed = true;
        break;
    }
    core_list_t(pp_deferred_stmt_t) imports =
        core_list_new(pp_deferred_stmt_t);
    core_list_t(pp_deferred_stmt_t) deferred =
        core_list_new(pp_deferred_stmt_t);
    uint32_t local_spelling_lines[PP_SPELL_COUNT] = {0};
    n00bb_tu_state_t *tu = core_translation_unit_user_data(unit);
    uint32_t *spelling_lines = tu ? tu->syntax_spelling_lines
                                  : local_spelling_lines;
    core_diag_location_t spelling_sites[PP_SPELL_COUNT] = {};
    pp_discovery_t discovery = {
        .ctx = ctx, .imports = &imports, .deferred = &deferred,
        .spelling_lines = spelling_lines,
        .spelling_sites = spelling_sites,
        .case_openers = core_list_new(parse_tree_ptr_t),
    };
    parse_tree_walk_t *discovery_walk = parse_tree_walk_new(ctx->grammar,
                                                             &discovery);
    parse_walk_on_stage(discovery_walk, PARSE_WALK_PREPARE,
                        preprocess_discover, nullptr);
    parse_tree_walk_run(discovery_walk, tree);
    if (parse_tree_walk_failed(discovery_walk) || discovery.ambiguous)
        ctx->failed = true;
    parse_tree_walk_free(discovery_walk);
    core_list_free(discovery.case_openers);
    pp_walk_t evaluation = {
        .ctx = ctx, .frames = core_list_new(pp_walk_frame_t),
    };
    parse_tree_walk_t *evaluation_walk = parse_tree_walk_new(ctx->grammar,
                                                              &evaluation);
    parse_walk_on_stage(evaluation_walk, PARSE_WALK_PREPARE,
                        preprocess_prepare, nullptr);
    parse_walk_on_stage(evaluation_walk, PARSE_WALK_AFTER_EXIT,
                        preprocess_after_exit, nullptr);
    for (size_t i = 0; i < imports.len && !ctx->failed; i++)
        if (!process_deferred_statement(ctx, evaluation_walk,
                                        imports.data[i])) {
            pp_internal(ctx, tree, "the module's imports changed while being evaluated");
            break;
        }
    for (size_t i = 0; i < deferred.len && !ctx->failed; i++)
        if (!process_deferred_statement(ctx, evaluation_walk,
                                        deferred.data[i])) {
            pp_internal(ctx, tree, "the module's statements changed while being evaluated");
            break;
        }
    parse_tree_walk_free(evaluation_walk);
    core_list_free(evaluation.frames);
    core_list_free(imports);
    core_list_free(deferred);
    if (!ctx->failed) check_pass_statements(ctx, tree, nullptr, 0);
    if (!ctx->failed)
        report_syntax_spellings(ctx, spelling_lines, spelling_sites,
                                preferred);
    bool succeeded = !ctx->failed
        && !core_diagnostics_failed(core_translation_unit_diagnostics(unit));
    if (!succeeded) ctx->failed = true;
    ctx->modules.data[index].tree = tree;
    ctx->modules.data[index].visit = PP_MODULE_DONE;
    ctx->modules.data[index].succeeded = succeeded;
    ctx->module_stack.len--;
    ctx->unit = previous_unit;
    ctx->cycle_warning_emitted = previous_cycle_warning;
    return succeeded;
}

bool
n00bb_preprocessor_run(n00bb_preprocessor_t *preprocessor,
                       parse_grammar_t *grammar, parse_tree_t *tree,
                       core_translation_unit_t *unit)
{
    if (!preprocessor || !grammar || !tree || !unit) return false;
    pp_context_t *ctx = &preprocessor->context;
    ctx->grammar = grammar;
    if (ctx->class_grammar != grammar) {
        for (size_t i = 0; i < PP_CLASSIFIED_NONTERMS; i++)
            ctx->classes[i] = parse_find_nonterm(grammar,
                                                   classified_nonterms[i].name);
        ctx->class_grammar = grammar;
    }
    if (!ctx->module_stack.len) {
        ctx->cycle_warning_emitted = false;
        ctx->failed = false;
    }
    time_t now = time(nullptr);
    struct tm *utc = gmtime(&now);
    if (utc && !ctx->time_initialized) {
        ctx->utc_time = *utc;
        ctx->time_initialized = true;
    }
    return process_module(ctx, unit, tree);
}

n00bb_preprocessor_t *
n00bb_preprocessor_new(const n00bb_preprocessor_options_t *options)
{
    n00bb_preprocessor_t *preprocessor = core_alloc(n00bb_preprocessor_t);
    preprocessor->context.bindings = core_list_new(pp_binding_t);
    preprocessor->context.owned_strings = core_list_new(core_string_t);
    preprocessor->context.modules = core_list_new(pp_module_t);
    preprocessor->context.module_stack = core_list_new(size_t);
    preprocessor->context.options = options;
    return preprocessor;
}

void
n00bb_preprocessor_free(n00bb_preprocessor_t *preprocessor)
{
    if (!preprocessor) return;
    pp_context_t *ctx = &preprocessor->context;
    for (size_t i = 0; i < ctx->owned_strings.len; i++)
        core_free(ctx->owned_strings.data[i].data);
    core_list_free(ctx->owned_strings);
    core_list_free(ctx->bindings);
    core_list_free(ctx->modules);
    core_list_free(ctx->module_stack);
    core_free(preprocessor);
}

