#include "lower_internal.h"
#include "compiler_wrap.h"
#include "compiler_effects.h"

static core_string_t
selector_identifier(parse_tree_t *node)
{
    while (node && !core_tree_is_leaf(node) && core_tree_num_children(node) == 1)
        node = core_tree_child(node, 0);
    return node && core_tree_is_leaf(node) ? parse_tree_leaf_text(node) : (core_string_t){0};
}

static bool
selector_name(parse_tree_t *node, core_buffer_t *name)
{
    if (!node) return false;
    if (core_tree_is_leaf(node)) {
        if (parse_token_tid(parse_node_token(node)) != PARSE_TOK_IDENTIFIER
            && !parse_tree_leaf_is(node, CORE_STRING_STATIC("."))) return false;
        core_buffer_append_string(name, parse_tree_leaf_text(node));
        return true;
    }
    for (size_t c = 0; c < core_tree_num_children(node); c++)
        if (!selector_name(core_tree_child(node, c), name)) return false;
    return true;
}

static bool
selector_error(core_translation_unit_t *unit, parse_tree_t *node)
{
    return n00bb_wrap_error(unit, node, true,
        CORE_STRING_STATIC("a wrapper predicate needs a supported effect or parameter-role query combined with and, or, or not"));
}

static int64_t
selector_parameter(parse_grammar_t *grammar, const n00bb_wrap_clause_t *clause,
                   ir_func_t *target, core_string_t name, uint32_t participant)
{
    if (core_string_eq(name, CORE_STRING_STATIC("self"))) return participant;
    core_list_t(n00bb_tree_ptr_t) pending = core_list_new(n00bb_tree_ptr_t);
    if (clause->signature) core_list_push(pending, clause->signature);
    int64_t result = -1;
    size_t parameter = 0;
    for (size_t p = 0; p < pending.len; p++) {
        parse_tree_t *node = pending.data[p];
        if (nt_is(grammar, node, CORE_STRING_STATIC("pos-param"))) {
            for (size_t c = 0; c < core_tree_num_children(node); c++) {
                parse_tree_t *child = core_tree_child(node, c);
                if (core_tree_is_leaf(child) && parse_token_tid(parse_node_token(child)) == PARSE_TOK_IDENTIFIER) {
                    if (core_string_eq(parse_tree_leaf_text(child), name)) result = (int64_t)parameter;
                    break;
                }
            }
            parameter++;
        } else {
            for (size_t c = 0; c < core_tree_num_children(node); c++) {
                parse_tree_t *child = core_tree_child(node, c);
                if (!core_tree_is_leaf(child)) core_list_push(pending, child);
            }
        }
    }
    core_list_free(pending);
    return result >= 0 ? result : n00bb_parameter_named(target, name);
}

bool
n00bb_wrapper_predicate(n00bb_link_analysis_t *analysis, core_translation_unit_t *definition,
                        const n00bb_wrap_clause_t *clause, parse_tree_t *node,
                        ir_func_t *target, uint32_t participant, ir_summaries_t *summaries, const ir_instr_t *site, bool *answer)
{
    if (!node) { *answer = true; return true; }
    if (nt_is(analysis->grammar, node, CORE_STRING_STATIC("wrapper-predicate")))
        return n00bb_wrapper_predicate(analysis, definition, clause,
            child_nt(analysis->grammar, node, CORE_STRING_STATIC("expression")), target, participant, summaries, site, answer);
    size_t count = core_tree_num_children(node);
    if (!core_tree_is_leaf(node) && count == 1)
        return n00bb_wrapper_predicate(analysis, definition, clause, core_tree_child(node, 0), target, participant, summaries, site, answer);
    core_string_t identifier = selector_identifier(node);
    if (core_string_eq(identifier, CORE_STRING_STATIC("true"))) { *answer = true; return true; }
    if (core_string_eq(identifier, CORE_STRING_STATIC("false"))) { *answer = false; return true; }
    if (count == 3) {
        core_string_t op = selector_identifier(core_tree_child(node, 1));
        bool conjunction = core_string_eq(op, CORE_STRING_STATIC("and")) || core_string_eq(op, CORE_STRING_STATIC("&&"));
        bool disjunction = core_string_eq(op, CORE_STRING_STATIC("or")) || core_string_eq(op, CORE_STRING_STATIC("||"));
        if (conjunction || disjunction) {
            bool left = false, right = false;
            if (!n00bb_wrapper_predicate(analysis, definition, clause, core_tree_child(node, 0), target, participant, summaries, site, &left)
                || !n00bb_wrapper_predicate(analysis, definition, clause, core_tree_child(node, 2), target, participant, summaries, site, &right)) return false;
            *answer = conjunction ? left && right : left || right;
            return true;
        }
        if (parse_tree_leaf_is(core_tree_child(node, 0), CORE_STRING_STATIC("("))
            && parse_tree_leaf_is(core_tree_child(node, 2), CORE_STRING_STATIC(")")))
            return n00bb_wrapper_predicate(analysis, definition, clause, core_tree_child(node, 1), target, participant, summaries, site, answer);
    }
    if (count == 2) {
        core_string_t op = selector_identifier(core_tree_child(node, 0));
        if (core_string_eq(op, CORE_STRING_STATIC("not")) || core_string_eq(op, CORE_STRING_STATIC("!"))) {
            bool value = false;
            if (!n00bb_wrapper_predicate(analysis, definition, clause, core_tree_child(node, 1), target, participant, summaries, site, &value)) return false;
            *answer = !value;
            return true;
        }
    }
    n00bb_query_t query = N00BB_QUERY_NONE;
    core_string_t name = {0};
    if (nt_is(analysis->grammar, node, CORE_STRING_STATIC("effect-query"))) {
        if (child_nt(analysis->grammar, node, CORE_STRING_STATIC("expression"))) return selector_error(definition, node);
        query = n00bb_query_named(first_token_text(child_nt(analysis->grammar, node, CORE_STRING_STATIC("effect-query-word"))));
        size_t parts_count = 0;
        core_string_t *parts = n00bb_trait_name_parts(child_nt(analysis->grammar, node, CORE_STRING_STATIC("effect-query-name")), &parts_count);
        core_buffer_t text = {0};
        for (size_t p = 0; p < parts_count; p++) {
            if (p) core_buffer_putc(&text, '.');
            core_buffer_append_string(&text, parts[p]);
        }
        if (core_buffer_string(&text).u8_bytes) name = store_semantic_string(tu_state(definition), core_buffer_string(&text));
        core_free(parts);
        core_buffer_release(&text);
    } else {
        if (count != 4 || !parse_tree_leaf_is(core_tree_child(node, 1), CORE_STRING_STATIC("(")))
            return selector_error(definition, node);
        core_string_t query_name = selector_identifier(core_tree_child(node, 0));
        query = n00bb_query_named(query_name);
        core_list_t(n00bb_tree_ptr_t) args = core_list_new(n00bb_tree_ptr_t);
        parse_tree_t *arguments = core_tree_child(node, 2);
        collect_positional_nodes(analysis->grammar,
            child_nt(analysis->grammar, arguments, CORE_STRING_STATIC("positional-args")), &args);
        if (core_string_eq(query_name, CORE_STRING_STATIC("marked_sink"))) {
            if (clause->attachment != N00BB_WRAP_CALL || clause->storage != N00BB_STORAGE_NONE || !site || args.len != 2) {
                core_list_free(args);
                return n00bb_wrap_error(definition, node, true,
                    CORE_STRING_STATIC("marked_sink(parameter, Mark) requires an ordinary call-site predicate"));
            }
            core_string_t parameter_name = selector_identifier(args.data[0]);
            core_buffer_t mark_name = {0};
            bool named_mark = selector_name(args.data[1], &mark_name);
            core_string_t mark = named_mark
                ? store_semantic_string(tu_state(definition), core_buffer_string(&mark_name)) : (core_string_t){0};
            core_buffer_release(&mark_name);
            int64_t parameter = selector_parameter(analysis->grammar, clause, target, parameter_name, participant);
            core_list_free(args);
            if (parameter < 0 || (uint64_t)parameter >= target->n_params)
                return n00bb_wrap_error(definition, node, false,
                    CORE_STRING_STATIC("marked_sink needs a parameter of the selected target"));
            return n00bb_marked_sink(analysis, definition, node, mark, (uint32_t)parameter, site, answer);
        }
        name = args.len == 1 ? selector_identifier(args.data[0]) : (core_string_t){0};
        core_list_free(args);

    }
    if (!query || !name.data || query == N00BB_QUERY_MAY_CARRY) return selector_error(definition, node);
    if (!n00bb_query_about_effect(query)) {
        int64_t parameter = selector_parameter(analysis->grammar, clause, target, name, participant);
        if (parameter < 0 || (uint64_t)parameter >= target->n_params) return selector_error(definition, node);
        ir_summary_t *summary = ir_summary_for(summaries, target);
        uint8_t role = n00bb_parameter_role(target, summary, (uint32_t)parameter);
        uint8_t mask = query == N00BB_QUERY_MAY_READ ? N00BB_ROLE_READS
            : query == N00BB_QUERY_MAY_WRITE ? N00BB_ROLE_WRITES : N00BB_ROLE_LENDS;
        *answer = (role & mask) != 0;
        return true;
    }
    core_buffer_t qualified = {0};
    bool resolved = n00bb_resolve_effect(analysis->grammar, definition, name, &qualified);
    if (resolved) name = store_semantic_string(tu_state(definition), core_buffer_string(&qualified));
    core_buffer_release(&qualified);
    if (!resolved) return selector_error(definition, node);
    const n00bb_user_effect_t *user = nullptr;
    for (size_t e = 0; e < analysis->user_effects.len; e++)
        if (core_string_eq(analysis->user_effects.data[e].qualified, name)) user = &analysis->user_effects.data[e];
    if (!user && !n00bb_effect_named(name)) return selector_error(definition, node);
    *answer = query == N00BB_QUERY_PERFORMS
        ? answer_query(analysis, target, query, name)
        : n00bb_query_answer(summaries, target, query, name, user);
    return true;
}

ir_summaries_t *
n00bb_wrapper_stage_summaries(n00bb_link_analysis_t *analysis, ir_summaries_t *previous, ir_func_t *target)
{
    bind_summary_hooks(analysis, false);
    analysis->summary_hooks.before_storage_placement = true;
    core_list_t(n00bb_ir_func_ptr_t) roots = core_list_new(n00bb_ir_func_ptr_t);
    core_list_t(n00bb_ir_func_ptr_t) bodies = core_list_new(n00bb_ir_func_ptr_t);
    if (target) core_list_push(roots, target);
    else n00bb_wrapper_bodies(analysis, &bodies);
    for (size_t f = 0; f < bodies.len; f++)
        if (ir_annot_get(&bodies.data[f]->annots, N00BB_WRAP_OPERATION_TYPE_KEY))
            core_list_push(roots, bodies.data[f]);
    core_list_free(bodies);
    n00bb_push_summary_roots(analysis, &roots);
    ir_summaries_t *summaries = ir_summaries_recompute(roots.data, roots.len, &analysis->summary_hooks, previous);
    core_list_free(roots);
    return summaries;
}
