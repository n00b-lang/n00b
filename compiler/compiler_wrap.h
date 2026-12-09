#ifndef N00BB_COMPILER_WRAP_H
#define N00BB_COMPILER_WRAP_H

#include "compiler_tu.h"

typedef enum {
    N00BB_WRAP_ATTACHMENT_FUNCTION,
    N00BB_WRAP_ATTACHMENT_CALL,
} n00bb_wrap_attachment_t;

typedef struct {
    parse_tree_t *node;
    parse_tree_t *target;
    parse_tree_t *signature;
    parse_tree_t *predicate;
    parse_tree_t *guard;
    parse_tree_t *body;
    core_string_t scope;
    core_string_t descriptor;
    n00bb_wrap_attachment_t attachment;
    uint32_t ordinal;
} n00bb_wrap_clause_t;

typedef struct {
    parse_sym_entry_t *symbol;
    parse_tree_t *declaration;
    parse_tree_t *constraints;
    parse_scope_t *member_scope;
    n00bb_wrap_clause_t *clauses;
    size_t clause_count;
    bool constructor_seen;
} n00bb_wrap_declaration_t;

#define N00BB_WRAP_DECLARATION_KEY CORE_STRING_STATIC("n00bb.wrap.declaration")

#define N00BB_WRAP_LAYER_NAME CORE_STRING_STATIC("__wrap_Layer")

const n00bb_wrap_declaration_t *n00bb_wrap_declaration(
    const parse_sym_entry_t *symbol);

const n00bb_wrap_declaration_t *n00bb_wrap_self_type(
    core_translation_unit_t *unit, th_type *type);

bool n00bb_wrap_is_layer_type(th_ctx *types, th_type *type);

bool n00bb_wrap_collect(parse_grammar_t *grammar,
                         core_translation_unit_t *unit, parse_tree_t *node);

th_type *n00bb_wrap_layer_type(core_translation_unit_t *unit,
                                const n00bb_wrap_declaration_t *wrapper,
                                th_type *inner);

#endif
