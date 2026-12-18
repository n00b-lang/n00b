#include "compiler_wrap.h"

#include "wrap_archive.h"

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
    parse_sym_entry_t *origin = symbol ? canonical_symbol(symbol) : nullptr;
    return origin && origin != symbol
        ? parse_sym_binding(origin, N00BB_WRAP_DECLARATION_KEY) : nullptr;
}

bool
n00bb_wrap_is_layer_type(th_ctx *types, th_type *type)
{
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
        .symbol = symbol,
        .declaration = node,
        .member_scope = symbol->member_scope,
    };
    if (!parse_sym_set_binding(symbol, N00BB_WRAP_DECLARATION_KEY, wrapper))
        return false;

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
            || !clause->target) continue;
        if (core_string_eq(first_token_text(clause->target), target))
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

bool
n00bb_wrap_archive_declaration(parse_grammar_t *grammar,
    n00bb_tu_state_t *state, const n00bb_wrap_declaration_t *wrapper,
    core_buffer_t *out)
{
    if (!wrapper || !out || !wrapper->symbol
        || !wrapper->symbol->type) return false;
    uint64_t self = th_hash(state->types,
        th_resolve(wrapper->symbol->type));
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
        archived->has_target = clause->target != nullptr;
        archived->scope = clause->scope;
        if (clause->target)
            archived->target = first_token_text(clause->target);
        wrap_clause_params_t collected = {
            .layer_type = nullptr,
            .receiver = nullptr,
            .positional = core_list_new(wrap_clause_param_t),
            .keyword = core_list_new(wrap_clause_param_t),
        };
        bool gathered = collect_clause_bindings(grammar, clause->signature,
                                                &collected);
        th_type *declared = gathered && collected.receiver
            ? collected.receiver->type : nullptr;
        core_list_free(collected.positional);
        core_list_free(collected.keyword);
        if (!declared
            || th_hash(state->types, th_resolve(declared)) != self) {
            ok = false;
            break;
        }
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
