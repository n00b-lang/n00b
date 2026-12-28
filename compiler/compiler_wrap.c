#include "compiler_wrap.h"

#include "wrap_archive.h"
#include "compiler_cache.h"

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
    const n00bb_wrap_declaration_t *wrapper = symbol
        ? parse_sym_binding(symbol, N00BB_WRAP_DECLARATION_KEY) : nullptr;
    if (wrapper) return wrapper;
    const parse_sym_entry_t *origin = symbol
        ? canonical_symbol((parse_sym_entry_t *)symbol) : nullptr;
    return origin && origin != symbol
        ? parse_sym_binding(origin, N00BB_WRAP_DECLARATION_KEY) : nullptr;
}

core_string_t
n00bb_wrap_clause_target(const n00bb_wrap_clause_t *clause)
{
    if (!clause) return (core_string_t){0};
    return clause->archived ? clause->archived_target
        : clause->target ? first_token_text(clause->target)
                         : (core_string_t){0};
}

bool
n00bb_wrap_clause_has_body(const n00bb_wrap_clause_t *clause)
{
    return clause && (clause->archived ? clause->archived_body
                                      : clause->body != nullptr);
}

bool
n00bb_wrap_is_layer_type(th_ctx *types, th_type *type)
{
    (void)types;
    type = type ? th_resolve(type) : nullptr;
    core_string_t name = {0};
    return type && th_named_info(type, &name, nullptr, nullptr)
        && core_string_eq(name, N00BB_WRAP_LAYER_NAME);
}

const n00bb_wrap_declaration_t *
n00bb_wrap_self_type(core_translation_unit_t *unit, th_type *type)
{
    n00bb_tu_state_t *state = tu_state(unit);
    type = type ? th_resolve(type) : nullptr;
    if (!state || !state->types || !type
        || n00bb_wrap_is_layer_type(state->types, type))
        return nullptr;
    th_type *named = type;
    if (th_kind_of(named) == TH_INDIRECTION)
        named = th_resolve(th_ind_referent(named));
    if (named && th_kind_of(named) == TH_NAMED) {
        core_string_t shape_name = {0};
        th_named_info(named, &shape_name, nullptr, nullptr);
        if (core_string_ends_with(shape_name,
                CORE_STRING_STATIC(".__fields")))
            named = nullptr;
    }
    parse_sym_entry_t *symbol = named
        ? type_symbol_in_loaded_imports(unit, state->types, named, nullptr)
        : nullptr;
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
    return wrapper && wrapper->symbol == symbol ? wrapper : nullptr;
}

static core_string_t
clause_word(parse_grammar_t *grammar, parse_tree_t *node, core_string_t nt)
{
    parse_tree_t *child = child_nt(grammar, node, nt);
    return child ? first_token_text(child) : (core_string_t){0};
}

static core_string_t
added_keyword_name(parse_grammar_t *grammar, parse_tree_t *node)
{
    (void)grammar;
    if (!node) return (core_string_t){0};
    if (core_tree_is_leaf(node)) {
        core_string_t text = parse_tree_leaf_text(node);
        return core_string_eq(text, CORE_STRING_STATIC("+"))
            ? (core_string_t){0} : text;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        core_string_t found = added_keyword_name(grammar,
            core_tree_child(node, i));
        if (found.u8_bytes) return found;
    }
    return (core_string_t){0};
}

static bool
tree_has_child_nt(parse_grammar_t *grammar, parse_tree_t *node,
                  core_string_t nt)
{
    if (!node || core_tree_is_leaf(node)) return false;
    if (nt_is(grammar, node, nt)) return true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (tree_has_child_nt(grammar, core_tree_child(node, i), nt))
            return true;
    return false;
}

static bool
validate_added_keywords(parse_grammar_t *grammar,
                        core_translation_unit_t *unit, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return true;
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-key-binding"))) {
        bool added = core_string_eq(first_token_text(node),
            CORE_STRING_STATIC("+"));
        bool has_default = tree_has_child_nt(grammar, node,
            CORE_STRING_STATIC("assign-op"));
        if (added && !has_default) {
            core_diagnostics_t *diagnostics =
                core_translation_unit_diagnostics(unit);
            core_string_t name = added_keyword_name(grammar, node);
            return diagnostics
                && n00bb_report(diagnostics, unit,
                    N00B_DIAG_WRAP_ADDED_KEYWORD_NEEDS_DEFAULT,
                    link_source_location(node),
                    N00B_TEXT_A_WRAPPER_ADDED_KEYWORD_PARAMETER,
                    N00BB_ARGS(ARG_TEXT(name)));
        }
        return true;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!validate_added_keywords(grammar, unit,
                core_tree_child(node, i))) return false;
    return true;
}

typedef struct {
    size_t ordinary;
    size_t optional;
    bool error_handling;
} proceed_facts_t;

static void
proceed_facts(parse_grammar_t *grammar, parse_tree_t *node,
              proceed_facts_t *out)
{
    if (!node) return;
    if (nt_is(grammar, node, CORE_STRING_STATIC("proceed-expr"))) {
        if (core_tree_num_children(node) > 1) out->optional++;
        else out->ordinary++;
    }
    if (nt_is(grammar, node, CORE_STRING_STATIC("try-stmt"))
        || nt_is(grammar, node, CORE_STRING_STATIC("try-value-expr")))
        out->error_handling = true;
    if (nt_is(grammar, node, CORE_STRING_STATIC("postfix-expr"))
        && core_tree_num_children(node) > 1) {
        parse_tree_t *last = core_tree_child(node,
            core_tree_num_children(node) - 1);
        if (core_string_eq(first_token_text(last), CORE_STRING_STATIC("!")))
            out->error_handling = true;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        proceed_facts(grammar, core_tree_child(node, i), out);
}

bool
n00bb_wrap_clause_optional_proceed(parse_grammar_t *grammar,
    const n00bb_wrap_clause_t *clause)
{
    proceed_facts_t facts = {0};
    if (clause) proceed_facts(grammar, clause->body, &facts);
    return facts.optional != 0;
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
        .function_result = child_nt(grammar, node,
            CORE_STRING_STATIC("function-result")),
        .predicate = child_nt(grammar, node,
            CORE_STRING_STATIC("wrapper-predicate")),
        .body = child_nt(grammar, node, CORE_STRING_STATIC("body")),
        .scope = clause_word(grammar, node,
            CORE_STRING_STATIC("wrapper-scope")),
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

    if (out->signature
        && !validate_added_keywords(grammar, unit, out->signature))
        return false;

    proceed_facts_t facts = {0};
    proceed_facts(grammar, out->body, &facts);
    if (facts.optional && facts.ordinary)
        return wrap_error(unit, node, N00B_DIAG_WRAP_PROCEED_MIXED,
            N00B_TEXT_WRAP_PROCEED_MIXED_DETAIL);
    core_string_t target = out->target
        ? first_token_text(out->target) : (core_string_t){0};
    if (facts.optional
        && (!out->target || !is_func
            || core_string_eq(target, CORE_STRING_STATIC("__init"))))
        return wrap_error(unit, node, N00B_DIAG_WRAP_PROCEED_OPTIONAL_TARGET,
            N00B_TEXT_WRAP_PROCEED_OPTIONAL_TARGET_DETAIL);
    if (facts.optional && facts.error_handling)
        return wrap_error(unit, node, N00B_DIAG_WRAP_PROCEED_OPTIONAL_ERRORS,
            N00B_TEXT_WRAP_PROCEED_OPTIONAL_ERRORS_DETAIL);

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

static bool
resolve_wrapper_fields(parse_grammar_t *grammar, core_translation_unit_t *unit,
                       const n00bb_wrap_declaration_t *wrapper,
                       core_list_t(parse_sym_entry_ptr_t) *fields)
{
    *fields = core_list_new(parse_sym_entry_ptr_t);
    bool ok = !wrapper->member_scope
        || record_fields_in_source_order(wrapper->member_scope, fields);
    for (size_t i = 0; ok && i < fields->len; i++) {
        parse_sym_entry_t *field = fields->data[i];
        if (!field->type) {
            field->type = declared_type_from_node(grammar, unit,
                                                  field->decl_node);
            if (field->type) parse_tree_set_type(field->decl_node, field->type);
        }
        if (!field->type) ok = false;
    }
    return ok;
}

static bool
define_self_type(parse_grammar_t *grammar, core_translation_unit_t *unit,
                 n00bb_wrap_declaration_t *wrapper)
{
    n00bb_tu_state_t *state = tu_state(unit);
    parse_sym_entry_t *symbol = wrapper->symbol;
    if (!state->types) return false;
    if (!symbol->type) {
        core_buffer_t qualified = {0};
        append_module_type_name(unit, symbol->name, &qualified);
        symbol->type = th_name(state->types, core_buffer_string(&qualified));
        core_buffer_release(&qualified);
        if (!symbol->type) return false;
        symbol->adt_kind = CORE_STRING_STATIC("object");
        parse_tree_set_type(wrapper->declaration, symbol->type);
    }
    if (th_kind_of(th_resolve(symbol->type)) != TH_NAMED) return false;
    core_list_t(parse_sym_entry_ptr_t) fields;
    bool ok = resolve_wrapper_fields(grammar, unit, wrapper, &fields);
    th_member *members = ok && fields.len
        ? core_alloc_array(th_member, fields.len) : nullptr;
    if (fields.len && !members) ok = false;
    for (size_t i = 0; ok && i < fields.len; i++)
        members[i] = (th_member){
            .name = fields.data[i]->name, .type = fields.data[i]->type};
    th_type *record = ok ? th_record(state->types, members, fields.len)
                         : nullptr;
    core_buffer_t shape_name = {0};
    if (record) {
        core_string_t name = {0};
        th_named_info(th_resolve(symbol->type), &name, nullptr, nullptr);
        core_buffer_printf(&shape_name, "%.*s%s", (int)name.u8_bytes,
            name.data, n00bb_object_shape_suffix);
    }
    th_type *shape = record
        ? th_apply(state->types, core_buffer_string(&shape_name), nullptr, 0)
        : nullptr;
    ok = record && shape
        && th_type_define(state->types, shape, record)
        && th_type_define(state->types, symbol->type,
                          th_ind(state->types, 0, shape));
    core_buffer_release(&shape_name);
    core_free(members);
    core_list_free(fields);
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
    if (!state) return false;

    n00bb_wrap_declaration_t *wrapper = core_arena_alloc(&state->semantic_values,
                                                         sizeof(*wrapper));
    if (!wrapper) return false;
    state->declares_wrappers = true;
    *wrapper = (n00bb_wrap_declaration_t){
        .unit = unit,
        .symbol = symbol,
        .declaration = node,
        .member_scope = symbol->member_scope,
    };
    if (!parse_sym_set_binding(symbol, N00BB_WRAP_DECLARATION_KEY, wrapper))
        return false;
    core_list_push(state->wrap_declarations, wrapper);

    parse_tree_t *body = child_nt(grammar, node,
        CORE_STRING_STATIC("wrapper-body"));
    if (!define_self_type(grammar, unit, wrapper)) return false;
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

static bool
wrapper_field_conflict(th_type *inner_shape, core_string_t name)
{
    inner_shape = inner_shape ? th_resolve(inner_shape) : nullptr;
    if (!inner_shape || th_kind_of(inner_shape) != TH_RECORD) return false;
    return th_record_lookup(inner_shape, name) != nullptr;
}

th_type *
n00bb_wrap_layer_type(core_translation_unit_t *unit,
                       const n00bb_wrap_declaration_t *wrapper, th_type *inner)
{
    n00bb_tu_state_t *state = tu_state(unit);
    parse_grammar_t *grammar = state ? state->grammar : nullptr;
    if (!state || !state->types || !wrapper || !wrapper->symbol || !inner)
        return nullptr;
    inner = th_resolve(inner);

    uintptr_t cache_key = ((uintptr_t)wrapper->symbol
        ^ ((uintptr_t)th_hash(state->types, inner) << 1));
    if (state->wrap_layer_types.buckets) {
        bool found = false;
        th_type *existing = core_dict_get(&state->wrap_layer_types,
            (void *)cache_key, &found);
        if (found) return existing;
    }

    th_type *inner_shape = n00bb_record_shape(state, inner);
    inner_shape = inner_shape ? th_resolve(inner_shape) : nullptr;
    bool embedded = !inner_shape || th_kind_of(inner_shape) != TH_RECORD;
    size_t inner_count = embedded ? 1 : th_record_len(inner_shape);

    core_list_t(parse_sym_entry_ptr_t) fields;
    bool ok = resolve_wrapper_fields(grammar, unit, wrapper, &fields);
    if (!ok) { core_list_free(fields); return nullptr; }

    for (size_t i = 0; i < fields.len; i++) {
        bool conflict = embedded
            ? core_string_eq(fields.data[i]->name, N00BB_WRAP_EMBED_INNER)
            : wrapper_field_conflict(inner_shape, fields.data[i]->name);
        if (conflict) {
            core_list_free(fields);
            return nullptr;
        }
    }

    size_t total = inner_count + fields.len;
    th_member *members = core_alloc_array(th_member, total ? total : 1);
    if (!members) { core_list_free(fields); return nullptr; }
    if (embedded)
        members[0] = (th_member){.name = N00BB_WRAP_EMBED_INNER,
                                 .type = inner};
    else
        for (size_t i = 0; i < inner_count; i++)
            members[i] = *th_record_member(inner_shape, i);
    for (size_t i = 0; i < fields.len; i++)
        members[inner_count + i] = (th_member){
            .name = fields.data[i]->name,
            .type = fields.data[i]->type,
        };
    core_list_free(fields);

    th_type *record = th_record(state->types, members, total);
    core_free(members);
    if (!record) return nullptr;

    th_arg *identity = core_alloc_array(th_arg, 2);
    if (!identity) return nullptr;
    identity[0] = (th_arg){.kind = TH_ARG_TYPE, .type = inner};
    identity[1] = (th_arg){.kind = TH_ARG_TYPE,
                           .type = wrapper->symbol->type};
    th_type *shape = th_apply(state->types,
        CORE_STRING_STATIC("__wrap_Layer.__fields"), identity, 2);
    th_type *layer = th_apply(state->types, N00BB_WRAP_LAYER_NAME,
                              identity, 2);
    core_free(identity);
    if (!shape || !layer
        || !th_type_define(state->types, shape, record)
        || !th_type_define(state->types, layer,
                           th_ind(state->types, 0, shape)))
        return nullptr;
    if (!state->wrap_layers.buckets)
        core_dict_init(&state->wrap_layers, nullptr, nullptr);
    core_dict_put(&state->wrap_layers,
                  (void *)(uintptr_t)th_hash(state->types, layer),
                  (void *)wrapper);
    if (!state->wrap_layer_types.buckets)
        core_dict_init(&state->wrap_layer_types, nullptr, nullptr);
    core_dict_put(&state->wrap_layer_types, (void *)cache_key, layer);
    return layer;
}

typedef struct {
    const th_type *variable;
    th_type *actual;
} wrap_signature_binding_t;
core_list_decl(wrap_signature_binding_t);

static bool
wrap_signature_binding_collect(void *context, th_type *variable,
                               th_type *value)
{
    core_list_t(wrap_signature_binding_t) *bindings = context;
    core_list_push(*bindings,
                   ((wrap_signature_binding_t){variable, value}));
    return true;
}

th_type *
n00bb_wrap_close_inner_signature(th_ctx *types, th_type *signature,
                                 th_type *inner)
{
    signature = signature ? th_resolve(signature) : nullptr;
    inner = inner ? th_resolve(inner) : nullptr;
    if (!types || !signature || !inner
        || th_kind_of(signature) != TH_FUNCTION
        || th_is_closed(types, signature))
        return signature;
    const th_param *self = th_func_nparams(signature)
        ? th_func_param(signature, 0) : nullptr;
    if (!self || !self->type) return signature;
    core_list_t(wrap_signature_binding_t) bindings =
        core_list_new(wrap_signature_binding_t);
    bool matched = th_match_each(self->type, inner,
                                 wrap_signature_binding_collect, &bindings);
    th_type *closed = nullptr;
    if (matched && bindings.len) {
        const th_type **from = core_alloc_array(const th_type *, bindings.len);
        th_type **to = core_alloc_array(th_type *, bindings.len);
        for (size_t i = 0; i < bindings.len; i++) {
            from[i] = bindings.data[i].variable;
            to[i] = bindings.data[i].actual;
        }
        if (from && to)
            closed = th_type_clone_replacing(types, signature, from, to,
                                             bindings.len);
        core_free(from);
        core_free(to);
    }
    core_list_free(bindings);
    return closed ? th_resolve(closed) : signature;
}

const n00bb_wrap_declaration_t *
n00bb_wrap_layer_declaration(core_translation_unit_t *unit, th_type *layer)
{
    n00bb_tu_state_t *state = tu_state(unit);
    layer = layer ? th_resolve(layer) : nullptr;
    if (!state || !layer) return nullptr;
    if (th_kind_of(layer) == TH_INDIRECTION)
        layer = th_resolve(th_ind_referent(layer));
    if (!layer || th_kind_of(layer) != TH_NAMED) return nullptr;
    core_string_t name = {0};
    th_named_info(layer, &name, nullptr, nullptr);
    if (core_string_ends_with(name, CORE_STRING_STATIC(".__fields")))
        return nullptr;
    if (!state->wrap_layers.buckets) return nullptr;
    return core_dict_get(&state->wrap_layers,
                         (void *)(uintptr_t)th_hash(state->types, layer),
                         nullptr);
}

const n00bb_wrap_clause_t *
n00bb_wrap_find_clause(const n00bb_wrap_declaration_t *wrapper,
                       core_string_t target)
{
    if (!wrapper || !target.u8_bytes) return nullptr;
    for (size_t c = 0; c < wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
        if (clause->attachment != N00BB_WRAP_ATTACHMENT_FUNCTION
            || !n00bb_wrap_clause_target(clause).u8_bytes) continue;
        if (core_string_eq(n00bb_wrap_clause_target(clause), target))
            return clause;
    }
    return nullptr;
}

typedef struct {
    n00bb_wrap_pred_t **items;
    size_t len;
    bool failed;
} wrap_pred_list_t;

static n00bb_wrap_pred_t *
wrap_archive_pred(parse_grammar_t *grammar, parse_tree_t *node)
{
    if (!node) return nullptr;
    if (nt_is(grammar, node, CORE_STRING_STATIC("effect-query"))) {
        core_string_t word = clause_word(grammar, node,
            CORE_STRING_STATIC("effect-query-word"));
        core_string_t target = clause_word(grammar, node,
            CORE_STRING_STATIC("effect-query-name"));
        uint8_t op = !core_string_eq(target, CORE_STRING_STATIC("self"))
            ? UINT8_MAX
            : core_string_eq(word, CORE_STRING_STATIC("may_write"))
                ? N00BB_WRAP_PRED_MAY_WRITE
            : core_string_eq(word, CORE_STRING_STATIC("may_read"))
                ? N00BB_WRAP_PRED_MAY_READ : UINT8_MAX;
        if (op == UINT8_MAX) return nullptr;
        n00bb_wrap_pred_t *query = core_alloc(n00bb_wrap_pred_t);
        if (query) *query = (n00bb_wrap_pred_t){.op = op};
        return query;
    }
    parse_tree_t *not_op = nt_is(grammar, node,
        CORE_STRING_STATIC("unary-expr"))
        ? child_nt(grammar, node, CORE_STRING_STATIC("not-op")) : nullptr;
    bool is_and = !not_op
        && nt_is(grammar, node, CORE_STRING_STATIC("and-expr"))
        && child_nt(grammar, node, CORE_STRING_STATIC("and-op"));
    bool is_or = !not_op && !is_and
        && nt_is(grammar, node, CORE_STRING_STATIC("or-expr"))
        && child_nt(grammar, node, CORE_STRING_STATIC("or-op"));
    if (not_op || is_and || is_or) {
        wrap_pred_list_t collected = {0};
        for (size_t i = 0; i < core_tree_num_children(node); i++) {
            parse_tree_t *child = core_tree_child(node, i);
            if (child == not_op || core_tree_is_leaf(child)) continue;
            n00bb_wrap_pred_t *converted = wrap_archive_pred(grammar, child);
            if (!converted) continue;
            n00bb_wrap_pred_t **grown = realloc(collected.items,
                (collected.len + 1) * sizeof(*grown));
            if (!grown) {
                collected.failed = true;
                break;
            }
            collected.items = grown;
            collected.items[collected.len++] = converted;
            if (not_op) break;
        }
        if (not_op && collected.len > 1) collected.failed = true;
        if (collected.failed
            || (!collected.len && (not_op || is_and || is_or))) {
            for (size_t i = 0; i < collected.len; i++)
                core_free(collected.items[i]);
            free(collected.items);
            return nullptr;
        }
        n00bb_wrap_pred_t *combined = core_alloc(n00bb_wrap_pred_t);
        if (!combined) {
            for (size_t i = 0; i < collected.len; i++)
                core_free(collected.items[i]);
            free(collected.items);
            return nullptr;
        }
        *combined = (n00bb_wrap_pred_t){
            .op = (uint8_t)(not_op ? N00BB_WRAP_PRED_NOT
                : is_and ? N00BB_WRAP_PRED_AND : N00BB_WRAP_PRED_OR),
            .children = collected.items,
            .child_count = collected.len,
        };
        return combined;
    }
    if (core_tree_is_leaf(node)) return nullptr;
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        n00bb_wrap_pred_t *found = wrap_archive_pred(grammar,
            core_tree_child(node, i));
        if (found) return found;
    }
    return nullptr;
}

static void
wrap_archive_pred_release(n00bb_wrap_pred_t *predicate)
{
    if (!predicate) return;
    for (size_t i = 0; i < predicate->child_count; i++)
        wrap_archive_pred_release(predicate->children[i]);
    free((void *)predicate->children);
    core_free(predicate);
}

static bool
wrap_archive_added_keyword(parse_grammar_t *grammar, parse_tree_t *node,
                           core_string_t **names, size_t *count)
{
    if (!node) return true;
    if (!core_tree_is_leaf(node)
        && nt_is(grammar, node, CORE_STRING_STATIC("wrapper-key-binding"))
        && core_string_eq(first_token_text(node), CORE_STRING_STATIC("+"))) {
        core_string_t name = added_keyword_name(grammar, node);
        if (!name.u8_bytes) return false;
        core_string_t *grown = realloc(*names,
            (*count + 1) * sizeof(*grown));
        if (!grown) return false;
        *names = grown;
        (*names)[(*count)++] = name;
        return true;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!wrap_archive_added_keyword(grammar, core_tree_child(node, i),
                names, count))
            return false;
    return true;
}

static parse_sym_entry_t *
wrap_archive_receiver(parse_grammar_t *grammar, parse_tree_t *node)
{
    if (!node || core_tree_is_leaf(node)) return nullptr;
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-pos-binding"))
        && !core_string_eq(first_token_text(node), CORE_STRING_STATIC("+"))) {
        if (parse_tree_sym(node)) return parse_tree_sym(node);
        for (size_t i = 0; i < core_tree_num_children(node); i++) {
            parse_sym_entry_t *symbol = wrap_archive_receiver(grammar,
                core_tree_child(node, i));
            if (symbol) return symbol;
        }
        return nullptr;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        parse_sym_entry_t *symbol = wrap_archive_receiver(grammar,
            core_tree_child(node, i));
        if (symbol) return symbol;
    }
    return nullptr;
}

static bool
wrap_archive_proceeds(parse_tree_t *node)
{
    if (!node) return false;
    if (core_tree_is_leaf(node))
        return core_string_eq(parse_tree_leaf_text(node),
                              CORE_STRING_STATIC("proceed"));
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (wrap_archive_proceeds(core_tree_child(node, i))) return true;
    return false;
}

bool
n00bb_wrap_archive_declaration(parse_grammar_t *grammar,
    n00bb_tu_state_t *state, const n00bb_wrap_declaration_t *wrapper,
    core_buffer_t *out)
{
    (void)state;
    if (!wrapper || !out || !wrapper->symbol
        || !wrapper->symbol->type) return false;
    bool ok = true;
    n00bb_wrap_archive_clause_t *clauses = wrapper->clause_count
        ? core_alloc_array(n00bb_wrap_archive_clause_t,
              wrapper->clause_count)
        : nullptr;
    if (wrapper->clause_count && !clauses) return false;
    memset(clauses, 0, wrapper->clause_count * sizeof(*clauses));
    for (size_t c = 0; ok && c < wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
        n00bb_wrap_archive_clause_t *archived = &clauses[c];
        archived->ordinal = clause->ordinal;
        archived->attachment = (uint8_t)clause->attachment;
        archived->has_body = clause->body != nullptr;
        archived->proceeds = wrap_archive_proceeds(clause->body);
        archived->has_target = clause->target != nullptr;
        archived->scope = clause->scope;
        if (clause->target)
            archived->target = first_token_text(clause->target);
        if (clause->predicate) {
            archived->predicate = wrap_archive_pred(grammar,
                clause->predicate);
            if (!archived->predicate) {
                ok = false;
                break;
            }
            archived->has_predicate = true;
        }
        if (clause->signature
            && !wrap_archive_added_keyword(grammar, clause->signature,
                (core_string_t **)&archived->keywords,
                &archived->keyword_count)) {
            ok = false;
            break;
        }
    }
    core_buffer_t buffer = {0};
    if (ok) ok = n00bb_wrap_archive_write(&buffer, clauses,
        wrapper->clause_count);
    for (size_t c = 0; c < wrapper->clause_count; c++) {
        wrap_archive_pred_release(
            (n00bb_wrap_pred_t *)clauses[c].predicate);
        free((void *)clauses[c].keywords);
    }
    core_free(clauses);
    if (!ok) {
        core_buffer_release(&buffer);
        return false;
    }
    *out = buffer;
    return true;
}

static bool
wrap_archive_skip_template(n00bb_tu_state_t *state,
                           const n00bb_wrap_template_record_t *source)
{
    if (source->function_name.u8_bytes) return false;
    for (size_t i = 0; i < state->wrap_templates.len; i++) {
        const n00bb_wrap_template_record_t *other = &state->wrap_templates.data[i];
        if (other->wrapper == source->wrapper
            && other->function_name.u8_bytes
            && core_string_eq(other->method, source->method))
            return true;
    }
    return false;
}

bool
n00bb_wrap_archive_module(n00bb_tu_state_t *state, core_buffer_t *out)
{
    if (!state || !out || !state->wrap_declarations.len) return false;
    size_t count = state->wrap_declarations.len;
    n00bb_wrap_archive_declaration_t *declarations =
        core_alloc_array(n00bb_wrap_archive_declaration_t, count);
    if (!declarations) return false;
    memset(declarations, 0, count * sizeof(*declarations));
    n00bb_wrap_archive_module_t module = {
        .declarations = declarations, .declaration_count = count};
    bool ok = true;
    for (size_t d = 0; ok && d < count; d++) {
        const n00bb_wrap_declaration_t *wrapper =
            state->wrap_declarations.data[d];
        core_buffer_t single = {0};
        n00bb_wrap_archive_t parsed = {0};
        ok = n00bb_wrap_archive_declaration(state->grammar, state, wrapper,
                                            &single)
            && n00bb_wrap_archive_parse((const uint8_t *)single.data,
                                        single.byte_len, &parsed);
        core_buffer_release(&single);
        if (!ok) break;
        declarations[d].name = core_string_dup(wrapper->symbol->name);
        core_list_t(parse_sym_entry_ptr_t) fields =
            core_list_new(parse_sym_entry_ptr_t);
        ok = resolve_wrapper_fields(state->grammar, wrapper->unit, wrapper,
                                    &fields);
        n00bb_wrap_archive_field_t *stored_fields = ok && fields.len
            ? core_alloc_array(n00bb_wrap_archive_field_t, fields.len) : nullptr;
        if (ok && fields.len && !stored_fields) ok = false;
        for (size_t f = 0; ok && f < fields.len; f++) {
            parse_sym_entry_t *field = fields.data[f];
            stored_fields[f] = (n00bb_wrap_archive_field_t){
                .name = core_string_dup(field->name), .type = field->type,
                .private = core_string_eq(field->visibility,
                                         CORE_STRING_STATIC("private")),
            };
        }
        declarations[d].fields = stored_fields;
        declarations[d].field_count = fields.len;
        core_list_free(fields);
        if (!ok) break;
        declarations[d].clauses = parsed.clauses;
        declarations[d].clause_count = parsed.clause_count;
        for (size_t c = 0; c < parsed.clause_count; c++) {
            n00bb_wrap_archive_clause_t *clause = &parsed.clauses[c];
            parse_sym_entry_t *receiver = wrap_archive_receiver(state->grammar,
                wrapper->clauses[c].signature);
            clause->receiver = receiver ? receiver->type : nullptr;
            size_t templates = 0;
            for (size_t t = 0; t < state->wrap_templates.len; t++)
                if (state->wrap_templates.data[t].wrapper == wrapper
                    && state->wrap_templates.data[t].ordinal == clause->ordinal
                    && state->wrap_templates.data[t].usable
                    && !wrap_archive_skip_template(state,
                        &state->wrap_templates.data[t]))
                    templates++;
            n00bb_wrap_archive_template_t *items = templates
                ? core_alloc_array(n00bb_wrap_archive_template_t, templates)
                : nullptr;
            if (templates && !items) { ok = false; break; }
            size_t at = 0;
            for (size_t t = 0; t < state->wrap_templates.len; t++) {
                const n00bb_wrap_template_record_t *source =
                    &state->wrap_templates.data[t];
                if (source->wrapper != wrapper
                    || source->ordinal != clause->ordinal || !source->usable
                    || wrap_archive_skip_template(state, source))
                    continue;
                items[at++] = (n00bb_wrap_archive_template_t){
                    .method = core_string_dup(source->method),
                    .function_name = core_string_dup(source->function_name),
                    .forward_start = source->forward_start,
                    .forward_count = source->forward_count,
                    .optional_mask = source->optional_mask,
                    .mode_bits = source->mode_bits,
                    .layer = source->layer,
                    .record_inner = source->record_inner,
                    .exact = source->exact, .deferred = source->deferred,
                };
            }
            clause->templates = items;
            clause->template_count = templates;
        }
    }
    if (ok) ok = n00bb_wrap_archive_module_write(state->types, out,
                                                  declarations, count);
    n00bb_wrap_archive_module_free(&module);
    if (!ok) core_buffer_release(out);
    return ok;
}

static bool
wrap_restore_fields(n00bb_tu_state_t *state, parse_sym_entry_t *symbol,
                    const n00bb_wrap_archive_declaration_t *stored)
{
    parse_symtab_t *symtab = state->annotations
        ? state->annotations->symtab : nullptr;
    if (!symtab || !symbol) return false;
    parse_scope_t *members = symbol->member_scope;
    if (!members && stored->field_count) {
        parse_scope_t *parent = symbol->scope;
        if (!parent) return false;
        parse_symtab_enter_scope_all(symtab, parent);
        parse_symtab_push_scope_all(symtab, symbol->name);
        members = parse_symtab_current_scope(symtab, CORE_STRING_STATIC(""));
        parse_symtab_pop_scope_all(symtab);
        parse_symtab_leave_scope_all(symtab);
        if (!members) return false;
        members->scope_tag = CORE_STRING_STATIC("object");
        members->adt_kind = CORE_STRING_STATIC("object");
        symbol->member_scope = members;
    }
    for (size_t f = 0; f < stored->field_count; f++) {
        const n00bb_wrap_archive_field_t *field = &stored->fields[f];
        if (!field->type || parse_symtab_lookup_in(members, field->name))
            continue;
        parse_symtab_enter_scope_all(symtab, members);
        parse_sym_entry_t *entry = parse_symtab_add(symtab,
            CORE_STRING_STATIC(""), field->name, PARSE_SYM_VARIABLE, nullptr);
        parse_symtab_leave_scope_all(symtab);
        if (!entry) return false;
        entry->type = field->type;
        entry->owner_type = symbol;
        entry->is_field = true;
        entry->mutability = PARSE_SYM_MUTABLE;
        if (field->private) entry->visibility = CORE_STRING_STATIC("private");
    }
    symbol->adt_kind = CORE_STRING_STATIC("object");
    if (members) {
        members->scope_tag = CORE_STRING_STATIC("wrapper");
        members->adt_kind = CORE_STRING_STATIC("object");
    }
    th_member *shape_members = stored->field_count
        ? core_alloc_array(th_member, stored->field_count) : nullptr;
    if (stored->field_count && !shape_members) return false;
    for (size_t f = 0; f < stored->field_count; f++)
        shape_members[f] = (th_member){
            .name = stored->fields[f].name,
            .type = stored->fields[f].type,
        };
    th_type *record = th_record(state->types, shape_members,
                                stored->field_count);
    core_string_t name = {0};
    core_buffer_t shape_name = {0};
    if (record && th_named_info(th_resolve(symbol->type), &name,
                                nullptr, nullptr))
        core_buffer_printf(&shape_name, "%.*s%s", (int)name.u8_bytes,
                           name.data, n00bb_object_shape_suffix);
    th_type *shape = record && shape_name.data
        ? th_apply(state->types, core_buffer_string(&shape_name), nullptr, 0)
        : nullptr;
    bool ok = record && shape
        && th_type_define(state->types, shape, record)
        && th_type_define(state->types, symbol->type,
                          th_ind(state->types, 0, shape));
    core_buffer_release(&shape_name);
    core_free(shape_members);
    return ok;
}

bool
n00bb_wrap_restore_interface(const n00bb_cache_t *cache,
    core_translation_unit_t *unit, const uint8_t *linked, size_t linked_size)
{
    n00bb_tu_state_t *state = tu_state(unit);
    const uint8_t *data = nullptr;
    size_t size = 0;
    const th_type_reader_t *types = nullptr;
    if (!state || !state->interface_module || !cache) return true;
    if (!n00bb_cache_module_section(cache, unit->module.identifier,
            CORE_STRING_STATIC("wrap"), &data, &size, &types)) {
        data = linked;
        size = linked_size;
    }
    if (!data) return true;
    n00bb_wrap_archive_module_t *archive =
        core_alloc(n00bb_wrap_archive_module_t);
    if (!archive) return false;
    if (!n00bb_wrap_archive_module_parse(state->types, data, size, archive)) {
        core_free(archive);
        return false;
    }
    core_list_push(state->wrap_archives, archive);
    parse_scope_t *module = module_scope(state);
    parse_scope_t *scope = module && state->annotations
        ? parse_symtab_scope_in_namespace(state->annotations->symtab, module,
            CORE_STRING_STATIC("type")) : nullptr;
    if (!scope) return false;
    for (size_t d = 0; d < archive->declaration_count; d++) {
        const n00bb_wrap_archive_declaration_t *stored =
            &archive->declarations[d];
        parse_sym_entry_t *symbol = parse_symtab_lookup_in(scope, stored->name);
        if (!symbol || n00bb_wrap_declaration(symbol)) return false;
        n00bb_wrap_declaration_t *wrapper = core_arena_alloc(
            &state->semantic_values, sizeof(*wrapper));
        if (!wrapper) return false;
        *wrapper = (n00bb_wrap_declaration_t){
            .unit = unit, .symbol = symbol,
            .member_scope = symbol->member_scope,
            .clause_count = stored->clause_count,
        };
        if (!wrap_restore_fields(state, symbol, stored)) return false;
        wrapper->member_scope = symbol->member_scope;
        if (!parse_sym_set_binding(symbol, N00BB_WRAP_DECLARATION_KEY, wrapper))
            return false;
        n00bb_wrap_clause_t *clauses = stored->clause_count
            ? core_arena_alloc(&state->semantic_values,
                  stored->clause_count * sizeof(*clauses)) : nullptr;
        if (stored->clause_count && !clauses) return false;
        memset(clauses, 0, stored->clause_count * sizeof(*clauses));
        for (size_t c = 0; c < stored->clause_count; c++) {
            const n00bb_wrap_archive_clause_t *source = &stored->clauses[c];
            n00bb_wrap_clause_t *clause = &clauses[c];
            *clause = (n00bb_wrap_clause_t){
                .scope = source->scope,
                .attachment = (n00bb_wrap_attachment_t)source->attachment,
                .ordinal = source->ordinal,
                .archived_target = source->target,
                .archived_receiver = source->receiver
                    ? source->receiver : symbol->type,
                .archived_predicate = source->predicate,
                .template_count = source->template_count,
                .archived = true, .archived_body = source->has_body,
                .archived_proceeds = source->proceeds,
            };
            n00bb_wrap_template_record_t *templates = source->template_count
                ? core_arena_alloc(&state->semantic_values,
                      source->template_count * sizeof(*templates)) : nullptr;
            if (source->template_count && !templates) return false;
            for (size_t t = 0; t < source->template_count; t++) {
                const n00bb_wrap_archive_template_t *item =
                    &source->templates[t];
                templates[t] = (n00bb_wrap_template_record_t){
                    .wrapper = wrapper, .method = item->method,
                    .function_name = item->function_name,
                    .forward_start = item->forward_start,
                    .forward_count = item->forward_count,
                    .optional_mask = item->optional_mask,
                    .mode_bits = item->mode_bits,
                    .ordinal = source->ordinal,
                    .record_inner = item->record_inner, .usable = true,
                    .layer = item->layer, .exact = item->exact,
                    .deferred = item->deferred,
                };
            }
            clause->templates = templates;
        }
        wrapper->clauses = clauses;
        state->declares_wrappers = true;
        core_list_push(state->wrap_declarations, wrapper);
    }
    return true;
}

th_type *
n00bb_wrap_layer_inner(th_ctx *types, th_type *layer)
{
    (void)types;
    layer = layer ? th_resolve(layer) : nullptr;
    if (!layer || th_kind_of(layer) == TH_INDIRECTION)
        layer = layer ? th_resolve(th_ind_referent(layer)) : nullptr;
    if (!layer || th_kind_of(layer) != TH_NAMED) return nullptr;
    core_string_t name = {0};
    th_named_info(layer, &name, nullptr, nullptr);
    if (!core_string_ends_with(name, N00BB_WRAP_LAYER_NAME))
        return nullptr;
    const th_arg *arg = th_named_arg(layer, 0);
    return arg && arg->kind == TH_ARG_TYPE ? arg->type : nullptr;
}
