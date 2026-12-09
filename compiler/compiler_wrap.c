#include "compiler_wrap.h"

static bool
wrap_error(core_translation_unit_t *unit, parse_tree_t *node,
           n00bb_diag_t id, n00bb_text_t message)
{
    core_diagnostics_t *diagnostics = core_translation_unit_diagnostics(unit);
    return diagnostics
        && n00bb_report(diagnostics, unit, id, link_source_location(node),
            message, N00BB_NO_ARGS);
}

const n00bb_wrap_declaration_t *
n00bb_wrap_declaration(const parse_sym_entry_t *symbol)
{
    return symbol ? parse_sym_binding(symbol, N00BB_WRAP_DECLARATION_KEY)
                  : nullptr;
}

static core_string_t
clause_word(parse_grammar_t *grammar, parse_tree_t *node, core_string_t nt)
{
    parse_tree_t *child = child_nt(grammar, node, nt);
    return child ? first_token_text(child) : (core_string_t){0};
}

static bool
collect_clause(parse_grammar_t *grammar, core_translation_unit_t *unit,
               parse_tree_t *node, uint32_t ordinal, n00bb_wrap_clause_t *out)
{
    parse_tree_t *attachment = child_nt(grammar, node,
        CORE_STRING_STATIC("wrapper-attachment"));
    core_string_t kind = attachment ? first_token_text(attachment)
                                    : (core_string_t){0};
    bool is_func = core_string_eq(kind, CORE_STRING_STATIC("func"));
    bool is_call = core_string_eq(kind, CORE_STRING_STATIC("call"));
    if (!is_func && !is_call) return false;

    *out = (n00bb_wrap_clause_t){
        .node = node,
        .target = child_nt(grammar, node, CORE_STRING_STATIC("wrapper-target")),
        .signature = child_nt(grammar, node,
            CORE_STRING_STATIC("wrapper-signature")),
        .predicate = child_nt(grammar, node,
            CORE_STRING_STATIC("wrapper-predicate")),
        .guard = child_nt(grammar, node, CORE_STRING_STATIC("wrapper-guard")),
        .body = child_nt(grammar, node, CORE_STRING_STATIC("body")),
        .scope = clause_word(grammar, node,
            CORE_STRING_STATIC("wrapper-scope")),
        .descriptor = clause_word(grammar, node,
            CORE_STRING_STATIC("wrapper-descriptor")),
        .attachment = is_func ? N00BB_WRAP_ATTACHMENT_FUNCTION
                              : N00BB_WRAP_ATTACHMENT_CALL,
        .ordinal = ordinal,
    };

    if (!out->target && !out->predicate)
        return wrap_error(unit, node, N00B_DIAG_WRAP_CLAUSE_WITHOUT_TARGET,
            N00B_TEXT_A_WRAP_CLAUSE_NEEDS_A);

    if (out->scope.u8_bytes && out->attachment != N00BB_WRAP_ATTACHMENT_CALL)
        return wrap_error(unit, node, N00B_DIAG_WRAP_SCOPE_ON_FUNCTION,
            N00B_TEXT_SCOPE_IS_VALID_ONLY_ON);

    return true;
}

static bool
collect_clauses(parse_grammar_t *grammar, core_translation_unit_t *unit,
                parse_tree_t *node, n00bb_wrap_clause_t *items, size_t *used)
{
    if (!node || core_tree_is_leaf(node)) return true;
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-clause"))) {
        bool ok = collect_clause(grammar, unit, node, (uint32_t)*used,
                                 &items[*used]);
        if (ok) (*used)++;
        return ok;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!collect_clauses(grammar, unit, core_tree_child(node, i), items,
                used)) return false;
    return true;
}

static size_t
count_clauses(parse_grammar_t *grammar, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return 0;
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-clause"))) return 1;
    size_t count = 0;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        count += count_clauses(grammar, core_tree_child(node, i));
    return count;
}

bool
n00bb_wrap_collect(parse_grammar_t *grammar, core_translation_unit_t *unit,
                    parse_tree_t *node)
{
    parse_sym_entry_t *symbol = parse_tree_sym(node);
    if (!symbol) return false;
    if (n00bb_wrap_declaration(symbol)) return true;
    n00bb_tu_state_t *state = tu_state(unit);
    if (!state) return false;

    n00bb_wrap_declaration_t *wrapper = core_arena_alloc(&state->semantic_values,
                                                         sizeof(*wrapper));
    if (!wrapper) return false;
    *wrapper = (n00bb_wrap_declaration_t){
        .symbol = symbol,
        .declaration = node,
        .constraints = child_nt(grammar, node,
            CORE_STRING_STATIC("where-clause")),
        .member_scope = symbol->member_scope,
    };
    if (!parse_sym_set_binding(symbol, N00BB_WRAP_DECLARATION_KEY, wrapper))
        return false;

    parse_tree_t *body = child_nt(grammar, node,
        CORE_STRING_STATIC("wrapper-body"));
    size_t count = count_clauses(grammar, body);
    if (count) {
        n00bb_wrap_clause_t *items = core_arena_alloc(&state->semantic_values,
            count * sizeof(*items));
        if (!items) return false;
        size_t used = 0;
        if (!collect_clauses(grammar, unit, body, items, &used)) return false;
        wrapper->clauses = items;
        wrapper->clause_count = used;
    }
    return true;
}
