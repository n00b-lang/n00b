#include "compiler_wrap.h"
#include "compiler_tu.h"
#include "compiler_link.h"
#include "compiler_types.h"
#include "cached_body.h"
#include "diagnostics.h"
#include "parse/rewrite.h"

core_list_decl(th_member);

static const core_string_t declaration_key = CORE_STRING_STATIC("n00bb.wrapper");

bool
n00bb_wrap_error(core_translation_unit_t *unit, parse_tree_t *node,
                  bool unsupported, core_string_t message)
{
    n00bb_report(core_translation_unit_diagnostics(unit), unit,
        unsupported ? N00B_DIAG_WRAPPER_UNSUPPORTED : N00B_DIAG_WRAPPER_DECLARATION,
        link_source_location(node), N00B_TEXT_WRAPPER_DETAIL,
        N00BB_ARGS(ARG_TEXT(message)));
    return false;
}

bool
n00bb_wrap_template(parse_grammar_t *grammar, parse_tree_t *node)
{
    static const core_string_t names[] = {
        CORE_STRING_STATIC("wrapper-clause"),
        CORE_STRING_STATIC("wrapper-config"),
        CORE_STRING_STATIC("wrapper-init"),
        CORE_STRING_STATIC("wrapper-finalize"),
        CORE_STRING_STATIC("wrapper-field-requirement"),
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (nt_is(grammar, node, names[i])) return true;
    return false;
}

const n00bb_wrap_declaration_t *
n00bb_wrap_declaration(const parse_sym_entry_t *symbol)
{
    return symbol ? parse_sym_binding(symbol, declaration_key) : nullptr;
}

static void
storage_target_words(parse_tree_t *node, core_string_t *words, size_t *count)
{
    if (!node) return;
    if (core_tree_is_leaf(node)) {
        core_string_t word = parse_tree_leaf_text(node);
        if (!core_string_eq(word, CORE_STRING_STATIC("."))) {
            if (*count < 3) words[*count] = word;
            (*count)++;
        }
        return;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        storage_target_words(core_tree_child(node, i), words, count);
}

core_string_t
n00bb_storage_target_name(n00bb_storage_target_t kind)
{
    static const core_string_t names[] = {
        CORE_STRING_STATIC(""), CORE_STRING_STATIC("allocate"),
        CORE_STRING_STATIC("initialize"), CORE_STRING_STATIC("finalize"),
        CORE_STRING_STATIC("release"),
    };
    return kind < N00BB_STORAGE_INVALID ? names[kind] : (core_string_t){0};
}

n00bb_storage_target_t
n00bb_wrap_storage_target(parse_grammar_t *grammar, parse_tree_t *node)
{
    if (node && !nt_is(grammar, node, CORE_STRING_STATIC("dotted-name")))
        node = child_nt(grammar, node, CORE_STRING_STATIC("dotted-name"));
    core_string_t words[3] = {0};
    size_t count = 0;
    storage_target_words(node, words, &count);
    if (count == 1 && core_string_eq(words[0], CORE_STRING_STATIC("__allocate"))) return N00BB_STORAGE_ALLOCATE;
    if (!count || !core_string_eq(words[0], CORE_STRING_STATIC("storage")))
        return N00BB_STORAGE_NONE;
    if (count != 2) return N00BB_STORAGE_INVALID;
    static const core_string_t names[] = {
        CORE_STRING_STATIC("allocate"), CORE_STRING_STATIC("initialize"),
        CORE_STRING_STATIC("finalize"), CORE_STRING_STATIC("release"),
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++)
        if (core_string_eq(words[1], names[i])) return (n00bb_storage_target_t)(i + 1);
    return N00BB_STORAGE_INVALID;
}

bool
n00bb_wrap_uses_storage(parse_grammar_t *grammar, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return false;
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-clause"))
        && (n00bb_wrap_storage_target(grammar, child_nt(grammar, node,
            CORE_STRING_STATIC("wrapper-target"))) != N00BB_STORAGE_NONE
            || core_string_eq(first_token_text(child_nt(grammar, node,
                CORE_STRING_STATIC("wrapper-target"))), CORE_STRING_STATIC("__init")))) return true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (n00bb_wrap_uses_storage(grammar, core_tree_child(node, i))) return true;
    return false;
}

parse_tree_t *
n00bb_wrap_body_with(parse_grammar_t *grammar, parse_tree_t *body)
{
    parse_tree_t *node = child_nt(grammar, body, CORE_STRING_STATIC("body-stmts"));
    while (node && !nt_is(grammar, node, CORE_STRING_STATIC("with-stmt"))) {
        parse_tree_t *only = nullptr;
        for (size_t c = 0; c < core_tree_num_children(node); c++) {
            parse_tree_t *child = core_tree_child(node, c);
            if (nt_is(grammar, child, CORE_STRING_STATIC("eos"))
                || (parse_tree_is_group(child) && !core_tree_num_children(child))) continue;
            if (only || core_tree_is_leaf(child)) return nullptr;
            only = child;
        }
        node = only;
    }
    return node;
}

static bool
reserved(core_string_t name)
{
    return core_string_starts_with(name, CORE_STRING_STATIC("__wrap_"))
        || core_string_eq(name, CORE_STRING_STATIC("self"))
        || core_string_eq(name, CORE_STRING_STATIC("next"));
}

static core_string_t
last_token(parse_tree_t *node)
{
    while (node && !core_tree_is_leaf(node)) {
        size_t count = core_tree_num_children(node);
        node = count ? core_tree_child(node, count - 1) : nullptr;
    }
    return node ? parse_tree_leaf_text(node) : (core_string_t){0};
}

static bool
validate_type_variables(parse_grammar_t *grammar, core_translation_unit_t *unit,
                         parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return true;
    if ((nt_is(grammar, node, CORE_STRING_STATIC("tspec-tvar"))
         || nt_is(grammar, node, CORE_STRING_STATIC("type-constraint")))
        && !core_string_eq(first_token_text(node), CORE_STRING_STATIC("'Inner")))
        return n00bb_wrap_error(unit, node, false,
            CORE_STRING_STATIC("a wrapper has only the implicit 'Inner type parameter"));
    bool ok = true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!validate_type_variables(grammar, unit, core_tree_child(node, i))) ok = false;
    return ok;
}

static parse_tree_t *
field_named(parse_grammar_t *grammar, parse_tree_t *node, core_string_t wanted)
{
    if (!node || core_tree_is_leaf(node) || n00bb_wrap_template(grammar, node))
        return nullptr;
    if (nt_is(grammar, node, CORE_STRING_STATIC("type-decl-one"))) {
        core_string_t name = first_token_text(node);
        if (core_string_eq(name, CORE_STRING_STATIC("private")))
            name = first_token_text(core_tree_child(node, 1));
        return core_string_eq(name, wanted) ? node : nullptr;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        parse_tree_t *found = field_named(grammar, core_tree_child(node, i), wanted);
        if (found) return found;
    }
    return nullptr;
}

static bool
formal_node(parse_grammar_t *grammar, parse_tree_t *node)
{
    return nt_is(grammar, node, CORE_STRING_STATIC("pos-param"))
        || nt_is(grammar, node, CORE_STRING_STATIC("default-param"));
}


static size_t
formal_count(parse_grammar_t *grammar, parse_tree_t *node, core_string_t name)
{
    if (!node || core_tree_is_leaf(node)) return 0;
    if (formal_node(grammar, node)) return core_string_eq(n00bb_parameter_name(node), name);
    size_t count = 0;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        count += formal_count(grammar, core_tree_child(node, i), name);
    return count;
}

static bool
validate_config(parse_grammar_t *grammar, core_translation_unit_t *unit,
                  parse_tree_t *signature, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return true;
    if (nt_is(grammar, node, CORE_STRING_STATIC("vargs-param")))
        return n00bb_wrap_error(unit, node, false,
            CORE_STRING_STATIC("wrapper constructor inputs do not accept variadic parameters"));
    if (formal_node(grammar, node)) {
        core_string_t name = n00bb_parameter_name(node);
        if (reserved(name) || core_string_eq(name, CORE_STRING_STATIC("result")))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("an added constructor input cannot shadow self, next, or result"));
        if (formal_count(grammar, signature, name) > 1)
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("wrapper constructor input names must be distinct"));
        if (!child_nt(grammar, node, CORE_STRING_STATIC("type-spec")))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("wrapper constructor inputs need explicit types"));
        core_string_t first = first_token_text(node);
        if (core_string_eq(first, CORE_STRING_STATIC("out"))
            || core_string_eq(first, CORE_STRING_STATIC("modify"))
            || core_string_eq(first, CORE_STRING_STATIC("view")))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("wrapper constructor inputs require in or consume parameters"));
        return validate_type_variables(grammar, unit, node);
    }
    bool ok = true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!validate_config(grammar, unit, signature, core_tree_child(node, i))) ok = false;
    return ok;
}

bool
n00bb_wrap_constructor(const n00bb_wrap_clause_t *clause)
{
    return clause && clause->attachment == N00BB_WRAP_FUNCTION
        && core_string_eq(first_token_text(clause->target), CORE_STRING_STATIC("__init"));
}

bool
n00bb_wrap_allocate_hook(const n00bb_wrap_clause_t *clause)
{
    return clause && clause->attachment == N00BB_WRAP_FUNCTION
        && core_string_eq(first_token_text(clause->target), CORE_STRING_STATIC("__allocate"));
}

th_type *
n00bb_wrapper_layer_source(th_type *type)
{
    core_string_t name = {0};
    return type && th_named_info(th_resolve(type), &name, nullptr, nullptr)
        && core_string_eq(name, N00BB_WRAP_LAYER_NAME) && th_named_nargs(th_resolve(type)) == 1
        ? th_named_arg(th_resolve(type), 0)->type : nullptr;
}

th_type *
n00bb_wrapper_layer_type(th_ctx *types, th_type *source)
{
    th_type *type = th_apply(types, N00BB_WRAP_LAYER_NAME,
        &(th_arg){.kind = TH_ARG_TYPE, .type = source}, 1);
    th_type *reference = n00bb_reference_definition(types, source);
    th_type *fields = reference ? th_type_definition(types, th_ind_referent(reference)) : nullptr;
    th_type *shape = th_apply(types, CORE_STRING_STATIC("__wrap_Layer.__fields"),
        &(th_arg){.kind = TH_ARG_TYPE, .type = source}, 1);
    return type && fields && shape && th_type_define(types, shape, fields)
        && th_type_define(types, type, th_ind(types, 0, shape)) ? type : nullptr;
}

static void append_type_syntax(core_buffer_t *, parse_tree_t *);

static bool
constructor_inputs(parse_grammar_t *grammar, core_translation_unit_t *unit,
                     n00bb_wrap_declaration_t *wrapper, const n00bb_wrap_clause_t *clause)
{
    for (size_t c = 0; c < wrapper->clause_count; c++)
        if (n00bb_wrap_constructor(&wrapper->clauses[c]))
            return n00bb_wrap_error(unit, clause->node, false,
                CORE_STRING_STATIC("a wrapper may declare only one constructor"));
    core_list_t(parse_tree_ptr_t) parameters = core_list_new(parse_tree_ptr_t);
    n00bb_collect_nodes(grammar, clause->signature, CORE_STRING_STATIC("wrapper-binding"), &parameters);
    parse_tree_t *positions = child_nt(grammar, clause->signature, CORE_STRING_STATIC("wrapper-pos-bindings"));
    core_list_t(parse_tree_ptr_t) positional = core_list_new(parse_tree_ptr_t);
    n00bb_collect_nodes(grammar, positions, CORE_STRING_STATIC("wrapper-binding"), &positional);
    bool prefix = positional.len != 0;
    for (size_t p = 0; p < positional.len; p++) {
        bool added = core_string_eq(first_token_text(positional.data[p]), CORE_STRING_STATIC("+"));
        if (added && (!p || !prefix)) {
            core_list_free(positional); core_list_free(parameters);
            return n00bb_wrap_error(unit, clause->node, false,
                CORE_STRING_STATIC("added positional parameters must immediately follow the constructor receiver"));
        }
        if (p && !added) prefix = false;
    }
    core_list_free(positional);
    core_buffer_t source = {0};
    core_buffer_puts(&source, "wrapper Placeholder { config(");
    size_t count = 0;
    for (size_t p = 0; p < parameters.len; p++) {
        if (!core_string_eq(first_token_text(parameters.data[p]), CORE_STRING_STATIC("+"))) continue;
        parse_tree_t *formal = child_nt(grammar, parameters.data[p], CORE_STRING_STATIC("pos-param"));
        if (!formal) formal = child_nt(grammar, parameters.data[p], CORE_STRING_STATIC("default-param"));
        if (!formal) continue;
        if (!validate_config(grammar, unit, clause->signature, formal)) { core_list_free(parameters); core_buffer_release(&source); return false; }
        if (count++) core_buffer_puts(&source, ", ");
        append_type_syntax(&source, formal);
    }
    core_list_free(parameters);
    core_buffer_puts(&source, ") }");
    parse_tree_t *root = count ? n00bb_wrap_parse_tree(grammar, core_buffer_string(&source)) : nullptr;
    core_buffer_release(&source);
    if (!count) return true;
    if (wrapper->config) { parse_tree_free(root); return n00bb_wrap_error(unit, clause->node, false,
        CORE_STRING_STATIC("constructor inputs replace the config declaration")); }
    wrapper->config = n00bb_find_node(grammar, root, CORE_STRING_STATIC("wrapper-config"));
    if (!wrapper->config) { parse_tree_free(root); return false; }
    core_list_push(tu_state(unit)->restored_wrapper_templates, root);
    return true;
}

static bool
validate_bindings(parse_grammar_t *grammar, core_translation_unit_t *unit,
                    const n00bb_wrap_declaration_t *wrapper, parse_tree_t *signature,
                    parse_tree_t *node, core_string_t descriptor, bool inputs, bool generic)
{
    if (!node || core_tree_is_leaf(node)) return true;
    bool added = nt_is(grammar, node, CORE_STRING_STATIC("wrapper-binding"))
        && core_string_eq(first_token_text(node), CORE_STRING_STATIC("+"));
    if (added && !inputs)
        return n00bb_wrap_error(unit, node, false,
            CORE_STRING_STATIC("only constructor wrappers can add parameters with +"));
    if (added) return true;
    bool formal = formal_node(grammar, node);
    if (nt_is(grammar, node, CORE_STRING_STATIC("vargs-param")))
        return n00bb_wrap_error(unit, node, true,
            CORE_STRING_STATIC("variadic wrapper target bindings are not implemented yet"));
    if (formal) {
        core_string_t name = n00bb_parameter_name(node);
        if (!core_string_eq(name, CORE_STRING_STATIC("_")) && formal_count(grammar, signature, name) > 1)
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("wrapper target binding names must be distinct"));
        if (nt_is(grammar, node, CORE_STRING_STATIC("default-param")))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("a target binding cannot declare a default argument"));
        if (core_string_eq(name, CORE_STRING_STATIC("next"))
            || (descriptor.u8_bytes && core_string_eq(name, descriptor))
            || (field_named(grammar, wrapper->declaration, name)
                && !(inputs && n00bb_wrap_mentions(child_nt(grammar, signature,
                    CORE_STRING_STATIC("wrapper-key-bindings")), name))))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("a target binding shadows wrapper state or a reserved handler binding"));
        return generic || validate_type_variables(grammar, unit, node);
    }
    bool ok = true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!validate_bindings(grammar, unit, wrapper, signature,
                               core_tree_child(node, i), descriptor, inputs, generic)) ok = false;
    return ok;
}

static bool
collect_item(parse_grammar_t *grammar, core_translation_unit_t *unit,
             n00bb_wrap_declaration_t *wrapper, parse_tree_t *node)
{
    n00bb_tu_state_t *state = tu_state(unit);
    if (!node || core_tree_is_leaf(node)) return true;
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-clause"))) {
        n00bb_wrap_clause_t clause = {
            .node = node,
            .target = child_nt(grammar, node, CORE_STRING_STATIC("wrapper-target")),
            .predicate = child_nt(grammar, node, CORE_STRING_STATIC("wrapper-predicate")),
            .guard = child_nt(grammar, child_nt(grammar, node, CORE_STRING_STATIC("wrapper-guard")), CORE_STRING_STATIC("expression")),
            .body = child_nt(grammar, node, CORE_STRING_STATIC("body")),
            .ordinal = (uint32_t)wrapper->clause_count,
        };
        parse_tree_t *attachment = child_nt(grammar, node, CORE_STRING_STATIC("wrapper-attachment"));
        clause.attachment = core_string_eq(first_token_text(attachment),
            CORE_STRING_STATIC("call")) ? N00BB_WRAP_CALL : N00BB_WRAP_FUNCTION;
        clause.signature = child_nt(grammar, node, CORE_STRING_STATIC("wrapper-target-signature"));
        clause.storage = n00bb_wrap_storage_target(grammar, clause.target);
        bool constructor = n00bb_wrap_constructor(&clause);
        if (constructor) clause.storage = N00BB_STORAGE_INITIALIZE;
        if (clause.storage == N00BB_STORAGE_INVALID)
            return n00bb_wrap_error(unit, clause.target, false,
                CORE_STRING_STATIC("storage targets are allocate, initialize, finalize, and release"));
        if ((clause.storage == N00BB_STORAGE_ALLOCATE || clause.storage == N00BB_STORAGE_RELEASE)
            && clause.attachment != N00BB_WRAP_CALL && !n00bb_wrap_allocate_hook(&clause))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("storage allocation and release are call targets"));
        parse_tree_t *participant = child_nt(grammar, node, CORE_STRING_STATIC("wrapper-participant"));
        parse_tree_t *descriptor = child_nt(grammar, node, CORE_STRING_STATIC("wrapper-descriptor"));
        parse_tree_t *scope = child_nt(grammar, node, CORE_STRING_STATIC("wrapper-scope"));
        clause.participant = last_token(participant);
        clause.descriptor = last_token(descriptor);
        clause.scope = scope ? last_token(scope) : CORE_STRING_STATIC("implementation");
        if (!clause.target && !clause.predicate)
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("a wrap clause needs a target or a where predicate"));
        if (scope && clause.attachment != N00BB_WRAP_CALL)
            return n00bb_wrap_error(unit, scope, false, CORE_STRING_STATIC("scope is valid only on wrap call"));
        if (participant && clause.attachment != N00BB_WRAP_FUNCTION)
            return n00bb_wrap_error(unit, participant, false, CORE_STRING_STATIC("on is valid only on wrap func"));
        if (scope && !core_string_eq(clause.scope, CORE_STRING_STATIC("body"))
            && !core_string_eq(clause.scope, CORE_STRING_STATIC("implementation"))
            && !core_string_eq(clause.scope, CORE_STRING_STATIC("execution")))
            return n00bb_wrap_error(unit, scope, false,
                CORE_STRING_STATIC("wrapper scope must be body, implementation, or execution"));
        if (clause.signature
            && ((!n00bb_wrap_allocate_hook(&clause) && !validate_type_variables(grammar, unit, clause.signature))
                || !validate_bindings(grammar, unit, wrapper,
                    clause.signature, clause.signature, clause.descriptor,
                    constructor, n00bb_wrap_allocate_hook(&clause)))) return false;
        if (constructor && !constructor_inputs(grammar, unit, wrapper, &clause)) return false;
        if (descriptor && field_named(grammar, wrapper->declaration, clause.descriptor))
            return n00bb_wrap_error(unit, descriptor, false,
                CORE_STRING_STATIC("a descriptor cannot shadow a wrapper field"));
        if (descriptor && reserved(clause.descriptor))
            return n00bb_wrap_error(unit, descriptor, false,
                CORE_STRING_STATIC("a descriptor cannot shadow self or next"));
        if (!core_arena_try_reserve_raw(&state->semantic_values,
                (void **)&wrapper->clauses, &wrapper->clause_capacity,
                wrapper->clause_count + 1, sizeof(*wrapper->clauses))) return false;
        wrapper->clauses[wrapper->clause_count++] = clause;
        return true;
    }
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-config"))
        || nt_is(grammar, node, CORE_STRING_STATIC("wrapper-init")))
        return n00bb_wrap_error(unit, node, false,
            CORE_STRING_STATIC("use wrap func __init(...) for wrapper construction"));
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-finalize"))) {
        if (wrapper->finalize)
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("a wrapper may declare only one finalizer"));
        wrapper->finalize = node;
        return true;
    }
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-field-requirement"))) {
        if (!core_arena_try_reserve_raw(&state->semantic_values,
                (void **)&wrapper->requirements, &wrapper->requirement_capacity,
                wrapper->requirement_count + 1, sizeof(*wrapper->requirements))) return false;
        wrapper->requirements[wrapper->requirement_count++] = node;
        return validate_type_variables(grammar, unit, node);
    }
    if (nt_is(grammar, node, CORE_STRING_STATIC("type-decl-one"))) {
        core_string_t name = first_token_text(node);
        if (core_string_eq(name, CORE_STRING_STATIC("private")))
            name = first_token_text(core_tree_child(node, 1));
        if (core_string_eq(name, CORE_STRING_STATIC("__wrap_inner")))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("a wrapper field conflicts with compiler-owned inner storage"));
        if (core_string_starts_with(name, CORE_STRING_STATIC("__wrap_")))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("the __wrap_ field prefix is reserved for compiler storage"));
        if (reserved(name))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("a wrapper field cannot shadow self or next"));
        if (!child_nt(grammar, node, CORE_STRING_STATIC("type-spec")))
            return n00bb_wrap_error(unit, node, false,
                CORE_STRING_STATIC("a wrapper field needs an explicit type"));
        return validate_type_variables(grammar, unit, node);
    }
    bool ok = true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!collect_item(grammar, unit, wrapper, core_tree_child(node, i))) ok = false;
    return ok;
}


bool
n00bb_wrap_collect(parse_grammar_t *grammar, core_translation_unit_t *unit,
                    parse_tree_t *node)
{
    parse_sym_entry_t *symbol = parse_tree_sym(node);
    if (!symbol) return false;
    if (n00bb_wrap_declaration(symbol)) return true;
    n00bb_tu_state_t *state = tu_state(unit);
    n00bb_wrap_declaration_t *wrapper = core_arena_alloc(&state->semantic_values,
                                                         sizeof(*wrapper));
    if (!wrapper) return false;
    *wrapper = (n00bb_wrap_declaration_t){
        .source = n00bb_node_source_text(unit, node, (core_string_t){0}),
        .declaration = node, .symbol = symbol,
        .constraints = child_nt(grammar, node, CORE_STRING_STATIC("where-clause")),
    };
    if (!parse_sym_set_binding(symbol, declaration_key, wrapper)) return false;
    bool constraints = validate_type_variables(grammar, unit, wrapper->constraints);
    bool items = collect_item(grammar, unit, wrapper,
        child_nt(grammar, node, CORE_STRING_STATIC("wrapper-body")));
    return constraints && items;
}

static parse_tree_t *
find_declaration(parse_grammar_t *grammar, parse_tree_t *tree)
{
    if (!tree || core_tree_is_leaf(tree)) return nullptr;
    if (nt_is(grammar, tree, CORE_STRING_STATIC("wrapper-decl"))) return tree;
    for (size_t i = 0; i < core_tree_num_children(tree); i++) {
        parse_tree_t *found = find_declaration(grammar, core_tree_child(tree, i));
        if (found) return found;
    }
    return nullptr;
}

bool
n00bb_wrap_restore(core_translation_unit_t *unit, parse_sym_entry_t *symbol,
                    const uint8_t *data, size_t size)
{
    if (!unit || !symbol || !data || !size) return false;
    n00bb_tu_state_t *state = tu_state(unit);
    core_string_t source = store_semantic_string(state,
        core_string_borrow((const char *)data, size));
    parse_tree_t *tree = source.u8_bytes && state->grammar
        ? n00bb_wrap_parse_tree(state->grammar, source) : nullptr;
    parse_tree_t *node = find_declaration(state->grammar, tree);
    if (!node) { parse_tree_free(tree); return false; }
    n00bb_wrap_declaration_t *wrapper = core_arena_alloc(&state->semantic_values,
                                                         sizeof(*wrapper));
    if (!wrapper) { parse_tree_free(tree); return false; }
    *wrapper = (n00bb_wrap_declaration_t){
        .symbol = symbol, .source = source, .declaration = node,
        .constraints = child_nt(state->grammar, node, CORE_STRING_STATIC("where-clause")),
    };
    core_list_push(state->restored_wrapper_templates, tree);
    if (!parse_tree_set_sym(node, symbol)
        || !parse_sym_set_binding(symbol, declaration_key, wrapper)) return false;
    return validate_type_variables(state->grammar, unit, wrapper->constraints)
        && collect_item(state->grammar, unit, wrapper,
            child_nt(state->grammar, node, CORE_STRING_STATIC("wrapper-body")));
}

static parse_sym_entry_t *
public_field(core_translation_unit_t *unit, th_type *type, core_string_t name)
{
    n00bb_tu_state_t *state = tu_state(unit);
    parse_sym_entry_t *owner = canonical_symbol(type_symbol_in_loaded_imports(
        unit, state->types, type, nullptr));
    for (parse_sym_entry_t *field = owner && owner->member_scope
            ? owner->member_scope->first_in_scope : nullptr;
         field; field = field->next_in_scope)
        if (field->is_field && !symbol_is_private(field)
            && core_string_eq(field->name, name)) return field;
    const th_arg *argument = n00bb_wrap_declaration(owner)
        && th_named_nargs(th_resolve(type)) == 1
        ? th_named_arg(th_resolve(type), 0) : nullptr;
    return argument && argument->kind == TH_ARG_TYPE
        ? public_field(unit, argument->type, name) : nullptr;
}

static th_type *
required_field_type(core_translation_unit_t *unit, th_type *type,
                    core_string_t name, core_translation_unit_t *requester)
{
    n00bb_tu_state_t *state = tu_state(unit);
    core_translation_unit_t *owner_unit = nullptr;
    parse_sym_entry_t *owner = canonical_symbol(type_symbol_in_loaded_imports(
        unit, state->types, type, &owner_unit));
    for (parse_sym_entry_t *field = owner && owner->member_scope
            ? owner->member_scope->first_in_scope : nullptr;
         field; field = field->next_in_scope) {
        if (!field->is_field || !core_string_eq(field->name, name)) continue;
        if (symbol_is_private(field) && n00bb_wrap_declaration(owner)) continue;
        if (symbol_is_private(field) && owner_unit != requester) return nullptr;
        th_type *shape = n00bb_record_shape(state, type);
        for (size_t f = 0; shape && f < th_record_len(th_resolve(shape)); f++) {
            const th_member *member = th_record_member(th_resolve(shape), f);
            if (core_string_eq(member->name, name)) return member->type;
        }
        return nullptr;
    }
    const th_arg *argument = n00bb_wrap_declaration(owner)
        && th_named_nargs(th_resolve(type)) == 1 ? th_named_arg(th_resolve(type), 0) : nullptr;
    return argument && argument->kind == TH_ARG_TYPE
        ? required_field_type(unit, argument->type, name, requester) : nullptr;
}

static bool
validate_required_fields(core_translation_unit_t *unit, parse_tree_t *site,
                         parse_sym_entry_t *symbol, th_type *inner)
{
    n00bb_tu_state_t *state = tu_state(unit);
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
    if (!wrapper || !wrapper->requirement_count || !wrapper->field_requirements) return true;
    th_type *requirements = th_type_clone_fresh(state->types, wrapper->field_requirements);
    if (!requirements) return false;
    requirements = th_resolve(requirements);
    th_type *parameter = nullptr;
    for (size_t i = 0; i < th_record_len(requirements); i++) {
        const th_member *field = th_record_member(requirements, i);
        if (core_string_eq(field->name, CORE_STRING_STATIC("__wrap_requirement_inner"))) parameter = field->type;
    }
    if (!parameter || !th_match(parameter, inner)) return false;
    for (size_t i = 0; i < th_record_len(requirements); i++) {
        const th_member *field = th_record_member(requirements, i);
        if (core_string_eq(field->name, CORE_STRING_STATIC("__wrap_requirement_inner"))
            || core_string_eq(field->name, CORE_STRING_STATIC("__wrap_requirement_bounds"))) continue;
        th_type *actual = required_field_type(unit, inner, field->name, symbol->owner_unit);
        if (actual && th_same_type(actual, field->type)) continue;
        core_buffer_t message = {0};
        core_buffer_printf(&message, actual
            ? "required wrapper field `%.*s` has an incompatible type"
            : "the inner type has no accessible required field `%.*s`", (int)field->name.u8_bytes, field->name.data);
        n00bb_wrap_error(unit, site, false, core_buffer_string(&message));
        core_buffer_release(&message);
        return false;
    }
    return true;
}

bool
n00bb_wrap_validate_inner(core_translation_unit_t *unit, parse_tree_t *site,
                           parse_sym_entry_t *wrapper, th_type *inner)
{
    n00bb_tu_state_t *state = tu_state(unit);
    if (!state || !inner || !th_is_closed(state->types, inner)) return true;
    parse_sym_entry_t *base = canonical_symbol(type_symbol_in_loaded_imports(
        unit, state->types, inner, nullptr));
    bool object_declaration = base && base->decl_node
        && nt_is(state->grammar, base->decl_node, CORE_STRING_STATIC("object-decl"));
    if (!n00bb_object_type(state->types, inner)
        && !object_declaration && !n00bb_wrap_declaration(base))
        return n00bb_wrap_error(unit, site, true,
            CORE_STRING_STATIC("wrapper bases must be object types; value-type wrapping is not implemented yet"));
    for (parse_sym_entry_t *field = wrapper && wrapper->member_scope
            ? wrapper->member_scope->first_in_scope : nullptr;
         field; field = field->next_in_scope) {
        if (!field->is_field || symbol_is_private(field)
            || core_string_eq(field->name, CORE_STRING_STATIC("__wrap_inner"))
            || core_string_eq(field->name, CORE_STRING_STATIC("__wrap_life"))
            || !public_field(unit, inner, field->name)) continue;
        core_buffer_t message = {0};
        core_buffer_printf(&message, "exposed wrapper field `%.*s` conflicts with its inner type",
                            (int)field->name.u8_bytes, field->name.data);
        n00bb_wrap_error(unit, site, false, core_buffer_string(&message));
        core_buffer_release(&message);
        return false;
    }
    const n00bb_wrap_declaration_t *declaration = n00bb_wrap_declaration(wrapper);
    core_list_t(parse_tree_ptr_t) inputs = core_list_new(parse_tree_ptr_t);
    if (declaration) n00bb_collect_nodes(state->grammar, declaration->config,
        CORE_STRING_STATIC("pos-param"), &inputs);
    if (declaration) n00bb_collect_nodes(state->grammar, declaration->config,
        CORE_STRING_STATIC("default-param"), &inputs);
    for (size_t p = 0; p < inputs.len; p++) {
        core_string_t name = n00bb_parameter_name(inputs.data[p]);
        th_type *type = inner;
        const n00bb_wrap_declaration_t *layer = n00bb_wrap_declaration(base);
        bool conflict = false;
        while (layer) {
            conflict |= formal_count(state->grammar, layer->config, name) != 0;
            type = th_named_arg(th_resolve(type), 0)->type;
            layer = n00bb_wrap_declaration(canonical_symbol(type_symbol_in_loaded_imports(unit, state->types, type, nullptr)));
        }
        conflict |= n00bb_constructor_argument(state, type, name);
        if (conflict) {
            core_buffer_t message = {0};
            core_buffer_printf(&message, "added constructor parameter `%.*s` conflicts with an inner constructor parameter",
                (int)name.u8_bytes, name.data);
            n00bb_wrap_error(unit, site, false, core_buffer_string(&message));
            core_buffer_release(&message); core_list_free(inputs);
            return false;
        }
    }
    core_list_free(inputs);
    return validate_required_fields(unit, site, wrapper, inner);
}

static bool
prepare_constraint_traits(parse_grammar_t *grammar, core_translation_unit_t *unit, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return true;
    if (nt_is(grammar, node, CORE_STRING_STATIC("trait-name"))) {
        core_translation_unit_t *owner = nullptr;
        parse_sym_entry_t *symbol = nullptr;
        core_buffer_t name = {0};
        n00bb_link_use_site_t site = { .node = node };
        site.trait_path_parts = n00bb_trait_name_parts(node, &site.trait_path_part_count);
        bool found = n00bb_resolve_trait_reference(grammar, unit, &site, &owner, &symbol, &name);
        core_free(site.trait_path_parts);
        core_buffer_release(&name);
        if (found && owner && symbol && !n00bb_semantic_trait_ahead(owner, symbol)) return false;
        return true;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!prepare_constraint_traits(grammar, unit, core_tree_child(node, i))) return false;
    return true;
}

bool
n00bb_wrap_prepare_constraints(core_translation_unit_t *unit, parse_tree_t *node)
{
    n00bb_tu_state_t *state = tu_state(unit);
    bool ok = prepare_constraint_traits(state->grammar, unit, node);
    return th_ctx_set_scope(state->types, unit->module.identifier, n00bb_package_id(unit)) && ok;
}

bool
n00bb_wrap_resolve_constraints(parse_grammar_t *grammar,
                                core_translation_unit_t *unit, parse_tree_t *node)
{
    parse_sym_entry_t *symbol = parse_tree_sym(node);
    n00bb_wrap_declaration_t *wrapper = symbol
        ? parse_sym_binding(symbol, declaration_key) : nullptr;
    if (!wrapper || wrapper->constraints_bound || !wrapper->constraints) return true;
    n00bb_tu_state_t *state = tu_state(unit);
    if (!th_ctx_set_scope(state->types, unit->module.identifier, n00bb_package_id(unit))) return false;
    core_list_t(n00bb_typevar_binding_t) variables = core_list_new(n00bb_typevar_binding_t);
    core_list_t(th_trait_requirement) requirements = core_list_new(th_trait_requirement);
    signature_typevars_for_symbol(symbol, &variables);
    bool ok = apply_signature_constraints(grammar, unit, wrapper->constraints,
        state->types, &variables, &requirements);
    if (ok && requirements.len) {
        wrapper->type_requirements = core_arena_alloc(&state->semantic_values,
            requirements.len * sizeof(*wrapper->type_requirements));
        ok = wrapper->type_requirements != nullptr;
        if (ok) {
            memcpy(wrapper->type_requirements, requirements.data,
                     requirements.len * sizeof(*wrapper->type_requirements));
            wrapper->type_requirement_count = requirements.len;
        }
    }
    wrapper->constraints_bound = ok;
    core_list_free(variables);
    core_list_free(requirements);
    return ok;
}


bool
n00bb_wrap_mentions(parse_tree_t *node, core_string_t name)
{
    if (!node) return false;
    if (core_tree_is_leaf(node)) return parse_tree_leaf_is(node, name);
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (n00bb_wrap_mentions(core_tree_child(node, i), name)) return true;
    return false;
}

bool
n00bb_wrap_zero_field(core_translation_unit_t *unit, th_type *type, uint32_t depth)
{
    n00bb_tu_state_t *state = tu_state(unit);
    type = type ? th_resolve(type) : nullptr;
    if (!type || depth > 16) return false;
    if (th_option_item(type) || th_is_nil(type)) return true;
    th_kind kind = th_kind_of(type);
    if (kind == TH_VAR || kind == TH_BOUND || kind == TH_BINDER || n00bb_object_type(state->types, type))
        return false;
    if (kind == TH_SEQUENCE && !n00bb_wrap_zero_field(unit, th_seq_elem(type), depth + 1))
        return false;
    th_type *shape = n00bb_record_shape(state, type);
    for (size_t i = 0; shape && i < th_record_len(th_resolve(shape)); i++)
        if (!n00bb_wrap_zero_field(unit, th_record_member(th_resolve(shape), i)->type, depth + 1)) return false;
    th_type *blame = nullptr;
    return n00bb_zero_tolerant(unit, type, &blame, depth);
}

static void
append_type_syntax(core_buffer_t *buffer, parse_tree_t *node)
{
    if (!node) return;
    if (core_tree_is_leaf(node)) {
        core_string_t text = parse_tree_leaf_text(node);
        core_buffer_printf(buffer, "%.*s ", (int)text.u8_bytes, text.data);
        return;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        append_type_syntax(buffer, core_tree_child(node, i));
}

static void
append_config_members(parse_grammar_t *grammar, core_buffer_t *buffer,
                      parse_tree_t *node, bool values, size_t *count)
{
    if (!node || core_tree_is_leaf(node)) return;
    if (formal_node(grammar, node)) {
        if ((*count)++) core_buffer_printf(buffer, ", ");
        core_string_t name = n00bb_parameter_name(node);
        core_buffer_printf(buffer, "%.*s%s", (int)name.u8_bytes, name.data, values ? " = " : ": ");
        if (values) core_buffer_printf(buffer, "%.*s", (int)name.u8_bytes, name.data);
        else append_type_syntax(buffer, child_nt(grammar, node, CORE_STRING_STATIC("type-spec")));
        return;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        append_config_members(grammar, buffer, core_tree_child(node, i), values, count);
}

static void
append_config_type(parse_grammar_t *grammar, core_buffer_t *buffer, parse_tree_t *config)
{
    core_buffer_t members = {0};
    size_t count = 0;
    append_config_members(grammar, &members, config, false, &count);
    if (count) core_buffer_printf(buffer, "Tuple[%.*s]", (int)members.byte_len, members.data);
    else core_buffer_printf(buffer, "nil");
    core_buffer_release(&members);
}

static bool
prepare_config(core_translation_unit_t *unit, n00bb_wrap_declaration_t *wrapper)
{
    if (!wrapper->config || wrapper->config_helper) return true;
    n00bb_tu_state_t *state = tu_state(unit);
    parse_tree_t *syntax = parse_tree_clone(wrapper->config);
    parse_tree_t *config = syntax;
    if (!config) { parse_tree_free(syntax); return false; }
    core_buffer_t source = {0};
    core_buffer_printf(&source, "private func placeholder");
    core_buffer_printf(&source, "(");
    size_t formals = 0;
    append_config_members(state->grammar, &source, config, false, &formals);
    core_buffer_printf(&source, ")");
    core_buffer_printf(&source, " -> ");
    append_config_type(state->grammar, &source, config);
    core_buffer_printf(&source, " { return ");
    size_t count = 0;
    core_buffer_t values = {0};
    append_config_members(state->grammar, &values, config, true, &count);
    if (count) core_buffer_printf(&source, "(%.*s%s)", (int)values.byte_len, values.data, count == 1 ? "," : "");
    else core_buffer_printf(&source, "nil");
    core_buffer_release(&values);
    core_buffer_printf(&source, " }\n");
    parse_tree_free(syntax);
    parse_tree_t *root = n00bb_wrap_parse_tree(state->grammar, core_buffer_string(&source));
    core_buffer_release(&source);
    parse_tree_t *function = n00bb_find_node(state->grammar, root, CORE_STRING_STATIC("func-def"));
    if (!function) { parse_tree_free(root); return false; }
    parse_tree_t *signature = child_nt(state->grammar, function, CORE_STRING_STATIC("func-type-signature"));
    parse_tree_t *parameters = child_nt(state->grammar, signature, CORE_STRING_STATIC("param-decl"));
    parse_tree_t *original = parse_tree_clone(child_nt(state->grammar, wrapper->config, CORE_STRING_STATIC("param-decl")));
    if (!original) { parse_tree_free(root); return false; }
    for (size_t i = 0; i < core_tree_num_children(signature); i++)
        if (core_tree_child(signature, i) == parameters) {
            if (!core_tree_set_child(signature, i, original)) { parse_tree_free(root); return false; }
            parse_tree_free(parameters);
            break;
        }
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_%.*s_config", (int)wrapper->symbol->name.u8_bytes, wrapper->symbol->name.data);
    parse_tree_t *identifier = parse_tree_make_synthetic_token(PARSE_TOK_IDENTIFIER, core_buffer_string(&name));
    core_buffer_release(&name);
    parse_tree_t *old_name = core_tree_child(function, 1);
    if (!identifier || !core_tree_set_child(function, 1, identifier)) { parse_tree_free(root); return false; }
    parse_tree_free(old_name);
    parse_tree_t *top = n00bb_find_node(state->grammar, root, CORE_STRING_STATIC("top-level-stmt"));
    parse_tree_t *copy = parse_tree_clone(top);
    parse_tree_free(root);
    if (!copy || !core_tree_add_child(n00bb_tu_parsed_tree(state), copy)) { parse_tree_free(copy); return false; }
    wrapper->config_helper = n00bb_find_node(state->grammar, copy, CORE_STRING_STATIC("func-def"));
    return n00bb_semantic_generated_declaration(unit, copy, false);
}

static bool
wrapper_input_members(core_translation_unit_t *unit, const n00bb_wrap_declaration_t *wrapper,
                      parse_tree_t *node, core_list_t(th_member) *members)
{
    if (!node || core_tree_is_leaf(node)) return true;
    parse_grammar_t *grammar = tu_state(unit)->grammar;
    if (formal_node(grammar, node)) {
        parse_tree_t *syntax = child_nt(grammar, node, CORE_STRING_STATIC("type-spec"));
        if (!syntax || !n00bb_semantic_type_template(unit, syntax, wrapper->declaration)) return false;
        core_list_push(*members, ((th_member){.name = n00bb_parameter_name(node), .type = parse_tree_type(syntax)}));
        return true;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!wrapper_input_members(unit, wrapper, core_tree_child(node, i), members)) return false;
    return true;
}

th_type *
n00bb_wrapper_input_type(n00bb_link_analysis_t *analysis, th_type *wrapped)
{
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(
        n00bb_nominal_symbol(analysis, wrapped, nullptr));
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    if (!wrapper || !wrapper->config) return th_nil(types);
    core_translation_unit_t *unit = unit_for_symbol(analysis->grammar, &analysis->units, wrapper->symbol);
    core_list_t(th_member) members = core_list_new(th_member);
    bool ok = unit && wrapper_input_members(unit, wrapper, wrapper->config, &members);
    th_type *result = ok ? th_record(types, members.data, members.len) : nullptr;
    core_list_t(n00bb_typevar_binding_t) variables = core_list_new(n00bb_typevar_binding_t);
    signature_typevars_for_symbol(wrapper->symbol, &variables);
    for (size_t i = 0; result && i < variables.len; i++)
        if (core_string_eq(variables.data[i].name, CORE_STRING_STATIC("Inner"))) {
            const th_type *from = variables.data[i].type;
            th_type *to = th_named_arg(th_resolve(wrapped), 0)->type;
            result = th_type_clone_replacing(types, result, &from, &to, 1);
            break;
        }
    core_list_free(variables);
    core_list_free(members);
    return result;
}

static bool
prepare_hook(core_translation_unit_t *unit, n00bb_wrap_declaration_t *wrapper,
             parse_tree_t *hook, parse_tree_t **saved)
{
    if (!hook || *saved) return true;
    n00bb_tu_state_t *state = tu_state(unit);
    parse_tree_t *syntax = n00bb_wrap_parse_tree(state->grammar, wrapper->source);
    if (!syntax) return false;
    core_buffer_t source = {0};
    core_buffer_printf(&source, "private func placeholder(");
    size_t count = 0;
    for (parse_sym_entry_t *field = wrapper->symbol->member_scope->first_in_scope;
         field; field = field->next_in_scope) {
        if (!field->is_field || !n00bb_wrap_mentions(hook, field->name)) continue;
        if (count++) core_buffer_printf(&source, ", ");
        core_buffer_printf(&source, "modify %.*s: ", (int)field->name.u8_bytes, field->name.data);
        append_type_syntax(&source, child_nt(state->grammar,
            field_named(state->grammar, syntax, field->name), CORE_STRING_STATIC("type-spec")));
    }
    if (n00bb_wrap_mentions(hook, CORE_STRING_STATIC("self"))) {
        if (count++) core_buffer_printf(&source, ", ");
        core_buffer_printf(&source, "self: 'Inner");
    }
    core_buffer_printf(&source, ") -> nil fail: nil");
    if (wrapper->constraints && core_string_find(core_buffer_string(&source), CORE_STRING_STATIC("'Inner")) >= 0) {
        core_buffer_putc(&source, ' ');
        append_type_syntax(&source, n00bb_find_node(state->grammar, syntax, CORE_STRING_STATIC("where-clause")));
    }
    core_buffer_printf(&source, " {}\n");
    parse_tree_free(syntax);
    parse_tree_t *root = n00bb_wrap_parse_tree(state->grammar, core_buffer_string(&source));
    core_buffer_release(&source);
    parse_tree_t *function = n00bb_find_node(state->grammar, root, CORE_STRING_STATIC("func-def"));
    if (!function) { parse_tree_free(root); n00bb_tu_internal_error(unit, hook, "generating wrapper hooks", "could not parse the generated signature"); return false; }
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_%.*s_finalize", (int)wrapper->symbol->name.u8_bytes,
        wrapper->symbol->name.data);
    parse_tree_t *identifier = parse_tree_make_synthetic_token(PARSE_TOK_IDENTIFIER,
        core_buffer_string(&name));
    core_buffer_release(&name);
    parse_tree_t *old_name = core_tree_child(function, 1);
    if (!identifier || !core_tree_set_child(function, 1, identifier)) {
        parse_tree_free(root); return false;
    }
    parse_tree_free(old_name);
    parse_tree_t *body = child_nt(state->grammar, function, CORE_STRING_STATIC("body"));
    parse_tree_t *clone = parse_tree_clone(child_nt(state->grammar, hook, CORE_STRING_STATIC("body")));
    if (!clone) { parse_tree_free(root); return false; }
    for (size_t i = 0; i < core_tree_num_children(function); i++)
        if (core_tree_child(function, i) == body) {
            if (!core_tree_set_child(function, i, clone)) { parse_tree_free(root); return false; }
            parse_tree_free(body);
            break;
        }
    parse_tree_t *top = n00bb_find_node(state->grammar, root, CORE_STRING_STATIC("top-level-stmt"));
    parse_tree_t *copy = parse_tree_clone(top);
    parse_tree_free(root);
    parse_tree_t *destination = n00bb_tu_parsed_tree(state);
    if (!copy || !destination || !core_tree_add_child(destination, copy)) {
        parse_tree_free(copy); n00bb_tu_internal_error(unit, hook, "generating wrapper hooks", "could not attach the generated function"); return false;
    }
    *saved = n00bb_find_node(state->grammar, copy, CORE_STRING_STATIC("func-def"));
    return n00bb_semantic_generated_declaration(unit, copy, false);
}

static bool
prepare_finalizer(core_translation_unit_t *unit, n00bb_wrap_declaration_t *wrapper)
{
    if (wrapper->finalizer_declaration) return true;
    n00bb_tu_state_t *state = tu_state(unit);
    core_buffer_t source = {0};
    core_buffer_printf(&source, "func __finalize(consume self: Ref[%.*s['Inner]])",
        (int)wrapper->symbol->name.u8_bytes, wrapper->symbol->name.data);
    core_buffer_printf(&source, " {}\n");
    parse_tree_t *root = n00bb_wrap_parse_tree(state->grammar, core_buffer_string(&source));
    core_buffer_release(&source);
    parse_tree_t *top = n00bb_find_node(state->grammar, root, CORE_STRING_STATIC("top-level-stmt"));
    parse_tree_t *copy = top ? parse_tree_clone(top) : nullptr;
    parse_tree_free(root);
    if (!copy || !core_tree_add_child(n00bb_tu_parsed_tree(state), copy)) {
        parse_tree_free(copy);
        return false;
    }
    wrapper->finalizer_declaration = n00bb_find_node(state->grammar, copy, CORE_STRING_STATIC("func-def"));
    return n00bb_semantic_generated_declaration(unit, copy, false);
}

bool
n00bb_wrap_prepare_hooks(core_translation_unit_t *unit)
{
    n00bb_tu_state_t *state = tu_state(unit);
    core_list_t(parse_scope_ptr_t) scopes = module_scopes_in_namespace(state, CORE_STRING_STATIC("type"));
    bool ok = true;
    for (size_t i = 0; ok && i < scopes.len; i++)
        for (parse_sym_entry_t *symbol = scopes.data[i]->first_in_scope; ok && symbol;
             symbol = symbol->next_in_scope) {
            n00bb_wrap_declaration_t *wrapper = (void *)n00bb_wrap_declaration(symbol);
            if (!wrapper) continue;
            ok = prepare_config(unit, wrapper)
                && prepare_hook(unit, wrapper, wrapper->finalize, &wrapper->finalize_helper)
                && prepare_finalizer(unit, wrapper);
        }
    core_list_free(scopes);
    return ok;
}

bool
n00bb_wrap_bind_fields(core_translation_unit_t *unit, parse_tree_t *node)
{
    n00bb_tu_state_t *state = tu_state(unit);
    parse_sym_entry_t *symbol = parse_tree_sym(node);
    n00bb_wrap_declaration_t *wrapper = (void *)n00bb_wrap_declaration(symbol);
    if (!wrapper || wrapper->field_requirements
        || (!wrapper->requirement_count && !wrapper->constraints)) return true;
    core_list_t(n00bb_typevar_binding_t) variables = core_list_new(n00bb_typevar_binding_t);
    signature_typevars_for_symbol(symbol, &variables);
    th_type *inner = nullptr;
    for (size_t i = 0; i < variables.len; i++)
        if (core_string_eq(variables.data[i].name, CORE_STRING_STATIC("Inner"))) inner = variables.data[i].type;
    core_list_free(variables);
    if (!inner) return false;
    core_list_t(th_member) members = core_list_new(th_member);
    core_list_push(members, ((th_member){.name = CORE_STRING_STATIC("__wrap_requirement_inner"), .type = inner}));
    bool ok = true;
    for (size_t i = 0; ok && i < wrapper->requirement_count; i++) {
        parse_tree_t *requirement = wrapper->requirements[i];
        core_string_t name = parse_tree_leaf_text(core_tree_child(requirement, 2));
        if (reserved(name) || field_named(state->grammar, node, name)) {
            ok = n00bb_wrap_error(unit, requirement, false,
                CORE_STRING_STATIC("a required field conflicts with wrapper state or a reserved binding"));
            break;
        }
        for (size_t m = 1; ok && m < members.len; m++)
            if (core_string_eq(members.data[m].name, name))
                ok = n00bb_wrap_error(unit, requirement, false,
                    CORE_STRING_STATIC("wrapper field requirements must have distinct names"));
        parse_tree_t *specification = child_nt(state->grammar, requirement, CORE_STRING_STATIC("type-spec"));
        if (!ok || !n00bb_semantic_type_template(unit, specification, node)) { ok = false; break; }
        th_type *type = parse_tree_type(specification);
        if (!type) { ok = false; break; }
        core_list_push(members, ((th_member){.name = name, .type = type}));
    }
    if (ok && wrapper->constraints) {
        core_list_t(th_member) entries = core_list_new(th_member);
        for (size_t i = 0; ok && i < wrapper->type_requirement_count; i++) {
            const th_trait_requirement *requirement = &wrapper->type_requirements[i];
            th_member parts[3] = {{.name = CORE_STRING_STATIC("__wrap_requirement_subject"), .type = requirement->subject}};
            size_t count = 1;
            if (requirement->kind == TH_CON_IMPLEMENTS) {
                parts[count++] = (th_member){.name = CORE_STRING_STATIC("__wrap_requirement_implements"),
                    .type = th_name(state->types, requirement->iface)};
            } else if (requirement->kind == TH_CON_EXCLUDES) {
                parts[count++] = (th_member){.name = CORE_STRING_STATIC("__wrap_requirement_excludes"), .type = requirement->target};
            } else if (requirement->kind == TH_CON_METHOD) {
                parts[count++] = (th_member){.name = CORE_STRING_STATIC("__wrap_requirement_method"), .type = requirement->target};
                parts[count++] = (th_member){.name = CORE_STRING_STATIC("__wrap_requirement_name"),
                    .type = th_name(state->types, requirement->iface)};
            } else {
                ok = n00bb_wrap_error(unit, node, true,
                    CORE_STRING_STATIC("this wrapper type constraint is not implemented yet"));
                break;
            }
            core_buffer_t name = {0};
            core_buffer_printf(&name, "__wrap_requirement_%zu", i);
            th_type *entry = th_record(state->types, parts, count);
            if (entry) core_list_push(entries, ((th_member){.name = store_semantic_string(state, core_buffer_string(&name)), .type = entry}));
            else ok = false;
            core_buffer_release(&name);
        }
        th_type *bounds = ok ? th_record(state->types, entries.data, entries.len) : nullptr;
        core_list_free(entries);
        ok = bounds != nullptr;
        if (ok) core_list_push(members, ((th_member){.name = CORE_STRING_STATIC("__wrap_requirement_bounds"), .type = bounds}));
    }
    if (ok) wrapper->field_requirements = th_record(state->types, members.data, members.len);
    core_list_free(members);
    return ok && wrapper->field_requirements;
}

bool
n00bb_wrap_fields_metadata(core_translation_unit_t *unit, parse_sym_entry_t *symbol,
                           core_buffer_t *out)
{
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
    if (!wrapper || (!wrapper->requirement_count && !wrapper->constraints)) return true;
    if (!wrapper->field_requirements) return false;
    th_type_writer_t *writer = th_type_writer_new(tu_state(unit)->types);
    uint32_t root = writer ? th_type_writer_add(writer, wrapper->field_requirements) : 0;
    uint8_t index[4] = {root, root >> 8, root >> 16, root >> 24};
    if (root) core_buffer_append(out, (const char *)index, sizeof(index));
    bool ok = root && th_type_writer_finish(writer, out);
    th_type_writer_free(writer);
    return ok;
}

bool
n00bb_wrap_restore_fields(core_translation_unit_t *unit, parse_sym_entry_t *symbol,
                          const uint8_t *data, size_t size)
{
    n00bb_wrap_declaration_t *wrapper = (void *)n00bb_wrap_declaration(symbol);
    if (!wrapper || !data || size < 4) return false;
    uint32_t root = (uint32_t)data[0] | (uint32_t)data[1] << 8
        | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
    size_t consumed = 0;
    th_type_reader_t *reader = th_type_reader_open(tu_state(unit)->types, data + 4, size - 4, &consumed);
    th_type *type = reader ? th_type_reader_get(reader, root) : nullptr;
    bool ok = type && consumed == size - 4 && th_kind_of(th_resolve(type)) == TH_RECORD
        && th_record_len(th_resolve(type)) == wrapper->requirement_count + 1 + (wrapper->constraints != nullptr);
    if (ok) wrapper->field_requirements = type;
    th_type_reader_free(reader);
    return ok;
}

bool
n00bb_wrap_method_requirement(core_translation_unit_t *unit, const th_trait_requirement *requirement)
{
    n00bb_tu_state_t *state = tu_state(unit);
    th_ctx *types = state->types;
    th_env_method_t method = {0};
    th_type *signature = nullptr;
    if (th_env_method_resolve_by_name(types, th_resolve(requirement->subject),
            requirement->iface, &method, nullptr) == TH_ENV_METHOD_FOUND) signature = method.signature;
    else if (state->link_analysis) {
        ir_func_t *operation = n00bb_wrapper_operation(state->link_analysis,
            th_resolve(requirement->subject), requirement->iface, SIZE_MAX);
        if (operation) signature = operation->type;
    }
    if (!signature) return false;
    signature = th_resolve(signature);
    if (th_kind_of(signature) != TH_FUNCTION || !th_func_nparams(signature)) return false;
    size_t count = th_func_nparams(signature) - 1;
    th_param *parameters = core_alloc_array(th_param, count + 1);
    th_kwparam *keywords = core_alloc_array(th_kwparam, th_func_nkw(signature) + 1);
    if (!parameters || !keywords) { core_free(parameters); core_free(keywords); return false; }
    for (size_t i = 0; i < count; i++) parameters[i] = *th_func_param(signature, i + 1);
    for (size_t i = 0; i < th_func_nkw(signature); i++) keywords[i] = *th_func_kw(signature, i);
    th_type *tail = th_func_with_error(types, th_func_ret(signature), th_func_error(signature),
        parameters, count, th_func_rest(signature), keywords, th_func_nkw(signature));
    bool matches = tail && th_match(requirement->target, tail);
    core_free(parameters);
    core_free(keywords);
    return matches;
}

static bool
contains_bound_type(th_type *type)
{
    type = type ? th_resolve(type) : nullptr;
    if (!type) return false;
    th_kind kind = th_kind_of(type);
    if (kind == TH_BOUND || kind == TH_BINDER) return true;
    if (kind == TH_NAMED)
        for (size_t a = 0; a < th_named_nargs(type); a++) {
            const th_arg *argument = th_named_arg(type, a);
            if (argument && argument->kind == TH_ARG_TYPE && contains_bound_type(argument->type)) return true;
        }
    if (kind == TH_INDIRECTION) return contains_bound_type(th_ind_referent(type));
    if (kind == TH_SEQUENCE) return contains_bound_type(th_seq_elem(type));
    if (kind == TH_RECORD)
        for (size_t f = 0; f < th_record_len(type); f++)
            if (contains_bound_type(th_record_member(type, f)->type)) return true;
    if (kind == TH_SUM)
        for (size_t a = 0; a < th_sum_len(type); a++)
            if (contains_bound_type(th_sum_arm(type, a))) return true;
    if (kind == TH_FUNCTION) {
        if (contains_bound_type(th_func_ret(type)) || contains_bound_type(th_func_error(type))) return true;
        for (size_t p = 0; p < th_func_nparams(type); p++)
            if (contains_bound_type(th_func_param(type, p)->type)) return true;
        const th_param *rest = th_func_rest(type);
        if (rest && contains_bound_type(rest->type)) return true;
        for (size_t k = 0; k < th_func_nkw(type); k++)
            if (contains_bound_type(th_func_kw(type, k)->type)) return true;
    }
    return false;
}

bool
n00bb_wrap_validate_bounds(core_translation_unit_t *unit, parse_tree_t *site,
                           parse_sym_entry_t *symbol, th_type *inner)
{
    n00bb_tu_state_t *state = tu_state(unit);
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
    if (!wrapper || !wrapper->constraints || !th_is_closed(state->types, inner) || contains_bound_type(inner))
        return true;
    if (!wrapper->field_requirements)
        return n00bb_wrap_error(unit, site, true,
            CORE_STRING_STATIC("wrapper constraints have not been resolved"));
    th_type *requirements = th_type_clone_fresh(state->types, wrapper->field_requirements);
    th_type *parameter = nullptr, *bounds = nullptr;
    for (size_t i = 0; requirements && i < th_record_len(th_resolve(requirements)); i++) {
        const th_member *field = th_record_member(th_resolve(requirements), i);
        if (core_string_eq(field->name, CORE_STRING_STATIC("__wrap_requirement_inner"))) parameter = field->type;
        if (core_string_eq(field->name, CORE_STRING_STATIC("__wrap_requirement_bounds"))) bounds = field->type;
    }
    if (!parameter || !bounds || !th_match(parameter, inner))
        return n00bb_wrap_error(unit, site, false,
            CORE_STRING_STATIC("the inner type is incompatible with the wrapper constraints"));
    for (size_t i = 0; i < th_record_len(th_resolve(bounds)); i++) {
        th_type *entry = th_resolve(th_record_member(th_resolve(bounds), i)->type);
        th_trait_requirement requirement = {0};
        for (size_t p = 0; p < th_record_len(entry); p++) {
            const th_member *part = th_record_member(entry, p);
            if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_subject"))) requirement.subject = part->type;
            else if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_implements"))) {
                requirement.kind = TH_CON_IMPLEMENTS;
                th_named_info(th_resolve(part->type), &requirement.iface, nullptr, nullptr);
            } else if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_excludes"))) {
                requirement.kind = TH_CON_EXCLUDES;
                requirement.target = part->type;
            } else if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_method"))) {
                requirement.kind = TH_CON_METHOD;
                requirement.target = part->type;
            } else if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_name"))) {
                th_named_info(th_resolve(part->type), &requirement.iface, nullptr, nullptr);
            }
        }
        if (!requirement.subject) return false;
        if (requirement.kind == TH_CON_IMPLEMENTS) {
            if (th_env_implements(state->types, th_resolve(requirement.subject), requirement.iface)) continue;
            core_buffer_t message = {0};
            core_buffer_printf(&message, "the inner type does not implement required trait `%.*s`",
                (int)requirement.iface.u8_bytes, requirement.iface.data);
            n00bb_wrap_error(unit, site, false, core_buffer_string(&message));
            core_buffer_release(&message);
            return false;
        }
        if (requirement.kind == TH_CON_EXCLUDES) {
            if (!th_same_type(requirement.subject, requirement.target)) continue;
            return n00bb_wrap_error(unit, site, false,
                CORE_STRING_STATIC("the inner type is excluded by the wrapper constraints"));
        }
        if (requirement.kind == TH_CON_METHOD) {
            if (n00bb_wrap_method_requirement(unit, &requirement)) continue;
            core_buffer_t message = {0};
            core_buffer_printf(&message, "the inner type does not satisfy required method `%.*s`",
                (int)requirement.iface.u8_bytes, requirement.iface.data);
            n00bb_wrap_error(unit, site, false, core_buffer_string(&message));
            core_buffer_release(&message);
            return false;
        }
        return n00bb_wrap_error(unit, site, true,
            CORE_STRING_STATIC("this wrapper type constraint is not implemented yet"));
    }
    return true;
}

bool
n00bb_wrap_function_handlers(const n00bb_wrap_declaration_t *wrapper)
{
    if (!wrapper) return false;
    return true;
}


th_type *
n00bb_wrapper_arguments_signature(th_type *type)
{
    type = type ? th_resolve(type) : nullptr;
    if (type && th_kind_of(type) == TH_INDIRECTION) type = th_resolve(th_ind_referent(type));
    core_string_t name = {0};
    if (!type || !th_named_info(type, &name, nullptr, nullptr)
        || !core_string_eq(name, CORE_STRING_STATIC("__wrap_Arguments"))
        || th_named_nargs(type) != 1) return nullptr;
    const th_arg *argument = th_named_arg(type, 0);
    return argument && argument->kind == TH_ARG_TYPE
        && th_kind_of(th_resolve(argument->type)) == TH_FUNCTION ? th_resolve(argument->type) : nullptr;
}

th_type *
n00bb_wrapper_arguments_type(th_ctx *types, th_type *signature)
{
    th_arg argument = {.kind = TH_ARG_TYPE, .type = signature};
    th_type *type = th_apply(types, CORE_STRING_STATIC("__wrap_Arguments"), &argument, 1);
    size_t count = th_func_nparams(th_resolve(signature));
    th_member *slots = core_alloc_array(th_member, count);
    if (!type || (!slots && count)) { core_free(slots); return nullptr; }
    for (size_t p = 0; p < count; p++) {
        core_buffer_t name = {0};
        core_buffer_printf(&name, "__wrap_slot_%08zu", p);
        slots[p] = (th_member){.name = core_string_dup(core_buffer_string(&name)),
            .type = th_ind(types, 0, th_func_param(th_resolve(signature), p)->type)};
        core_buffer_release(&name);
    }
    th_type *representation = th_record(types, slots, count);
    for (size_t p = 0; p < count; p++) core_free(slots[p].name.data);
    core_free(slots);
    return representation && th_type_define(types, type, representation) ? type : nullptr;
}


bool
n00bb_wrap_argument_specialization(ir_func_t *function, const ir_instr_t *call)
{
    function = function ? n00bb_cached_body(function) : nullptr;
    if (!function || th_is_closed(ir_module_types(function->owner), function->type)) return true;
    for (uint32_t p = 0; p < ir_call_argument_count(call); p++) {
        const ir_value_t *value = ir_call_argument(call, p).value;
        if (value && n00bb_wrapper_arguments_signature(value->type))
            return ir_annot_set_bool(ir_module_ctx(function->owner), &function->annots,
                N00BB_WRAP_SPECIALIZE_KEY, true);
    }
    return true;
}
