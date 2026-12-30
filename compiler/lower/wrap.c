#include "lower_internal.h"

#include <string.h>

#include "compiler_effects.h"
#include "compiler_wrap.h"
#include "interface_summaries.h"
#include "specialize.h"
#include "ir/pass.h"

static th_type *layer_inner_type(th_type *layer);
static bool clause_body_proceeds(parse_grammar_t *grammar, parse_tree_t *body);
static bool wrap_body_has_cast(parse_tree_t *node);
static bool wrap_body_has_arithmetic(parse_tree_t *node);
static th_type *inner_op_signature(n00bb_tu_state_t *state, th_type *inner,
                                   core_string_t method);
static parse_sym_entry_t *inner_op_symbol(n00bb_tu_state_t *state,
                                          th_type *inner,
                                          core_string_t method);
static uint64_t wrap_operation_optional_mask(parse_grammar_t *grammar,
    parse_sym_entry_t *symbol);
static bool wrap_deferred_unwrap(ir_lower_context_t *base, ir_block_t *join,
    ir_instr_t *phi, n00bb_lower_context_t *lower);
static n00bb_callback_contract_t *
wrap_callback_contract(n00bb_tu_state_t *state, th_type *inner)
{
    n00bb_callback_contract_t *contract =
        n00bb_callback_contract_for_type(state, inner);
    n00bb_link_analysis_t *analysis = state ? state->link_analysis : nullptr;
    for (size_t u = 0; !contract && analysis && u < analysis->units.len; u++)
        contract = n00bb_callback_contract_for_type(
            tu_state(analysis->units.data[u]), inner);
    return contract;
}

static parse_tree_t *
wrap_operation_param_decl(parse_grammar_t *grammar, parse_sym_entry_t *symbol)
{
    if (!symbol || !symbol->decl_node) return nullptr;
    parse_tree_t *signature = child_nt(grammar, symbol->decl_node,
        CORE_STRING_STATIC("func-type-signature"));
    return child_nt(grammar, signature ? signature : symbol->decl_node,
                    CORE_STRING_STATIC("param-decl"));
}

static ir_func_t *wrap_lower_deferred_instance(ir_lowerer_t *lowerer,
    parse_grammar_t *grammar, core_translation_unit_t *unit,
    core_list_t(core_translation_unit_ptr_t) *units, ir_ctx_t *ir_context,
    const n00bb_wrap_clause_t *clause, core_string_t tag,
    ir_func_t *generic, th_type *layer, th_type *ret, th_type *error,
    th_type *op);

static uintptr_t
clause_function_key(n00bb_tu_state_t *state, th_type *layer, uint32_t ordinal,
                    core_string_t method)
{
    uint64_t layer_hash = layer
        ? th_hash(state->types, th_resolve(layer)) : 0;
    uint64_t method_hash = 0;
    for (size_t i = 0; i < method.u8_bytes; i++)
        method_hash = method_hash * 131u + method.data[i];
    return ((uintptr_t)layer_hash << 8) ^ ((uintptr_t)ordinal << 1)
        ^ ((uintptr_t)method_hash << 20) ^ 0x9e37;
}

static ir_func_t *
cached_clause_function(n00bb_tu_state_t *state, th_type *layer,
                       uint32_t ordinal, core_string_t method)
{
    if (!state->wrap_clause_functions.buckets) return nullptr;
    uintptr_t key = clause_function_key(state, layer, ordinal, method);
    return core_dict_get(&state->wrap_clause_functions, (void *)key, nullptr);
}

static bool
cache_clause_function(n00bb_tu_state_t *state, th_type *layer,
                      uint32_t ordinal, core_string_t method,
                      ir_func_t *function)
{
    if (!state->wrap_clause_functions.buckets)
        core_dict_init(&state->wrap_clause_functions, nullptr, nullptr);
    uintptr_t key = clause_function_key(state, layer, ordinal, method);
    core_dict_put(&state->wrap_clause_functions, (void *)key, function);
    return true;
}

static const n00bb_wrap_clause_t *
find_target_clause(core_translation_unit_t *unit,
                   const n00bb_wrap_declaration_t *wrapper, th_type *inner,
                   core_string_t target)
{
    if (!wrapper) return nullptr;
    for (size_t c = 0; c < wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
        if (clause->attachment != N00BB_WRAP_ATTACHMENT_FUNCTION
            || !n00bb_wrap_clause_target(clause).u8_bytes) continue;
        if (core_string_eq(n00bb_wrap_clause_target(clause), target))
            return n00bb_wrap_clause_matches_inner(unit, wrapper, clause,
                                                   inner)
                ? clause : nullptr;
    }
    return nullptr;
}

static const n00bb_wrap_clause_t *
find_init_clause(core_translation_unit_t *unit,
                 const n00bb_wrap_declaration_t *wrapper, th_type *inner)
{
    return find_target_clause(unit, wrapper, inner,
                              CORE_STRING_STATIC("__init"));
}

static ir_func_t *
wrap_lower_nested_init(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
    core_translation_unit_t *unit, core_list_t(core_translation_unit_ptr_t) *units,
    ir_ctx_t *ir_context, const n00bb_wrap_declaration_t *nested, th_type *inner)
{
    th_type *next = n00bb_wrap_layer_inner(tu_state(unit)->types, inner);
    const n00bb_wrap_clause_t *clause = next
        ? find_init_clause(unit, nested, next) : nullptr;
    if (clause)
        return n00bb_wrap_lower_init_clause(lowerer, grammar, unit, units,
            ir_context, nested, clause, inner);
    return n00bb_wrap_inner_method(tu_state(unit)->link_analysis, inner,
                                   CORE_STRING_STATIC("__init"));
}

typedef struct {
    parse_sym_entry_t *symbol;
    parse_tree_t      *binding;
    core_string_t      name;
    th_type           *type;
} wrap_clause_param_t;

core_list_decl(wrap_clause_param_t);

typedef struct {
    th_type           *layer_type;
    parse_sym_entry_t *receiver;
    core_list_t(wrap_clause_param_t) positional;
    core_list_t(wrap_clause_param_t) keyword;
} wrap_clause_params_t;

static bool
binding_is_added(parse_grammar_t *grammar, parse_tree_t *binding)
{
    (void)grammar;
    return binding && !core_tree_is_leaf(binding)
        && core_string_eq(first_token_text(binding), CORE_STRING_STATIC("+"));
}

static parse_sym_entry_t *
binding_symbol(parse_grammar_t *grammar, parse_tree_t *binding)
{
    if (!binding) return nullptr;
    parse_sym_entry_t *symbol = parse_tree_sym(binding);
    if (symbol) return symbol;
    if (core_tree_is_leaf(binding)) return nullptr;
    for (size_t i = 0; i < core_tree_num_children(binding); i++) {
        symbol = binding_symbol(grammar, core_tree_child(binding, i));
        if (symbol) return symbol;
    }
    return nullptr;
}

static parse_tree_t *
find_override_binding(parse_grammar_t *grammar,
                      const n00bb_wrap_clause_t *clause, core_string_t name)
{
    if (!clause->signature || !name.u8_bytes) return nullptr;
    core_list_t(parse_tree_ptr_t) bindings = core_list_new(parse_tree_ptr_t);
    collect_nt_nodes(grammar, clause->signature,
                     CORE_STRING_STATIC("wrapper-key-binding"), &bindings);
    parse_tree_t *found = nullptr;
    for (size_t i = 0; i < bindings.len && !found; i++) {
        parse_tree_t *binding = bindings.data[i];
        if (binding_is_added(grammar, binding)) continue;
        parse_tree_t *param = child_nt(grammar, binding,
            CORE_STRING_STATIC("wrapper-key-param"));
        if (!param || !child_nt(grammar, param, CORE_STRING_STATIC("expression")))
            continue;
        parse_sym_entry_t *symbol = binding_symbol(grammar, param);
        if (symbol && core_string_eq(symbol->name, name))
            found = param;
    }
    core_list_free(bindings);
    return found;
}

static parse_tree_t *
find_stacked_override_binding(parse_grammar_t *grammar,
                              n00bb_tu_state_t *state,
                              const n00bb_wrap_clause_t *clause,
                              th_type *inner, core_string_t method,
                              core_string_t name)
{
    parse_tree_t *found = find_override_binding(grammar, clause, name);
    if (found) return found;
    for (size_t depth = 0; inner && depth < 64; depth++) {
        const n00bb_wrap_declaration_t *wrapper =
            n00bb_wrap_layer_declaration(state->unit, inner);
        if (!wrapper) break;
        const n00bb_wrap_clause_t *inner_clause =
            n00bb_wrap_find_clause(wrapper, method);
        if (inner_clause) {
            found = find_override_binding(grammar, inner_clause, name);
            if (found) return found;
        }
        inner = n00bb_wrap_layer_inner(state->types, inner);
    }
    return nullptr;
}

static bool
binding_is_ignored(parse_grammar_t *grammar, parse_tree_t *binding)
{
    (void)grammar;
    return binding && !core_tree_is_leaf(binding)
        && core_string_eq(first_token_text(binding),
            CORE_STRING_STATIC("_"));
}

static bool
wrap_tree_has_token(parse_tree_t *node, core_string_t token)
{
    if (!node) return false;
    if (core_tree_is_leaf(node))
        return core_string_eq(parse_tree_leaf_text(node), token);
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (wrap_tree_has_token(core_tree_child(node, i), token)) return true;
    return false;
}

static bool
clause_forwards_positional(parse_grammar_t *grammar,
                           const n00bb_wrap_clause_t *clause,
                           n00bb_tu_state_t *state)
{
    (void)state;
    if (!clause->signature) return false;
    parse_tree_t *positional = child_nt(grammar, clause->signature,
        CORE_STRING_STATIC("wrapper-positional"));
    return positional
        && wrap_tree_has_token(positional, CORE_STRING_STATIC("..."));
}

static bool
collect_clause_bindings_mode(parse_grammar_t *grammar, parse_tree_t *node,
                             wrap_clause_params_t *out, bool receiverless)
{
    if (!node || core_tree_is_leaf(node)) return true;
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-pos-binding"))) {
        if (binding_is_ignored(grammar, node)) return true;
        parse_sym_entry_t *symbol = binding_symbol(grammar, node);
        if (!symbol) return true;
        if (!receiverless && !binding_is_added(grammar, node)) {
            if (!out->receiver) out->receiver = symbol;
            return true;
        }
        core_list_push(out->positional, ((wrap_clause_param_t){
            .symbol = symbol, .binding = node,
            .name = CORE_STRING_STATIC(""),
            .type = symbol->type}));
        return true;
    }
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-key-binding"))) {
        if (!binding_is_added(grammar, node)) return true;
        parse_sym_entry_t *symbol = binding_symbol(grammar, node);
        if (symbol)
            core_list_push(out->keyword, ((wrap_clause_param_t){
                .symbol = symbol, .binding = node, .name = symbol->name,
                .type = symbol->type}));
        return true;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!collect_clause_bindings_mode(grammar, core_tree_child(node, i),
                                          out, receiverless)) return false;
    return true;
}

static bool
collect_clause_bindings(parse_grammar_t *grammar, parse_tree_t *node,
                        wrap_clause_params_t *out)
{
    return collect_clause_bindings_mode(grammar, node, out, false);
}

static bool
receiverless_memory_hook(core_string_t target)
{
    return core_string_eq(target, CORE_STRING_STATIC("__allocate"))
        || core_string_eq(target, CORE_STRING_STATIC("__release"));
}

static bool
wrap_clause_body_references(parse_tree_t *node,
                            const parse_sym_entry_t *symbol)
{
    if (!node) return false;
    if (parse_tree_sym(node) == symbol) return true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (wrap_clause_body_references(core_tree_child(node, i), symbol))
            return true;
    return false;
}

static void
wrap_check_added_params_used(parse_grammar_t *grammar,
                             core_translation_unit_t *unit,
                             const n00bb_wrap_clause_t *clause,
                             const wrap_clause_params_t *collected)
{
    (void)grammar;
    for (size_t i = 0; i < collected->positional.len + collected->keyword.len;
         i++) {
        const wrap_clause_param_t *parameter = i < collected->positional.len
            ? &collected->positional.data[i]
            : &collected->keyword.data[i - collected->positional.len];
        parse_sym_entry_t *symbol = parameter->symbol;
        if (!symbol || !symbol->name.data || !symbol->decl_node
            || wrap_clause_body_references(clause->body, symbol))
            continue;
        n00bb_report(core_translation_unit_diagnostics(unit), unit,
                     N00B_DIAG_WRAP_ADDED_PARAMETER_UNUSED,
                     link_source_location(symbol->decl_node),
                     N00B_TEXT_ADDED_PARAM_NEVER_USED,
                     N00BB_ARGS(ARG_TEXT(symbol->name)));
    }
}

typedef struct {
    th_type *layer;
    th_type *inner;
    th_type *op;
    th_type *ret;
    th_type *error;
    ir_func_t *proceed;
    parse_sym_entry_t *formal;
    n00bb_callback_contract_t *callback;
    core_string_t name;
    bool record_inner;
    bool deferred;
} wrap_template_spec_t;

static ir_func_t *wrap_lower_clause(ir_lowerer_t *lowerer,
    parse_grammar_t *grammar, core_translation_unit_t *unit,
    core_list_t(core_translation_unit_ptr_t) *units, ir_ctx_t *ir_context,
    const n00bb_wrap_declaration_t *wrapper,
    const n00bb_wrap_clause_t *clause, th_type *layer, th_type *ret,
    th_type *error, core_string_t tag, wrap_template_spec_t *spec);

static th_type *
wrap_template_layer(n00bb_tu_state_t *state,
                    const n00bb_wrap_declaration_t *wrapper, th_type *inner)
{
    core_list_t(parse_sym_entry_ptr_t) fields =
        core_list_new(parse_sym_entry_ptr_t);
    bool ok = state && wrapper && wrapper->symbol && inner
        && (!wrapper->member_scope
            || record_fields_in_source_order(wrapper->member_scope, &fields));
    size_t count = fields.len + 1;
    th_member *members = ok ? core_alloc_array(th_member, count) : nullptr;
    if (ok && !members) ok = false;
    if (ok) members[0] = (th_member){.name = N00BB_WRAP_EMBED_INNER,
                                     .type = inner};
    for (size_t i = 0; ok && i < fields.len; i++) {
        th_type *type = fields.data[i]->type;
        if (!type) ok = false;
        else members[i + 1] = (th_member){.name = fields.data[i]->name,
                                          .type = type};
    }
    core_list_free(fields);
    th_type *record = ok ? th_record(state->types, members, count) : nullptr;
    core_free(members);
    th_arg identity[2] = {
        {.kind = TH_ARG_TYPE, .type = inner},
        {.kind = TH_ARG_TYPE, .type = wrapper->symbol->type},
    };
    th_type *shape = record ? th_apply(state->types,
        CORE_STRING_STATIC("__wrap_Layer.__fields"), identity, 2) : nullptr;
    th_type *layer = shape ? th_apply(state->types, N00BB_WRAP_LAYER_NAME,
                                      identity, 2) : nullptr;
    ok = shape && layer
        && th_type_define(state->types, shape, record)
        && th_type_define(state->types, layer, th_ind(state->types, 0, shape));
    if (ok) {
        if (!state->wrap_layers.buckets)
            core_dict_init(&state->wrap_layers, nullptr, nullptr);
        core_dict_put(&state->wrap_layers,
            (void *)(uintptr_t)th_hash(state->types, layer), (void *)wrapper);
    }
    return ok ? layer : nullptr;
}

static ir_func_t *
wrap_lower_template(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                    core_translation_unit_t *unit,
                    core_list_t(core_translation_unit_ptr_t) *units,
                    ir_ctx_t *ir_context,
                    const n00bb_wrap_declaration_t *wrapper,
                    const n00bb_wrap_clause_t *clause, th_type *layer,
                    core_string_t tag, size_t forward_start,
                    size_t forward_count, uint64_t optional_mask,
                    uint64_t mode_bits, bool record_inner, bool deferred)
{
    n00bb_tu_state_t *owner = wrapper && wrapper->unit
        ? tu_state(wrapper->unit) : nullptr;
    if (!owner || !owner->ir_module) return nullptr;
    if (owner->wrap_templates_ready && owner->link_analysis)
        n00bb_cache_note_wrap_refresh(owner->link_analysis->cache,
                                      ir_module_name(owner->ir_module));
    for (size_t i = 0; i < owner->wrap_templates.len; i++) {
        const n00bb_wrap_template_record_t *item =
            &owner->wrap_templates.data[i];
        if (item->wrapper == wrapper && item->ordinal == clause->ordinal
            && item->function_name.u8_bytes
            && core_string_eq(item->method, tag)
            && item->forward_start == forward_start
            && item->forward_count == forward_count
            && item->optional_mask == optional_mask
            && item->mode_bits == mode_bits
            && item->record_inner == record_inner
            && item->deferred == deferred)
            return ir_func_find(owner->ir_module, item->function_name);
    }
    th_type *inner = layer ? layer_inner_type(layer) : nullptr;
    n00bb_tu_state_t *site = tu_state(unit);
    th_type *actual_op = inner ? inner_op_signature(site, inner, tag) : nullptr;
    parse_sym_entry_t *formal = inner_op_symbol(site, inner, tag);
    n00bb_callback_contract_t *callback = inner
            && core_string_eq(tag, CORE_STRING_STATIC("__call"))
        ? wrap_callback_contract(site, inner) : nullptr;
    actual_op = actual_op ? th_resolve(actual_op) : nullptr;
    size_t actual_count = actual_op && th_kind_of(actual_op) == TH_FUNCTION
        ? th_func_nparams(actual_op) : 0;
    size_t count = actual_count ? actual_count : 1;
    th_param *params = core_alloc_array(th_param, count);
    th_type *variable = th_var(owner->types);
    if (!params || !variable) {
        core_free(params);
        return nullptr;
    }
    for (size_t i = 0; i < count; i++) {
        const th_param *source = i < actual_count
            ? th_func_param(actual_op, (uint32_t)i) : nullptr;
        params[i] = (th_param){
            .mode = source ? source->mode : TH_IN,
            .type = i ? th_var(owner->types) : variable,
        };
        if (!params[i].type) {
            core_free(params);
            return nullptr;
        }
    }
    th_type *ret = core_string_eq(tag, CORE_STRING_STATIC("__init"))
        ? th_name(owner->types, CORE_STRING_STATIC("nil")) : th_var(owner->types);
    th_type *error = core_string_eq(tag, CORE_STRING_STATIC("__init"))
        ? th_name(owner->types, CORE_STRING_STATIC("nil")) : th_var(owner->types);
    th_type *op = ret && error ? th_func_with_error(owner->types, ret, error,
        params, count, nullptr, nullptr, 0) : nullptr;
    core_free(params);
    th_type *generic_layer = op
        ? wrap_template_layer(owner, wrapper, variable) : nullptr;
    if (!generic_layer) return nullptr;
    core_buffer_t name = {0};
    core_buffer_append(&name,
        deferred ? "$wrap_deferred_" : "$wrap_template_", 15);
    core_buffer_printf(&name, "%.*s_%u_%.*s_%zx_%zx_%llx_%llx_%u",
        (int)wrapper->symbol->name.u8_bytes, wrapper->symbol->name.data,
        clause->ordinal, (int)tag.u8_bytes, tag.data, forward_start,
        forward_count, (unsigned long long)optional_mask,
        (unsigned long long)mode_bits, record_inner ? 1u : 0u);
    core_buffer_t proceed_name = {0};
    core_buffer_printf(&proceed_name, "%.*s$proceed", (int)name.byte_len,
                       name.data);
    ir_func_t *proceed = ir_func_add(owner->ir_module,
        core_buffer_string(&proceed_name), op, IR_LINK_EXTERN);
    if (proceed)
        (void)ir_annot_set(ir_module_ctx(owner->ir_module), &proceed->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.template-proceed"),
                         .kind = IR_ANNOT_BOOL, .b = true});
    wrap_template_spec_t spec = {
        .layer = generic_layer, .inner = variable, .op = op, .ret = ret,
        .error = error, .proceed = proceed, .formal = formal,
        .callback = callback, .name = core_buffer_string(&name),
        .record_inner = record_inner,
        .deferred = deferred,
    };
    ir_func_t *function = proceed
        ? wrap_lower_clause(lowerer, grammar, wrapper->unit, units, ir_context,
              wrapper, clause, generic_layer, ret, error, tag, &spec)
        : nullptr;
    if (function) {
        n00bb_wrap_template_record_t record = {
            .wrapper = wrapper, .method = tag,
            .function_name = function->name,
            .forward_start = forward_start, .forward_count = forward_count,
            .optional_mask = optional_mask, .mode_bits = mode_bits,
            .ordinal = clause->ordinal, .record_inner = record_inner,
            .usable = deferred, .deferred = deferred,
        };
        core_list_push(owner->wrap_templates, record);
    }
    core_buffer_release(&proceed_name);
    core_buffer_release(&name);
    return function;
}

static bool
wrap_instance_closed(ir_func_t *function)
{
    th_ctx *types = ir_module_types(function->owner);
    if (!th_is_closed(types, function->type)) return false;
    for (uint32_t i = 0; i < function->n_locals; i++)
        if (!th_is_closed(types, function->locals[i]->type)) return false;
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *in = function->blocks[b]->instrs[i];
            ir_value_t *dest = in->dest;
            if (dest && !th_is_closed(types, dest->type)) return false;
        }
    return true;
}

static ir_func_t *
wrap_specialize_template(ir_ctx_t *ir_context, ir_func_t *generic,
                         th_type *signature, th_type *inner,
                         size_t forward_start, size_t forward_count,
                         n00bb_specialization_t *instance)
{
    size_t capacity = forward_count + 3;
    const th_type **from = core_alloc_array(const th_type *, capacity);
    th_type **to = core_alloc_array(th_type *, capacity);
    size_t bindings = 0;
    th_type *generic_type = th_resolve(generic->type);
    const th_param *self = th_func_nparams(generic_type)
        ? th_func_param(generic_type, 0) : nullptr;
    th_type *generic_layer = self ? th_resolve(self->type) : nullptr;
    const th_arg *argument = generic_layer
        && th_kind_of(generic_layer) == TH_NAMED
            ? th_named_arg(generic_layer, 0) : nullptr;
    if (from && to && argument && argument->kind == TH_ARG_TYPE) {
        from[bindings] = argument->type;
        to[bindings++] = inner;
    }
    for (size_t i = 0; from && to && i < forward_count; i++) {
        const th_param *formal = th_func_param(generic_type,
            (uint32_t)(forward_start + i));
        const th_param *actual = th_func_param(signature,
            (uint32_t)(forward_start + i));
        th_type *variable = formal ? th_resolve(formal->type) : nullptr;
        if (!variable || th_kind_of(variable) != TH_VAR || !actual) {
            bindings = 0;
            break;
        }
        from[bindings] = variable;
        to[bindings++] = actual->type;
    }
    th_type *generic_ret = th_func_ret(generic_type);
    th_type *generic_error = th_func_error(generic_type);
    if (from && to && generic_ret
        && th_kind_of(th_resolve(generic_ret)) == TH_VAR) {
        from[bindings] = th_resolve(generic_ret);
        to[bindings++] = th_func_ret(signature);
    }
    if (from && to && generic_error
        && th_kind_of(th_resolve(generic_error)) == TH_VAR) {
        from[bindings] = th_resolve(generic_error);
        to[bindings++] = th_func_error(signature);
    }
    ir_func_t *copy = bindings && from && to
        ? n00bb_specialize_generic_bound(ir_context, generic, signature, from,
              to, bindings, instance, nullptr) : nullptr;
    core_free(from);
    core_free(to);
    return copy;
}

typedef struct {
    core_list_t(n00bb_ir_func_ptr_t) copies;
} wrap_template_group_t;

static void
wrap_template_groups_free(core_dict_t *groups)
{
    core_dict_foreach(groups, entry) {
        wrap_template_group_t *group = entry->value;
        core_list_free(group->copies);
        core_free(group);
    }
    core_dict_free(groups);
}

static bool
wrap_rebind_templates(n00bb_link_analysis_t *analysis)
{
    if (!analysis) return false;
    core_dict_t groups;
    core_dict_init(&groups, nullptr, nullptr);
    for (size_t i = 0; i < analysis->specializations.len; i++) {
        n00bb_specialization_t *item = &analysis->specializations.data[i];
        if (!item->generic || !item->instance
            || !ir_annot_get(&item->generic->annots,
                             CORE_STRING_STATIC("n00bb.wrap.target"))
            || !th_is_closed(ir_module_types(item->instance->owner),
                             item->instance->type))
            continue;
        wrap_template_group_t *group = core_dict_get(&groups, item->generic,
                                                     nullptr);
        if (!group) {
            group = core_alloc(wrap_template_group_t);
            if (!group) {
                wrap_template_groups_free(&groups);
                return false;
            }
            *group = (wrap_template_group_t){
                .copies = core_list_new(n00bb_ir_func_ptr_t)};
            core_dict_put(&groups, item->generic, group);
        }
        core_list_push(group->copies, item->instance);
    }
    core_list_t(n00bb_ir_func_ptr_t) callers =
        core_list_new(n00bb_ir_func_ptr_t);
    for (size_t u = 0; u < analysis->units.len; u++) {
        ir_module_t *module = unit_module(tu_state(analysis->units.data[u]));
        for (size_t f = 0; module && f < ir_func_count(module); f++)
            core_list_push(callers, ir_func_at(module, f));
    }
    for (size_t f = 0; f < analysis->emitted_functions.len; f++)
        core_list_push(callers, analysis->emitted_functions.data[f]);
    for (size_t f = 0; f < analysis->cached_functions.len; f++)
        core_list_push(callers, analysis->cached_functions.data[f]);
    for (size_t f = 0; f < callers.len; f++) {
        ir_func_t *caller = callers.data[f];
        for (uint32_t b = 0; caller && b < caller->n_blocks; b++) {
            ir_block_t *block = caller->blocks[b];
            for (uint32_t i = 0; block && i < block->n_instrs; i++) {
                ir_instr_t *call = block->instrs[i];
                ir_func_t *generic = call && call->op == IR_OP_CALL
                    ? ir_call_function(call) : nullptr;
                wrap_template_group_t *group = generic
                    ? core_dict_get(&groups, generic, nullptr) : nullptr;
                if (!group) continue;
                th_type *site = ir_instr_call_signature(call);
                if (!site || !th_is_closed(ir_module_types(caller->owner),
                                          site))
                    continue;
                for (size_t c = 0; c < group->copies.len; c++) {
                    ir_func_t *copy = group->copies.data[c];
                    if (!th_same_type(th_resolve(site),
                                      th_resolve(copy->type)))
                        continue;
                    ir_value_t *address = ir_func_address(copy->owner, copy);
                    if (!address) {
                        core_list_free(callers);
                        wrap_template_groups_free(&groups);
                        return false;
                    }
                    call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE,
                                                      .value = address};
                    ir_instr_use_added(call, 0);
                    if (!ir_instr_set_call_signature(call, copy->type)
                        || !n00bb_bind_call_target(caller, call, copy, true)) {
                        core_list_free(callers);
                        wrap_template_groups_free(&groups);
                        return false;
                    }
                    break;
                }
            }
        }
    }
    core_list_free(callers);
    wrap_template_groups_free(&groups);
    return true;
}

static void
wrap_close_instance_types(n00bb_tu_state_t *state, ir_func_t *function)
{
    th_ctx *types = ir_module_types(function->owner);
    const th_param *self = th_func_nparams(function->type)
        ? th_func_param(function->type, 0) : nullptr;
    th_type *layer = self ? self->type : nullptr;
    th_type *shape = n00bb_record_shape(state, layer);
    if (!shape || th_kind_of(th_resolve(shape)) != TH_RECORD) return;
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *in = function->blocks[b]->instrs[i];
            if (in->dest && !th_is_closed(types, in->dest->type)
                && in->op == IR_OP_CALL) {
                th_type *signature = ir_instr_call_signature(in);
                ir_func_t *callee = n00bb_direct_call_target(in);
                th_type *declared = callee
                    ? ir_func_callable_contract(callee) : nullptr;
                if (declared && th_is_closed(types, declared))
                    signature = declared;
                else if (callee && th_is_closed(types, callee->type))
                    signature = callee->type;
                th_type *result = signature && th_is_closed(types, signature)
                    ? ir_call_outcome_type(function->owner, signature) : nullptr;
                if (result && th_is_closed(types, result)) in->dest->type = result;
            }
            if (!in->dest || th_is_closed(types, in->dest->type)
                || (in->op != IR_OP_FIELD && in->op != IR_OP_EXTRACT)
                || in->n_operands < 2)
                continue;
            th_type *member = th_record_lookup(th_resolve(shape),
                                               in->operands[1].name);
            if (member)
                in->dest->type = in->op == IR_OP_FIELD
                    ? th_ind(types, 0, member) : member;
        }
    for (size_t pass = 0; pass < 16; pass++) {
        bool changed = false;
        for (uint32_t b = 0; b < function->n_blocks; b++)
            for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *in = function->blocks[b]->instrs[i];
                if (in->op == IR_OP_COPY && in->n_operands == 1) {
                    ir_value_t *source = ir_operand_value(&in->operands[0]);
                    th_type *destination = in->dest ? in->dest->type
                        : in->dest_local ? in->dest_local->type : nullptr;
                    if (source && destination
                        && !th_is_closed(types, destination)
                        && th_is_closed(types, source->type)) {
                        if (in->dest) in->dest->type = source->type;
                        else in->dest_local->type = source->type;
                        destination = source->type;
                        changed = true;
                    }
                    if (source && destination
                        && !th_is_closed(types, source->type)
                        && th_is_closed(types, destination)) {
                        source->type = destination;
                        changed = true;
                    }
                }
                if (in->op == IR_OP_LOAD && in->dest && in->n_operands == 1) {
                    ir_value_t *source = ir_operand_value(&in->operands[0]);
                    th_type *reference = source ? th_resolve(source->type) : nullptr;
                    if (reference && th_kind_of(reference) == TH_INDIRECTION
                        && !th_is_closed(types, in->dest->type)) {
                        in->dest->type = th_ind_referent(reference);
                        changed = true;
                    }
                }
                if (in->op == IR_OP_STORE && in->n_operands == 2) {
                    ir_value_t *place = ir_operand_value(&in->operands[0]);
                    ir_value_t *source = ir_operand_value(&in->operands[1]);
                    th_type *reference = place ? th_resolve(place->type) : nullptr;
                    if (source && reference
                        && th_kind_of(reference) == TH_INDIRECTION
                        && !th_is_closed(types, source->type)) {
                        source->type = th_ind_referent(reference);
                        changed = true;
                    }
                }
            }
        if (!changed) break;
    }
}

static ir_func_t *
wrap_original_exact_helper(n00bb_link_analysis_t *analysis,
                           core_string_t archived)
{
    core_string_t prefix = CORE_STRING_STATIC("$wrap_exact_helper_");
    if (!core_string_starts_with(archived, prefix)) return nullptr;
    size_t at = prefix.u8_bytes;
    while (at < archived.u8_bytes && archived.data[at] != '_') at++;
    if (at == archived.u8_bytes) return nullptr;
    core_string_t name = core_string_slice(archived, at + 1,
                                          archived.u8_bytes - at - 1);
    for (size_t u = 0; u < analysis->units.len; u++) {
        ir_module_t *module = unit_module(tu_state(analysis->units.data[u]));
        ir_func_t *found = module ? ir_func_find(module, name) : nullptr;
        if (found) return found;
    }
    for (size_t f = 0; f < analysis->emitted_functions.len; f++) {
        ir_func_t *found = analysis->emitted_functions.data[f];
        if (found && core_string_eq(found->name, name)) return found;
    }
    return nullptr;
}

static bool
wrap_rebind_archived_helpers(n00bb_link_analysis_t *analysis, ir_func_t *copy);

static ir_func_t *
wrap_exact_helper_instance(n00bb_link_analysis_t *analysis, ir_func_t *helper,
                           ir_module_t *requester)
{
    for (size_t i = 0; i < analysis->specializations.len; i++) {
        n00bb_specialization_t *item = &analysis->specializations.data[i];
        if (item->generic == helper
            && th_same_type(th_resolve(item->signature),
                            th_resolve(helper->type)))
            return item->instance;
    }
    n00bb_specialization_t instance = {0};
    ir_func_t *copy = n00bb_specialize_generic_bound(analysis->ir_context,
        helper, helper->type, nullptr, nullptr, 0, &instance, nullptr);
    if (!copy) return nullptr;
    core_list_push(analysis->specializations, instance);
    core_list_push(analysis->specialization_requests,
        ((n00bb_specialization_request_t){requester, copy}));
    core_list_push(analysis->emitted_functions, copy);
    if (!wrap_rebind_archived_helpers(analysis, copy)) return nullptr;
    return copy;
}

static bool
wrap_rebind_archived_helpers(n00bb_link_analysis_t *analysis, ir_func_t *copy)
{
    for (uint32_t b = 0; copy && b < copy->n_blocks; b++) {
        ir_block_t *block = copy->blocks[b];
        for (uint32_t i = 0; block && i < block->n_instrs; i++) {
            ir_instr_t *in = block->instrs[i];
            for (uint32_t o = 0; in && o < in->n_operands; o++) {
                ir_operand_t *operand = &in->operands[o];
                ir_value_t *value = ir_operand_value(operand);
                if (!value || value->kind != IR_VAL_FUNC || !value->owner)
                    continue;
                ir_func_t *original = wrap_original_exact_helper(analysis,
                    value->owner->name);
                if (!original && core_string_starts_with(value->owner->name,
                        CORE_STRING_STATIC("$wrap_exact_helper_")))
                    original = wrap_exact_helper_instance(analysis,
                        value->owner, copy->owner);
                ir_value_t *address = original
                    ? ir_func_address(original->owner, original) : nullptr;
                if (!address) continue;
                if (operand->kind == IR_OPD_NAMED_ARG)
                    operand->named.value = address;
                else operand->value = address;
                ir_instr_use_added(in, o);
            }
        }
    }
    return true;
}

static ir_func_t *
wrap_finish_archived(n00bb_tu_state_t *state, th_type *layer,
                     const n00bb_wrap_clause_t *clause, core_string_t tag,
                     ir_func_t *copy, n00bb_specialization_t *instance,
                     bool exact)
{
    n00bb_link_analysis_t *analysis = state->link_analysis;
    if (copy && !wrap_rebind_archived_helpers(analysis, copy)) copy = nullptr;
    bool deferred = copy && ir_annot_get(&copy->annots,
        CORE_STRING_STATIC("n00bb.wrap.deferred-instance"));
    if (!exact && copy) wrap_close_instance_types(state, copy);
    if (!exact && copy && !deferred && !wrap_instance_closed(copy))
        copy = nullptr;
    if (!copy) return nullptr;
    for (size_t i = 0; i < analysis->specializations.len; i++) {
        n00bb_specialization_t *existing = &analysis->specializations.data[i];
        if (existing->generic != instance->generic || !existing->instance
            || !existing->signature || !instance->signature
            || !th_same_type(th_resolve(existing->signature),
                             th_resolve(instance->signature)))
            continue;
        cache_clause_function(state, layer, clause->ordinal, tag,
                              existing->instance);
        core_list_free(instance->outcomes);
        return existing->instance;
    }
    core_list_push(analysis->specializations, *instance);
    core_list_push(analysis->specialization_requests,
        ((n00bb_specialization_request_t){unit_module(state), copy}));
    core_list_push(analysis->emitted_functions, copy);
    cache_clause_function(state, layer, clause->ordinal, tag, copy);
    return copy;
}

static void
wrap_alias_open_vars(th_ctx *types, th_type *type,
                     core_list_t(th_type_ptr_t) *out)
{
    th_type **vars = nullptr;
    size_t    count = th_free_vars(types, type, &vars);
    for (size_t i = 0; i < count; i++) {
        th_type *v = th_resolve(vars[i]);
        if (!v || th_kind_of(v) != TH_VAR || th_var_ref(v)
            || th_var_name(v).u8_bytes)
            continue;
        bool seen = false;
        for (size_t j = 0; j < out->len && !seen; j++)
            seen = th_resolve(out->data[j]) == v;
        if (!seen) core_list_push(*out, vars[i]);
    }
    core_free(vars);
}

static ir_func_t *
wrap_archived_alias(n00bb_tu_state_t *state, ir_module_t *owner,
                    ir_func_t *generic,
                    const n00bb_wrap_template_record_t *selected,
                    core_string_t tag)
{
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_alias_%llx_%.*s_%.*s",
        (unsigned long long)th_hash(state->types, th_resolve(generic->type)),
        (int)selected->method.u8_bytes, selected->method.data,
        (int)tag.u8_bytes, tag.data);
    ir_func_t *alias = ir_func_find(owner, core_buffer_string(&name));
    core_string_t failure = {0};
    if (!alias) {
        th_ctx *types = state->types;
        core_list_t(th_type_ptr_t) open = core_list_new(th_type_ptr_t);
        wrap_alias_open_vars(types, generic->type, &open);
        for (uint32_t p = 0; p < generic->n_params; p++)
            wrap_alias_open_vars(types, generic->params[p]->type, &open);
        for (uint32_t l = 0; l < generic->n_locals; l++)
            wrap_alias_open_vars(types, generic->locals[l]->type, &open);
        for (uint32_t b = 0; b < generic->n_blocks; b++)
            for (uint32_t i = 0; i < generic->blocks[b]->n_instrs; i++) {
                ir_instr_t *in = generic->blocks[b]->instrs[i];
                if (in->dest && in->dest->type)
                    wrap_alias_open_vars(types, in->dest->type, &open);
                for (uint32_t o = 0; o < in->n_operands; o++) {
                    ir_value_t *v = ir_operand_value(&in->operands[o]);
                    if (v && v->type)
                        wrap_alias_open_vars(types, v->type, &open);
                }
            }
        th_type **fresh = core_alloc_array(th_type *,
                                           open.len ? open.len : 1);
        for (size_t i = 0; i < open.len; i++)
            fresh[i] = th_var(types);
        alias = ir_func_clone_into(generic, owner, core_buffer_string(&name),
            (const th_type *const *)open.data, fresh, open.len, &failure);
        core_free(fresh);
        core_list_free(open);
    }
    core_buffer_release(&name);
    if (!alias || !ir_annot_set(ir_module_ctx(owner), &alias->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.target"),
                         .kind = IR_ANNOT_STR, .s = tag}))
        return nullptr;
    for (uint32_t b = 0; alias && b < alias->n_blocks; b++)
        for (uint32_t i = 0; i < alias->blocks[b]->n_instrs; i++) {
            ir_instr_t *in = alias->blocks[b]->instrs[i];
            if (in->op == IR_OP_CALL
                && ir_annot_get(&in->annots,
                    CORE_STRING_STATIC("n00bb.wrap.proceed-call"))
                && !ir_annot_set(ir_module_ctx(owner), &in->annots,
                    (ir_annot_t){
                        .key = CORE_STRING_STATIC("n00bb.wrap.inner-call"),
                        .kind = IR_ANNOT_BOOL, .b = true}))
                return nullptr;
        }
    return alias;
}

static bool
wrap_mark_default_callback(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
    core_translation_unit_t *unit, core_list_t(core_translation_unit_ptr_t) *units,
    ir_ctx_t *ir_context, n00bb_tu_state_t *state, ir_func_t *copy,
    th_type *inner)
{
    n00bb_callback_contract_t *contract = wrap_callback_contract(state, inner);
    bool default_callback = contract && !contract->custom_call;
    bool ok = true;
    if (contract)
        ok = ir_annot_set(ir_module_ctx(copy->owner), &copy->annots,
            (ir_annot_t){
                .key = CORE_STRING_STATIC("n00bb.wrap.callback-instance"),
                .kind = IR_ANNOT_BOOL, .b = true});
    core_list_t(n00bb_ir_instr_ptr_t) proceeds =
        core_list_new(n00bb_ir_instr_ptr_t);
    for (uint32_t b = 0; ok && b < copy->n_blocks; b++)
        for (uint32_t i = 0; i < copy->blocks[b]->n_instrs; i++) {
            ir_instr_t *in = copy->blocks[b]->instrs[i];
            if (!ir_annot_get(&in->annots,
                    CORE_STRING_STATIC("n00bb.wrap.proceed-call")))
                continue;
            core_list_push(proceeds, in);
            if (!default_callback) continue;
            ok = ir_annot_set(ir_module_ctx(copy->owner), &in->annots,
                (ir_annot_t){
                    .key = CORE_STRING_STATIC("n00bb.wrap.deferred-callback"),
                    .kind = IR_ANNOT_BOOL, .b = true});
            if (ok) core_list_push(state->rewrite_sites, in);
        }
    n00bb_lower_context_t lower = {
        .grammar = grammar, .lowerer = lowerer, .ir_context = ir_context,
        .units = units, .unit = unit,
    };
    ir_lower_context_t context = {
        .module = copy->owner, .function = copy, .reachable = true,
        .user = &lower,
    };
    for (size_t i = 0; ok && i < proceeds.len; i++) {
        ir_instr_t *proceed = proceeds.data[i];
        th_type *site = ir_instr_call_signature(proceed);
        th_type *failure = site && th_kind_of(th_resolve(site)) == TH_FUNCTION
            ? th_func_error(th_resolve(site)) : nullptr;
        if (!failure || th_is_nil(th_resolve(failure))) continue;
        context.block = proceed->block;
        ok = wrap_deferred_unwrap(&context, proceed->block, proceed, &lower);
    }
    core_list_free(proceeds);
    return ok;
}

static ir_func_t *
wrap_lower_archived(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                    core_translation_unit_t *unit,
                    core_list_t(core_translation_unit_ptr_t) *units,
                    ir_ctx_t *ir_context,
                    const n00bb_wrap_declaration_t *wrapper,
                    const n00bb_wrap_clause_t *clause, th_type *layer,
                    th_type *ret, th_type *error, core_string_t tag)
{
    (void)lowerer;
    (void)units;
    n00bb_tu_state_t *state = tu_state(unit);
    n00bb_link_analysis_t *analysis = state ? state->link_analysis : nullptr;
    th_type *inner = layer_inner_type(layer);
    if (!state || !analysis || !inner || !layer) return nullptr;
    ir_func_t *cached = cached_clause_function(state, layer, clause->ordinal,
                                               tag);
    if (cached) return cached;
    bool record_inner = n00bb_record_shape(state, inner) != nullptr;
    const n00bb_wrap_template_record_t *selected = nullptr;
    for (size_t t = 0; t < clause->template_count; t++) {
        const n00bb_wrap_template_record_t *candidate = &clause->templates[t];
        if (!core_string_eq(candidate->method, tag)) continue;
        if (!candidate->function_name.u8_bytes) continue;
        if (candidate->exact) {
            if (candidate->layer
                && th_hash(state->types, candidate->layer)
                    == th_hash(state->types, layer)) {
                selected = candidate;
                break;
            }
            continue;
        }
        if (!selected && candidate->record_inner == record_inner)
            selected = candidate;
    }
    th_type *op = inner_op_signature(state, inner, tag);
    op = op ? n00bb_wrap_close_inner_signature(state->types, op, inner) : nullptr;
    op = op ? th_resolve(op) : nullptr;
    size_t op_count = op && th_kind_of(op) == TH_FUNCTION
        ? th_func_nparams(op) : 0;
    if (!selected && op && !n00bb_wrap_clause_target(clause).u8_bytes
        && !n00bb_wrap_layer_declaration(unit, inner)) {
        parse_sym_entry_t *operation = inner_op_symbol(state, inner, tag);
        uint64_t optional = wrap_operation_optional_mask(grammar, operation);
        for (size_t t = 0; t < clause->template_count; t++) {
            const n00bb_wrap_template_record_t *candidate =
                &clause->templates[t];
            if (!candidate->function_name.u8_bytes
                || candidate->optional_mask != optional
                || (candidate->exact
                    && (!candidate->layer
                        || th_hash(state->types, candidate->layer)
                            != th_hash(state->types, layer)))
                || (!candidate->exact
                    && candidate->record_inner != record_inner))
                continue;
            th_type *previous = inner_op_signature(state, inner,
                                                   candidate->method);
            previous = previous ? n00bb_wrap_close_inner_signature(
                state->types, previous, inner) : nullptr;
            if (previous
                && th_same_type(th_resolve(previous), th_resolve(op))) {
                selected = candidate;
                break;
            }
        }
    }
    bool aliased = selected && !core_string_eq(selected->method, tag);
    ir_module_t *owner = selected
        ? interface_body_module(analysis, wrapper->unit->module.identifier)
        : nullptr;
    ir_func_t *generic = owner
        ? ir_func_find(owner, selected->function_name) : nullptr;
    if (generic && aliased)
        generic = wrap_archived_alias(state, owner, generic, selected, tag);
    if (!generic) return nullptr;
    if (selected->deferred) {
        ir_func_t *completed = wrap_lower_deferred_instance(lowerer, grammar,
            unit, units, ir_context, clause, tag, generic,
            layer, ret, error, op);
        return completed;
    }
    if (selected->exact) {
        n00bb_specialization_t instance = {0};
        ir_func_t *copy = n00bb_specialize_generic_bound(ir_context, generic,
            generic->type, nullptr, nullptr, 0, &instance, nullptr);
        return wrap_finish_archived(state, layer, clause, tag, copy, &instance,
                                    true);
    }
    if (selected->forward_count + 1 > op_count
        && !(selected->forward_count == 0 && op_count == 0))
        return nullptr;
    th_type *nil = n00bb_ir_builtin_type(unit_module(state),
        CORE_STRING_STATIC("nil"));
    th_type *generic_type = th_resolve(generic->type);
    size_t count = th_func_nparams(generic_type);
    th_param *params = core_alloc_array(th_param, count);
    bool valid = params != nullptr;
    for (size_t p = 0; valid && p < count; p++) {
        const th_param *formal = th_func_param(generic_type, (uint32_t)p);
        if (p == 0)
            params[p] = (th_param){.mode = formal->mode, .type = layer};
        else if (p >= selected->forward_start
                 && p < selected->forward_start + selected->forward_count) {
            size_t i = p - selected->forward_start;
            const th_param *actual = th_func_param(op, (uint32_t)(i + 1));
            if (!actual) valid = false;
            else params[p] = *actual;
        }
        else params[p] = *formal;
        if (valid && !params[p].type) valid = false;
    }
    th_type *signature = valid
        ? th_func_with_error(state->types, ret ? ret : nil, error ? error : nil,
              params, count, nullptr, nullptr, 0)
        : nullptr;
    core_free(params);
    n00bb_specialization_t instance = {0};
    ir_func_t *copy = signature
        ? wrap_specialize_template(ir_context, generic, signature, inner,
              selected->forward_start, selected->forward_count, &instance)
        : nullptr;
    for (size_t i = 0; copy && i < copy->n_params; i++) {
        size_t forwarded = i >= selected->forward_start
            && i < selected->forward_start + selected->forward_count
                ? i - selected->forward_start : SIZE_MAX;
        if (forwarded != SIZE_MAX
            && (selected->optional_mask >> forwarded & 1u)
            && !ir_param_set_optional(copy->params[i], true))
            return nullptr;
    }
    if (copy && !wrap_mark_default_callback(lowerer, grammar, unit, units,
            ir_context, state, copy, inner)) return nullptr;
    return wrap_finish_archived(state, layer, clause, tag, copy, &instance,
                                false);
}

static void wrap_cache_exact(n00bb_tu_state_t *state,
    const n00bb_wrap_template_record_t *pending);

static void
wrap_note_source_retry(n00bb_link_analysis_t *analysis,
                       const n00bb_wrap_declaration_t *wrapper,
                       core_translation_unit_t *unit, core_string_t method)
{
    if (!analysis || analysis->wrap_retry_module.data || !wrapper->unit)
        return;
    analysis->wrap_retry_module = wrapper->unit->module.identifier;
    analysis->wrap_retry_method = method;
    analysis->wrap_retry_unit = unit;
    analysis->wrap_retry_span = IR_SPAN_UNKNOWN;
}

static bool
value_is_local(ir_value_t *value, const ir_local_t *local)
{
    for (size_t depth = 0; value && local && depth < 8; depth++) {
        ir_instr_t *def = value->kind == IR_VAL_INSTR ? value->def : nullptr;
        if (!def) return false;
        if (def->dest_local == local) return true;
        for (uint32_t i = 0; i < def->n_operands; i++)
            if (ir_operand_local(&def->operands[i]) == local) return true;
        if (!def->n_operands) return false;
        value = ir_operand_value(&def->operands[0]);
    }
    return false;
}

static bool
writes_local(const ir_instr_t *in, const ir_local_t *local)
{
    if (!in || !local) return false;
    if (in->dest_local == local) return true;
    return in->op == IR_OP_STORE && in->n_operands
        && value_is_local(ir_operand_value(&in->operands[0]), local);
}

static bool
reads_local(const ir_instr_t *in, const ir_local_t *local)
{
    if (!in || !local) return false;
    uint32_t start = in->op == IR_OP_STORE ? 1 : 0;
    for (uint32_t i = start; i < in->n_operands; i++) {
        if (ir_operand_local(&in->operands[i]) == local) return true;
        if (value_is_local(ir_operand_value(&in->operands[i]), local))
            return true;
    }
    return false;
}

static bool
proceed_result_write(ir_func_t *function, const ir_instr_t *write,
                     const ir_local_t *local)
{
    (void)function;
    return writes_local(write, local)
        && ir_annot_get((ir_annots_t *)&write->annots,
            CORE_STRING_STATIC("n00bb.wrap.proceed-result")) != nullptr;
}

static ir_local_t *
wrapper_result_local(ir_func_t *function)
{
    for (uint32_t i = 0; i < function->n_locals; i++) {
        ir_local_t *local = function->locals[i];
        if (local && (core_string_eq(local->source_name,
                          CORE_STRING_STATIC("result"))
            || core_string_eq(local->name, CORE_STRING_STATIC("result"))))
            return local;
    }
    return nullptr;
}

static bool
optional_result_error(core_translation_unit_t *unit, const ir_instr_t *at,
                      n00bb_diag_t diagnostic, n00bb_text_t text)
{
    n00bb_report(core_translation_unit_diagnostics(unit), unit, diagnostic,
                 n00bb_span_location(at->span), text, N00BB_NO_ARGS);
    return false;
}

static bool
wrap_clause_nil_result(parse_grammar_t *grammar,
                       const n00bb_wrap_clause_t *clause)
{
    if (!clause->function_result) return true;
    parse_tree_t *return_node = child_nt(grammar, clause->function_result,
        CORE_STRING_STATIC("return-type"));
    if (!return_node) return true;
    parse_tree_t *return_types = child_nt(grammar, return_node,
        CORE_STRING_STATIC("union-tspec"));
    th_type *result = return_types ? parse_tree_type(return_types) : nullptr;
    return !result || th_is_nil(result);
}

static bool
validate_optional_result(core_translation_unit_t *unit, ir_func_t *function)
{
    bool null_proceed = false;
    const ir_instr_t *null_at = nullptr;
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            const ir_instr_t *in = function->blocks[b]->instrs[i];
            if (ir_annot_get((ir_annots_t *)&in->annots,
                    CORE_STRING_STATIC("n00bb.wrap.optional-null"))) {
                null_proceed = true;
                null_at = in;
            }
        }
    th_type *signature = th_resolve(function->type);
    th_type *success = th_kind_of(signature) == TH_FUNCTION
        ? th_func_ret(signature) : nullptr;
    if (success && th_is_nil(success)) return true;
    ir_local_t *result = wrapper_result_local(function);
    if (!result) {
        if (null_proceed && success && !th_is_nil(success) && null_at)
            return optional_result_error(unit, null_at,
                N00B_DIAG_WRAP_PROCEED_RESULT_RETURN,
                N00B_TEXT_WRAP_PROCEED_RESULT_RETURN_DETAIL);
        return true;
    }
    size_t count = function->n_blocks;
    bool *body = core_alloc_array(bool, count);
    bool *any = core_alloc_array(bool, count);
    bool *seen = core_alloc_array(bool, count);
    if (count && (!body || !any || !seen)) return false;
    bool valid = true;
    for (size_t iteration = 0; valid && iteration <= count * count + 1;
         iteration++) {
        bool changed = false;
        for (uint32_t b = 0; valid && b < count; b++) {
            bool body_state = false, any_state = false, seen_state = false;
            bool found = false;
            for (uint32_t p = 0; p < count; p++) {
                ir_instr_t *last = ir_block_terminator(function->blocks[p]);
                for (uint32_t s = 0; last && s < ir_succ_count(last); s++) {
                    if (ir_succ_at(last, s)->index != b) continue;
                    if (!found) {
                        body_state = body[p];
                        any_state = any[p];
                        seen_state = seen[p];
                        found = true;
                    } else {
                        body_state &= body[p];
                        any_state &= any[p];
                        seen_state |= seen[p];
                    }
                }
            }
            ir_block_t *block = function->blocks[b];
            for (uint32_t i = 0; valid && i < block->n_instrs; i++) {
                const ir_instr_t *in = block->instrs[i];
                bool prologue = in->span.implied && in->span.start_byte == 0;
                bool write = writes_local(in, result) && !prologue;
                bool proceed_write = proceed_result_write(function, in,
                                                          result);
                if (reads_local(in, result) && seen_state && !body_state)
                    valid = optional_result_error(unit, in,
                        N00B_DIAG_WRAP_PROCEED_RESULT_READ,
                        N00B_TEXT_WRAP_PROCEED_RESULT_READ_DETAIL);
                if (valid && in->op == IR_OP_RETURN && null_proceed
                    && !any_state)
                    valid = optional_result_error(unit, in,
                        N00B_DIAG_WRAP_PROCEED_RESULT_RETURN,
                        N00B_TEXT_WRAP_PROCEED_RESULT_RETURN_DETAIL);
                if (write) {
                    any_state = true;
                    if (!proceed_write) body_state = true;
                }
                if (ir_annot_get((ir_annots_t *)&in->annots,
                        CORE_STRING_STATIC("n00bb.wrap.proceed")))
                    seen_state = true;
            }
            if (body[b] != body_state || any[b] != any_state
                || seen[b] != seen_state) {
                body[b] = body_state;
                any[b] = any_state;
                seen[b] = seen_state;
                changed = true;
            }
        }
        if (!changed) break;
    }
    core_free(body);
    core_free(any);
    core_free(seen);
    return valid;
}


static ir_func_t *
wrap_lower_clause(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                         core_translation_unit_t *unit,
                         core_list_t(core_translation_unit_ptr_t) *units,
                         ir_ctx_t *ir_context,
                         const n00bb_wrap_declaration_t *wrapper,
                         const n00bb_wrap_clause_t *clause, th_type *layer,
                         th_type *ret, th_type *error, core_string_t tag,
                         wrap_template_spec_t *spec)
{
    n00bb_tu_state_t *state = tu_state(unit);
    ir_module_t *module = unit_module(state);
    if (clause && clause->archived) {
        ir_func_t *function = wrap_lower_archived(lowerer, grammar, unit, units,
            ir_context, wrapper, clause, layer, ret, error, tag);
        if (!function)
            wrap_note_source_retry(state->link_analysis, wrapper, unit, tag);
        return function;
    }
    if (!state || !module || !clause->body || !layer) return nullptr;

    ir_func_t *cached = spec ? nullptr : cached_clause_function(state, layer,
        clause->ordinal, tag);
    if (cached) return cached;

    core_list_t(parse_sym_entry_ptr_t) parameters =
        core_list_new(parse_sym_entry_ptr_t);
    wrap_clause_params_t collected = {
        .layer_type = layer,
        .receiver = nullptr,
        .positional = core_list_new(wrap_clause_param_t),
        .keyword = core_list_new(wrap_clause_param_t),
    };
    core_string_t clause_target = n00bb_wrap_clause_target(clause);
    bool storage_hook = receiverless_memory_hook(tag)
        || receiverless_memory_hook(clause_target);
    bool ok = collect_clause_bindings_mode(grammar, clause->signature,
                                           &collected, storage_hook);
    if (!ok || (!collected.receiver && !storage_hook)) {
        core_list_free(collected.positional);
        core_list_free(collected.keyword);
        core_list_free(parameters);
        return nullptr;
    }

    th_type *declared_receiver_type = collected.receiver
        ? collected.receiver->type : nullptr;
    if (collected.receiver) {
        collected.receiver->type = layer;
        core_list_push(parameters, collected.receiver);
    }
    for (size_t i = 0; i < collected.positional.len; i++)
        core_list_push(parameters, collected.positional.data[i].symbol);

    th_type *inner = spec ? spec->inner : layer_inner_type(layer);
    th_type *inner_op = spec ? spec->op : nullptr;
    size_t forwarded = 0;
    const n00bb_wrap_clause_t *inner_init_clause = nullptr;
    const n00bb_wrap_declaration_t *inner_wrapper = inner
        ? n00bb_wrap_layer_declaration(unit, inner) : nullptr;
    ir_func_t *inner_init_handler = nullptr;
    if (!storage_hook && !spec
        && clause_forwards_positional(grammar, clause, state) && inner) {
        if (inner_wrapper
            && !n00bb_wrap_lower_func_clauses(lowerer, grammar, unit, units,
                ir_context, inner, inner_wrapper)) {
            core_list_free(collected.positional);
            core_list_free(collected.keyword);
            core_list_free(parameters);
            if (collected.receiver)
                collected.receiver->type = declared_receiver_type;
            return nullptr;
        }
        if (core_string_eq(tag, CORE_STRING_STATIC("__init"))) {
            inner_wrapper = n00bb_wrap_layer_declaration(unit, inner);
            th_type *inner_inner = inner_wrapper
                ? n00bb_wrap_layer_inner(state->types, inner) : nullptr;
            inner_init_clause = inner_wrapper && inner_inner
                ? find_init_clause(unit, inner_wrapper, inner_inner) : nullptr;
            inner_init_handler = inner_init_clause
                ? n00bb_wrap_lower_init_clause(lowerer, grammar, unit, units,
                      ir_context, inner_wrapper, inner_init_clause, inner)
                : nullptr;
        }
        inner_op = inner_init_handler
            ? th_resolve(inner_init_handler->type)
            : spec ? spec->op
            : n00bb_wrap_close_inner_signature(state->types,
                  inner_op_signature(state, inner, tag), inner);
    }
    core_list_t(parse_sym_entry_ptr_t) inner_params =
        core_list_new(parse_sym_entry_ptr_t);
    parse_sym_entry_t *inner_rest = nullptr;
    parse_sym_entry_t *inner_op_symbol_entry = spec ? spec->formal
        : inner_op && !inner_init_handler
            ? inner_op_symbol(state, inner, tag) : nullptr;
    bool clauseless_layer = inner_wrapper && !inner_init_clause;
    size_t interface_param_total = inner_op_symbol_entry
        && !inner_op_symbol_entry->decl_node
        && core_string_eq(tag, CORE_STRING_STATIC("__init"))
        && !clauseless_layer
        ? function_interface_parameter_count(inner_op_symbol_entry) : 0;
    th_param *forwarded_formals = nullptr;
    if (interface_param_total) {
        th_type *contract = th_resolve(inner_op);
        forwarded_formals = core_alloc_array(th_param,
                                             interface_param_total);
        core_list_push(inner_params, nullptr);
        for (size_t i = 1; ok && i < interface_param_total; i++) {
            core_string_t pname = {0};
            uint8_t pflags = 0, pmode = 0;
            const th_param *formal_type = contract
                ? th_func_param(contract, (uint32_t)i) : nullptr;
            bool readable = formal_type
                && function_interface_parameter(inner_op_symbol_entry, i,
                                                &pname, &pflags, &pmode);
            if (!readable) { ok = false; break; }
            parse_sym_entry_t *formal = core_alloc(parse_sym_entry_t);
            if (!formal) { ok = false; break; }
            *formal = (parse_sym_entry_t){0};
            formal->name = pname;
            formal->type = formal_type->type;
            formal->has_mode = true;
            formal->mode = (th_mode)pmode;
            formal->is_optional = (pflags & 1u) != 0;
            formal->mutability = PARSE_SYM_IMMUTABLE;
            core_list_push(inner_params, formal);
        }
        if (!ok) {
            core_free(forwarded_formals);
            forwarded_formals = nullptr;
            inner_params.len = 0;
            ok = true;
        }
    }
    if (inner_init_handler) {
        wrap_clause_params_t inner_collected = {
            .layer_type = nullptr,
            .receiver = nullptr,
            .positional = core_list_new(wrap_clause_param_t),
            .keyword = core_list_new(wrap_clause_param_t),
        };
        bool gathered = collect_clause_bindings(grammar,
            inner_init_clause->signature, &inner_collected);
        size_t own = inner_collected.positional.len
            + inner_collected.keyword.len;
        if (!gathered || inner_init_handler->n_params != 1 + own) {
            core_list_free(inner_collected.positional);
            core_list_free(inner_collected.keyword);
            inner_init_handler = nullptr;
            inner_op = n00bb_wrap_close_inner_signature(state->types,
                inner_op_signature(state, inner, tag), inner);
            inner_op_symbol_entry = inner_op
                ? inner_op_symbol(state, inner, tag) : nullptr;
        }
        else {
            core_list_push(inner_params, nullptr);
            for (size_t i = 0; i < inner_collected.positional.len; i++)
                core_list_push(inner_params,
                               inner_collected.positional.data[i].symbol);
            for (size_t i = 0; i < inner_collected.keyword.len; i++) {
                inner_collected.keyword.data[i].symbol->is_optional = true;
                core_list_push(inner_params,
                               inner_collected.keyword.data[i].symbol);
            }
            core_list_free(inner_collected.positional);
            core_list_free(inner_collected.keyword);
        }
    }
    if (!inner_init_handler && !interface_param_total && inner_wrapper
        && !inner_op_symbol_entry && inner_op) {
        ir_func_t *operation = n00bb_wrap_inner_method(state->link_analysis,
                                                       inner, tag);
        size_t operation_count = th_func_nparams(th_resolve(inner_op));
        core_list_push(inner_params, nullptr);
        for (size_t i = 1; i < operation_count; i++) {
            const th_param *closed = th_func_param(th_resolve(inner_op),
                                                  (uint32_t)i);
            parse_sym_entry_t *formal = core_alloc(parse_sym_entry_t);
            if (!formal || !closed) { ok = false; break; }
            *formal = (parse_sym_entry_t){0};
            formal->name = operation && i < operation->n_params
                ? operation->params[i]->name : CORE_STRING_STATIC("argument");
            formal->type = closed->type;
            formal->has_mode = true;
            formal->mode = closed->mode;
            formal->is_optional = operation
                && ir_func_parameter_is_optional(operation, (uint32_t)i);
            formal->mutability = PARSE_SYM_IMMUTABLE;
            core_list_push(inner_params, formal);
        }
    }
    if (!inner_init_handler && !interface_param_total && inner_op_symbol_entry
        && inner_op_symbol_entry->decl_node) {
        parse_tree_t *param_decl = wrap_operation_param_decl(grammar,
            inner_op_symbol_entry);
        if (param_decl)
            collect_ir_parameters(grammar, param_decl, &inner_params,
                                  &inner_rest);
    }
    if (!inner_init_handler && !inner_op_symbol_entry
        && core_string_eq(tag, CORE_STRING_STATIC("__call"))) {
        n00bb_callback_contract_t *contract = spec
            ? spec->callback : n00bb_callback_contract_for_type(state, inner);
        parse_tree_t *signature_node = contract && !contract->custom_call
            ? child_nt(grammar, contract->declaration,
                CORE_STRING_STATIC("func-type-signature")) : nullptr;
        parse_tree_t *param_decl = signature_node
            ? child_nt(grammar, signature_node, CORE_STRING_STATIC("param-decl"))
            : nullptr;
        if (param_decl)
            collect_ir_parameters(grammar, param_decl, &inner_params,
                                  &inner_rest);
        if (contract && !contract->state_type) {
            size_t count = inner_params.len;
            core_list_push(inner_params, nullptr);
            for (size_t i = count; i > 0; i--)
                inner_params.data[i] = inner_params.data[i - 1];
            inner_params.data[0] = nullptr;
        }
    }
    size_t inner_positional = inner_params.len > 1 ? inner_params.len - 1 : 0;
    if (inner_positional && !forwarded_formals)
        forwarded_formals = core_alloc_array(th_param, inner_positional);
    for (size_t i = 0; ok && i < inner_positional; i++) {
        parse_sym_entry_t *formal = inner_params.data[i + 1];
        if (!formal || !formal->type) { ok = false; break; }
        parse_tree_t *override_node = formal->is_optional
            ? find_stacked_override_binding(grammar, state, clause, inner,
                                            tag, formal->name)
            : nullptr;
        if (override_node) {
            parse_sym_entry_t *overridden = core_alloc(parse_sym_entry_t);
            if (!overridden) { ok = false; break; }
            *overridden = *formal;
            overridden->decl_node = override_node;
            formal = overridden;
        }
        if (forwarded_formals) {
            th_type *closed_type = formal->type;
            th_mode closed_mode = formal->has_mode ? formal->mode : TH_IN;
            if (!interface_param_total || spec) {
                const th_param *closed = th_func_param(th_resolve(inner_op),
                                                       (uint32_t)(i + 1));
                if (!closed || !closed->type) { ok = false; break; }
                closed_type = closed->type;
                closed_mode = closed->mode;
            }
            if (!closed_type) { ok = false; break; }
            forwarded_formals[forwarded] = (th_param){
                .mode = closed_mode, .type = closed_type};
        }
        if (spec) {
            parse_sym_entry_t *generic = core_alloc(parse_sym_entry_t);
            if (!generic) { ok = false; break; }
            *generic = *formal;
            generic->type = forwarded_formals
                ? forwarded_formals[forwarded].type : nullptr;
            generic->decl_node = override_node;
            formal = generic;
        }
        core_list_push(parameters, formal);
        forwarded++;
    }
    core_list_free(inner_params);
    for (size_t i = 0; i < collected.keyword.len; i++) {
        wrap_clause_param_t *parameter = &collected.keyword.data[i];
        parameter->symbol->is_optional = true;
        core_list_push(parameters, parameter->symbol);
    }

    th_type *nil_type = n00bb_ir_builtin_type(module, CORE_STRING_STATIC("nil"));
    th_type *ret_type = ret ? ret : nil_type;
    th_type *error_type = error ? error : nil_type;
    size_t receiver_count = collected.receiver ? 1 : 0;
    size_t forward_start = receiver_count + collected.positional.len;
    size_t np = receiver_count + collected.positional.len + forwarded
        + collected.keyword.len;
    size_t stored_params = np + (inner_rest ? 1 : 0);
    th_param *params = core_alloc_array(th_param, stored_params);
    size_t at = 0;
    if (collected.receiver)
        params[at++] = (th_param){.mode = TH_IN, .type = layer};
    for (size_t i = 0; ok && i < collected.positional.len; i++) {
        wrap_clause_param_t *parameter = &collected.positional.data[i];
        if (!parameter->type) ok = false;
        else params[at++] = (th_param){
            .mode = parameter->symbol->has_mode
                ? parameter->symbol->mode : TH_IN, .type = parameter->type};
    }
    for (size_t i = 0; ok && i < forwarded; i++) {
        if (!forwarded_formals || !forwarded_formals[i].type) ok = false;
        else params[at++] = forwarded_formals[i];
    }
    for (size_t i = 0; ok && i < collected.keyword.len; i++) {
        wrap_clause_param_t *parameter = &collected.keyword.data[i];
        if (!parameter->type) ok = false;
        else params[at++] = (th_param){
            .mode = parameter->symbol->has_mode
                ? parameter->symbol->mode : TH_IN, .type = parameter->type};
    }
    const th_param *declared_rest = inner_rest && inner_op
        ? th_func_rest(th_resolve(inner_op)) : nullptr;
    parse_sym_entry_t *body_rest = nullptr;
    if (inner_rest && declared_rest) {
        body_rest = core_alloc(parse_sym_entry_t);
        if (body_rest) {
            *body_rest = *inner_rest;
            body_rest->type = declared_rest->type;
        }
    }
    if (inner_rest && declared_rest)
        params[at++] = (th_param){.mode = TH_IN,
            .type = th_array(state->types, declared_rest->type)};
    th_type *signature = ok && ret_type && error_type
        && (!inner_rest || (declared_rest && body_rest))
        ? th_func_with_error(state->types, ret_type, error_type, params,
                             stored_params, nullptr, nullptr, 0)
        : nullptr;
    if (signature && !storage_hook)
        wrap_check_added_params_used(grammar, unit, clause, &collected);
    core_free(params);
    core_free(forwarded_formals);
    bool added_parameters = collected.keyword.len != 0;
    for (size_t i = 0; i < collected.positional.len; i++)
        if (binding_is_added(grammar, collected.positional.data[i].binding))
            added_parameters = true;
    core_list_free(collected.positional);
    core_list_free(collected.keyword);
    if (!signature) {
        core_list_free(parameters);
        if (collected.receiver)
            collected.receiver->type = declared_receiver_type;
        return nullptr;
    }

    bool nested = inner && n00bb_wrap_layer_declaration(unit, inner);
    bool concrete_cast = !spec && wrap_body_has_cast(clause->body);
    bool template_eligible = !spec && !state->wrap_concrete_only && !storage_hook
        && !inner_rest && !nested && !concrete_cast && !added_parameters
        && !wrap_body_has_arithmetic(clause->body)
        && wrapper->unit && inner && th_is_closed(state->types, inner)
        && forwarded <= 21;
    if (template_eligible && core_string_eq(tag, CORE_STRING_STATIC("__init"))
        && clause_body_proceeds(grammar, clause->body)
        && !inner_op_symbol(state, inner, CORE_STRING_STATIC("__init")))
        template_eligible = false;
    bool template_supported = template_eligible;
    uint64_t optional_mask = 0, mode_bits = 0;
    bool record_inner = n00bb_record_shape(state, inner) != nullptr;
    if (template_supported) {
        for (size_t i = 0; i < forwarded; i++) {
            const th_param *formal = th_func_param(signature,
                (uint32_t)(forward_start + i));
            size_t source = forward_start + i;
            if (source < parameters.len && parameters.data[source]->is_optional)
                optional_mask |= UINT64_C(1) << i;
            if (formal)
                mode_bits |= ((uint64_t)formal->mode & 7u) << (i * 3);
        }
        if (optional_mask && !core_string_eq(tag, CORE_STRING_STATIC("__init"))
            && n00bb_wrap_clause_target(clause).u8_bytes)
            template_supported = false;
    }
    template_eligible = template_supported;
    if (template_eligible) {
        ir_func_t *generic = wrap_lower_template(lowerer, grammar, unit,
            units, ir_context, wrapper, clause, layer, tag, forward_start,
            forwarded, optional_mask, mode_bits, record_inner, false);
        n00bb_specialization_t instance = {0};
        ir_func_t *copy = generic
            ? wrap_specialize_template(ir_context, generic, signature, inner,
                  forward_start, forwarded, &instance) : nullptr;
        if (copy) {
            for (size_t i = 0; i < copy->n_params && i < parameters.len; i++) {
                core_string_t pname = parameters.data[i]->name;
                copy->params[i]->name = ir_strdup(ir_module_ctx(copy->owner),
                                                  pname);
                if (parameters.data[i]->is_optional
                    && !ir_param_set_optional(copy->params[i], true)) {
                    copy = nullptr;
                    break;
                }
            }
        }
        if (copy && !wrap_mark_default_callback(lowerer, grammar, unit, units,
                ir_context, state, copy, inner)) copy = nullptr;
        if (copy) {
            wrap_close_instance_types(state, copy);
            if (wrap_instance_closed(copy)) {
                n00bb_tu_state_t *owner = tu_state(wrapper->unit);
                for (size_t i = 0; owner && i < owner->wrap_templates.len; i++)
                    if (core_string_eq(
                            owner->wrap_templates.data[i].function_name,
                            generic->name))
                        owner->wrap_templates.data[i].usable = true;
            }
            else core_list_push(state->wrap_pending_templates,
                ((n00bb_wrap_template_record_t){
                    .layer = layer, .concrete = copy, .wrapper = wrapper,
                    .method = tag, .function_name = generic->name,
                    .forward_start = forward_start,
                    .forward_count = forwarded,
                    .optional_mask = optional_mask, .mode_bits = mode_bits,
                    .ordinal = clause->ordinal, .record_inner = record_inner,
                }));
            n00bb_link_analysis_t *analysis = state->link_analysis;
            core_list_push(analysis->specializations, instance);
            core_list_push(analysis->specialization_requests,
                ((n00bb_specialization_request_t){module, copy}));
            core_list_push(analysis->emitted_functions, copy);
            cache_clause_function(state, layer, clause->ordinal, tag, copy);
            core_list_free(parameters);
            if (collected.receiver)
                collected.receiver->type = declared_receiver_type;
            return copy;
        }
    }

    core_buffer_t name = {0};
    if (spec && spec->deferred)
        core_buffer_append_string(&name, spec->name);
    else {
        uint64_t inner_hash = inner
            ? th_hash(state->types, th_resolve(inner)) : 0;
        core_buffer_printf(&name, "$wrap_%.*s_%.*s_%u_%llx",
            (int)wrapper->symbol->name.u8_bytes, wrapper->symbol->name.data,
            (int)tag.u8_bytes, tag.data, clause->ordinal,
            (unsigned long long)inner_hash);
    }
    ir_func_t *function = ir_func_add(module, core_buffer_string(&name),
        signature, spec ? IR_LINK_EXTERN : IR_LINK_INTERNAL);
    core_buffer_release(&name);
    if (!function) {
        core_list_free(parameters);
        if (collected.receiver)
            collected.receiver->type = declared_receiver_type;
        return nullptr;
    }
    ir_annot_set(ir_module_ctx(module), &function->annots,
        (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.target"),
                     .kind = IR_ANNOT_STR,
                     .s = tag.u8_bytes ? tag
                                       : n00bb_wrap_clause_target(clause)});
    if (spec) {
        (void)ir_annot_set(ir_module_ctx(module), &function->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.template"),
                         .kind = IR_ANNOT_BOOL, .b = true});
        (void)ir_annot_set(ir_module_ctx(module), &function->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.template-record"),
                         .kind = IR_ANNOT_BOOL, .b = spec->record_inner});
        if (spec->deferred)
            (void)ir_annot_set(ir_module_ctx(module), &function->annots,
                (ir_annot_t){
                    .key = CORE_STRING_STATIC("n00bb.wrap.deferred-skeleton"),
                    .kind = IR_ANNOT_BOOL, .b = true});
        (void)ir_annot_set(ir_module_ctx(module), &function->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.proceed-target"),
                         .kind = IR_ANNOT_VALUE,
                         .v = ir_func_address(module, spec->proceed)});
    }
    for (size_t i = 1; i < parameters.len; i++)
        if (parameters.data[i]->is_optional
            && !ir_func_set_parameter_optional(function, (uint32_t)i, true)) {
            core_list_free(parameters);
            if (collected.receiver)
                collected.receiver->type = declared_receiver_type;
            return nullptr;
        }
    if (forwarded
        && !ir_annot_set(ir_module_ctx(module), &function->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.forwarded"),
                         .kind = IR_ANNOT_INT,
                         .i = ir_lit_of((ir_int_t)((forward_start << 32)
                                                   | (uint64_t)forwarded))})) {
        core_list_free(parameters);
        if (collected.receiver)
            collected.receiver->type = declared_receiver_type;
        return nullptr;
    }

    parse_sym_entry_t symbol = {
        .name = function->name,
        .kind = PARSE_SYM_FUNCTION,
        .type = function->type,
        .user_data = function,
    };
    if (storage_hook)
        ir_annot_set(ir_module_ctx(module), &function->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.layer"),
                         .kind = IR_ANNOT_TYPE, .t = layer});
    if (!lowerer) {
        core_list_free(parameters);
        if (collected.receiver)
            collected.receiver->type = declared_receiver_type;
        return function;
    }
    parse_symtab_t *symtab = state->annotations
        ? state->annotations->symtab : nullptr;
    parse_scope_t *clause_scope = symtab
        ? parse_symtab_scope_for_node(symtab, clause->node) : nullptr;
    parse_sym_entry_t *result_symbol = clause_scope
        ? parse_symtab_lookup_in(clause_scope, CORE_STRING_STATIC("result"))
        : nullptr;
    if (result_symbol)
        parse_sym_set_binding(&symbol, N00BB_RESULT_KEY, result_symbol);
    ok = lower_ir_body(lowerer, grammar, unit, &symbol, clause->body,
        function, &parameters, nullptr, body_rest, false, ir_context, units,
        nullptr, nullptr);
    if (ok && n00bb_wrap_clause_optional_proceed(grammar, clause)
        && !(spec && wrap_clause_nil_result(grammar, clause)))
        ok = validate_optional_result(unit, function);
    core_list_free(parameters);
    if (collected.receiver)
        collected.receiver->type = declared_receiver_type;
    if (!ok) {
        return nullptr;
    }
    if (!spec && !template_supported && wrapper->unit) {
        n00bb_wrap_template_record_t pending = {
            .layer = layer, .concrete = function, .wrapper = wrapper,
            .method = tag, .function_name = function->name,
            .forward_start = forward_start, .forward_count = forwarded,
            .optional_mask = optional_mask, .mode_bits = mode_bits,
            .ordinal = clause->ordinal, .record_inner = record_inner,
        };
        if (state->wrap_templates_ready) wrap_cache_exact(state, &pending);
        else core_list_push(state->wrap_pending_exact, pending);
    }
    if (!spec) cache_clause_function(state, layer, clause->ordinal, tag,
                                     function);
    return function;
}

ir_func_t *
n00bb_wrap_lower_init_clause(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                              core_translation_unit_t *unit,
                              core_list_t(core_translation_unit_ptr_t) *units,
                              ir_ctx_t *ir_context,
                              const n00bb_wrap_declaration_t *wrapper,
                              const n00bb_wrap_clause_t *clause, th_type *layer)
{
    return wrap_lower_clause(lowerer, grammar, unit, units, ir_context,
        wrapper, clause, layer, nullptr, nullptr,
        CORE_STRING_STATIC("__init"), nullptr);
}

ir_func_t *
n00bb_wrap_lower_func_clause(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                              core_translation_unit_t *unit,
                              core_list_t(core_translation_unit_ptr_t) *units,
                              ir_ctx_t *ir_context,
                              const n00bb_wrap_declaration_t *wrapper,
                              const n00bb_wrap_clause_t *clause, th_type *layer,
                              th_type *ret, th_type *error, core_string_t method)
{
    core_string_t tag = method.u8_bytes ? method
                                        : n00bb_wrap_clause_target(clause);
    if (n00bb_wrap_clause_optional_proceed(grammar, clause)
        && clause->function_result) {
        n00bb_tu_state_t *state = tu_state(unit);
        parse_tree_t *result = clause->function_result;
        parse_tree_t *return_node = child_nt(grammar, result,
            CORE_STRING_STATIC("return-type"));
        parse_tree_t *error_node = child_nt(grammar, result,
            CORE_STRING_STATIC("error-type"));
        parse_tree_t *return_types = child_nt(grammar, return_node,
            CORE_STRING_STATIC("union-tspec"));
        parse_tree_t *error_types = child_nt(grammar, error_node,
            CORE_STRING_STATIC("one-tspec"));
        if (!ret)
            ret = return_node && return_types
                ? parse_tree_type(return_types)
                : th_name(state->types, CORE_STRING_STATIC("nil"));
        if (!error)
            error = error_node && error_types
                ? parse_tree_type(error_types)
                : th_name(state->types, CORE_STRING_STATIC("nil"));
    }
    return wrap_lower_clause(lowerer, grammar, unit, units, ir_context,
        wrapper, clause, layer, ret, error, tag, nullptr);
}

static ir_func_t *
wrap_exact_helper(n00bb_tu_state_t *owner, ir_func_t *original)
{
    if (!owner->wrap_exact_helpers.buckets)
        core_dict_init(&owner->wrap_exact_helpers, nullptr, nullptr);
    ir_func_t *existing = core_dict_get(&owner->wrap_exact_helpers, original,
                                        nullptr);
    if (existing) return existing;
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_exact_helper_%llx_%.*s",
        (unsigned long long)th_hash(owner->types, original->type),
        (int)original->name.u8_bytes, original->name.data);
    core_string_t failure = {0};
    ir_func_t *copy = ir_func_clone_into(original, owner->ir_module,
        core_buffer_string(&name), nullptr, nullptr, 0, &failure);
    core_buffer_release(&name);
    if (!copy) return nullptr;
    (void)ir_annot_set(ir_module_ctx(owner->ir_module), &copy->annots,
        (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.template"),
                     .kind = IR_ANNOT_BOOL, .b = true});
    core_dict_put(&owner->wrap_exact_helpers, original, copy);
    n00bb_wrap_template_record_t record = {
        .concrete = original, .function_name = copy->name,
        .ordinal = UINT32_MAX, .usable = true, .exact = true,
    };
    core_list_push(owner->wrap_templates, record);
    return copy;
}

static void
wrap_rebind_exact(n00bb_tu_state_t *owner)
{
    core_translation_unit_t *root = owner && owner->link
        ? core_link_unit_root(owner->link, 0) : nullptr;
    ir_module_t *root_module = root ? unit_module(tu_state(root)) : nullptr;
    for (size_t i = 0; owner && i < owner->wrap_templates.len; i++) {
        n00bb_wrap_template_record_t *item = &owner->wrap_templates.data[i];
        if (!item->exact || !item->usable) continue;
        ir_func_t *function = ir_func_find(owner->ir_module,
                                           item->function_name);
        for (uint32_t b = 0; function && b < function->n_blocks; b++)
            for (uint32_t k = 0; k < function->blocks[b]->n_instrs; k++) {
                ir_instr_t *in = function->blocks[b]->instrs[k];
                for (uint32_t o = 0; o < in->n_operands; o++) {
                    ir_value_t *value = ir_operand_value(&in->operands[o]);
                    if (!value || value->kind != IR_VAL_FUNC || !value->owner)
                        continue;
                    ir_func_t *replacement = nullptr;
                    for (size_t j = 0; j < owner->wrap_templates.len; j++) {
                        const n00bb_wrap_template_record_t *target =
                            &owner->wrap_templates.data[j];
                        if (target->exact && target->usable
                            && target->concrete == value->owner) {
                            replacement = ir_func_find(owner->ir_module,
                                                       target->function_name);
                            break;
                        }
                    }
                    if (!replacement && root_module
                        && value->owner->owner == root_module)
                        replacement = wrap_exact_helper(owner, value->owner);
                    ir_value_t *address = replacement
                        ? ir_func_address(replacement->owner, replacement)
                        : nullptr;
                    if (address) {
                        in->operands[o].value = address;
                        ir_instr_use_added(in, o);
                    }
                }
            }
    }
}

static void
wrap_cache_exact(n00bb_tu_state_t *state,
                 const n00bb_wrap_template_record_t *pending)
{
    if (n00bb_cache_is_check_only()) return;
    n00bb_tu_state_t *owner = pending->wrapper
        ? tu_state(pending->wrapper->unit) : nullptr;
    if (!owner || !owner->ir_module || !pending->concrete) return;
    if (state->wrap_templates_ready && state->link_analysis)
        n00bb_cache_note_wrap_refresh(state->link_analysis->cache,
                                      ir_module_name(owner->ir_module));
    for (size_t i = 0; i < owner->wrap_templates.len; i++)
        if (owner->wrap_templates.data[i].exact
            && owner->wrap_templates.data[i].wrapper == pending->wrapper
            && owner->wrap_templates.data[i].ordinal == pending->ordinal
            && core_string_eq(owner->wrap_templates.data[i].method,
                              pending->method)
            && th_hash(state->types, owner->wrap_templates.data[i].layer)
                == th_hash(state->types, pending->layer))
            return;
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_exact_%.*s_%u_%.*s_%llx",
        (int)pending->wrapper->symbol->name.u8_bytes,
        pending->wrapper->symbol->name.data, pending->ordinal,
        (int)pending->method.u8_bytes, pending->method.data,
        (unsigned long long)th_hash(state->types, pending->layer));
    core_string_t failure = {0};
    ir_func_t *copy = ir_func_clone_into(pending->concrete, owner->ir_module,
        core_buffer_string(&name), nullptr, nullptr, 0, &failure);
    core_buffer_release(&name);
    if (!copy || !wrap_instance_closed(copy)) return;
    (void)ir_annot_set(ir_module_ctx(owner->ir_module), &copy->annots,
        (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.template"),
                     .kind = IR_ANNOT_BOOL, .b = true});
    n00bb_wrap_template_record_t record = *pending;
    record.function_name = copy->name;
    record.usable = true;
    record.exact = true;
    core_list_push(owner->wrap_templates, record);
    wrap_rebind_exact(owner);
}

static bool
wrap_deferred_eligible(parse_grammar_t *grammar, n00bb_tu_state_t *state,
    const n00bb_wrap_declaration_t *wrapper,
    const n00bb_wrap_clause_t *clause)
{
    if (!state || !wrapper || !clause || clause->archived
        || clause->attachment != N00BB_WRAP_ATTACHMENT_FUNCTION
        || !n00bb_wrap_clause_has_body(clause) || clause->predicate
        || !clause_forwards_positional(grammar, clause, state))
        return false;
    core_string_t target = n00bb_wrap_clause_target(clause);
    if (receiverless_memory_hook(target)) return false;
    wrap_clause_params_t collected = {
        .layer_type = wrapper->symbol->type,
        .positional = core_list_new(wrap_clause_param_t),
        .keyword = core_list_new(wrap_clause_param_t),
    };
    bool gathered = collect_clause_bindings_mode(grammar, clause->signature,
                                                 &collected, false);
    bool eligible = gathered && collected.receiver
        && !collected.positional.len && !collected.keyword.len;
    core_list_free(collected.positional);
    core_list_free(collected.keyword);
    return eligible;
}

static bool
wrap_lower_deferred_clause(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
    core_translation_unit_t *unit, core_list_t(core_translation_unit_ptr_t) *units,
    ir_ctx_t *ir_context, const n00bb_wrap_declaration_t *wrapper,
    const n00bb_wrap_clause_t *clause, core_string_t tag)
{
    for (size_t record = 0; record < 2; record++)
        if (!wrap_lower_template(lowerer, grammar, unit, units, ir_context,
                wrapper, clause, nullptr, tag, 1, 0, 0, 0, record != 0, true))
            return false;
    return true;
}

bool
n00bb_wrap_lower_deferred_templates(ir_lowerer_t *lowerer,
    parse_grammar_t *grammar, n00bb_link_analysis_t *analysis,
    ir_ctx_t *ir_context)
{
    if (!analysis || !analysis->may_link_further) return true;
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        n00bb_tu_state_t *state = tu_state(unit);
        for (size_t d = 0; state && d < state->wrap_declarations.len; d++) {
            const n00bb_wrap_declaration_t *wrapper =
                state->wrap_declarations.data[d];
            if (!wrapper || wrapper->unit != unit) continue;
            for (size_t c = 0; c < wrapper->clause_count; c++) {
                const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
                if (!wrap_deferred_eligible(grammar, state, wrapper, clause))
                    continue;
                core_string_t target = n00bb_wrap_clause_target(clause);
                core_string_t methods[2] = {
                    target.u8_bytes ? target : CORE_STRING_STATIC("__init"),
                    CORE_STRING_STATIC("__call"),
                };
                size_t count = target.u8_bytes ? 1 : 2;
                for (size_t m = 0; m < count; m++)
                    if (!wrap_lower_deferred_clause(lowerer, grammar, unit,
                            &analysis->units, ir_context, wrapper, clause,
                            methods[m])) return false;
            }
        }
    }
    return true;
}

bool
n00bb_wrap_lower_templates(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                           n00bb_link_analysis_t *analysis,
                           ir_ctx_t *ir_context)
{
    (void)lowerer;
    (void)grammar;
    for (size_t u = 0; analysis && u < analysis->units.len; u++)
        tu_state(analysis->units.data[u])->wrap_templates_ready = true;
    for (size_t u = 0; analysis && u < analysis->units.len; u++) {
        n00bb_tu_state_t *state = tu_state(analysis->units.data[u]);
        for (size_t p = 0; p < state->wrap_pending_templates.len; p++) {
            const n00bb_wrap_template_record_t *pending =
                &state->wrap_pending_templates.data[p];
            n00bb_tu_state_t *owner = tu_state(pending->wrapper->unit);
            ir_func_t *generic = owner
                ? ir_func_find(owner->ir_module, pending->function_name)
                : nullptr;
            th_type *inner = n00bb_wrap_layer_inner(state->types,
                                                    pending->layer);
            n00bb_specialization_t instance = {0};
            ir_func_t *copy = generic
                ? wrap_specialize_template(ir_context, generic,
                      pending->concrete->type, inner, pending->forward_start,
                      pending->forward_count, &instance) : nullptr;
            if (copy) wrap_close_instance_types(state, copy);
            if (copy && wrap_instance_closed(copy)) {
                for (size_t i = 0; owner && i < owner->wrap_templates.len; i++)
                    if (core_string_eq(
                            owner->wrap_templates.data[i].function_name,
                            pending->function_name))
                        owner->wrap_templates.data[i].usable = true;
            }
            core_list_free(instance.outcomes);
        }
        state->wrap_pending_templates.len = 0;
        for (size_t p = 0; p < state->wrap_pending_exact.len; p++)
            wrap_cache_exact(state, &state->wrap_pending_exact.data[p]);
        state->wrap_pending_exact.len = 0;
        wrap_rebind_exact(state);
    }
    return !analysis || wrap_rebind_templates(analysis);
}

bool
n00bb_wrap_validate_deferred_instances(n00bb_link_analysis_t *analysis)
{
    for (size_t i = 0; analysis && i < analysis->emitted_functions.len; i++) {
        ir_func_t *function = analysis->emitted_functions.data[i];
        if (function && ir_annot_get(&function->annots,
                CORE_STRING_STATIC("n00bb.wrap.deferred-instance"))
            && !wrap_instance_closed(function)) return false;
    }
    return true;
}

static th_type *
base_inner_type(n00bb_tu_state_t *state, th_type *inner)
{
    for (size_t depth = 0; inner && depth < 64; depth++) {
        th_type *next = n00bb_wrap_layer_inner(state->types, inner);
        if (!next) break;
        inner = next;
    }
    return inner;
}

static bool
inner_op_matches(parse_sym_entry_t *symbol, core_string_t method,
                 th_type *inner)
{
    if (symbol->kind != PARSE_SYM_FUNCTION || !symbol->type
        || !core_string_eq(symbol->name, method)) return false;
    th_type *signature = th_resolve(symbol->type);
    const th_param *self = th_kind_of(signature) == TH_FUNCTION
        && th_func_nparams(signature)
        ? th_func_param(signature, 0) : nullptr;
    return self && self->type
        && th_env_type_pattern_subsumes(self->type, inner)
        && n00bb_same_type_constructor(th_resolve(self->type),
                                       th_resolve(inner));
}

static parse_sym_entry_t *
inner_op_symbol(n00bb_tu_state_t *state, th_type *inner,
                core_string_t method)
{
    th_ctx *types = state ? state->types : nullptr;
    n00bb_link_analysis_t *analysis = state ? state->link_analysis : nullptr;
    if (!types || !analysis || !inner || !method.u8_bytes) return nullptr;
    inner = base_inner_type(state, inner);
    parse_sym_entry_t *found = nullptr;
    for (size_t u = 0; !found && u < analysis->units.len; u++) {
        core_list_t(parse_scope_ptr_t) scopes =
            module_scopes(tu_state(analysis->units.data[u]));
        for (size_t s = 0; s < scopes.len && !found; s++) {
            for (parse_sym_entry_t *symbol = scopes.data[s]->first_in_scope;
                 symbol; symbol = symbol->next_in_scope)
                if (inner_op_matches(symbol, method, inner)) {
                    found = symbol;
                    break;
                }
        }
        core_list_free(scopes);
    }
    return found;
}

static ir_func_t *
cached_inner_operation(n00bb_tu_state_t *state, th_type *inner,
                       core_string_t method)
{
    n00bb_link_analysis_t *analysis = state ? state->link_analysis : nullptr;
    for (size_t u = 0; analysis && u < analysis->units.len; u++) {
        n00bb_tu_state_t *candidate = tu_state(analysis->units.data[u]);
        if (!candidate || !candidate->wrap_clause_functions.buckets) continue;
        core_dict_foreach(&candidate->wrap_clause_functions, entry) {
            ir_func_t *function = entry->value;
            ir_annot_t *target = function
                ? ir_annot_get(&function->annots,
                    CORE_STRING_STATIC("n00bb.wrap.target")) : nullptr;
            const th_param *self = function && th_func_nparams(function->type)
                ? th_func_param(function->type, 0) : nullptr;
            if (target && target->kind == IR_ANNOT_STR
                && core_string_eq(target->s, method) && self
                && th_hash(candidate->types, th_resolve(self->type))
                    == th_hash(candidate->types, th_resolve(inner)))
                return function;
        }
    }
    return nullptr;
}

static th_type *
inner_op_signature(n00bb_tu_state_t *state, th_type *inner,
                   core_string_t method)
{
    const n00bb_wrap_declaration_t *wrapper = state
        ? n00bb_wrap_layer_declaration(state->unit, inner) : nullptr;
    if (wrapper) {
        ir_func_t *handler = cached_inner_operation(state, inner, method);
        if (handler) return th_resolve(handler->type);
    }
    parse_sym_entry_t *symbol = inner_op_symbol(state, inner, method);
    if (symbol) return th_resolve(symbol->type);
    if (core_string_eq(method, CORE_STRING_STATIC("__call"))
        && !n00bb_wrap_layer_declaration(state->unit, inner)
        && n00bb_callback_contract_for_type(state, inner))
        return n00bb_callback_method_signature(state->types, inner,
            CORE_STRING_STATIC("call"), state);
    return nullptr;
}

static bool
optional_target_present(core_translation_unit_t *unit, th_type *inner,
                        core_string_t method)
{
    n00bb_tu_state_t *state = tu_state(unit);
    if (inner_op_symbol(state, inner, method)) return true;
    const n00bb_wrap_declaration_t *wrapper =
        n00bb_wrap_layer_declaration(unit, inner);
    th_type *next = wrapper
        ? n00bb_wrap_layer_inner(state->types, inner) : nullptr;
    return wrapper && next
        && n00bb_wrap_select_clause(state->link_analysis, unit, wrapper, next,
                                    method) != nullptr;
}

ir_func_t *
n00bb_wrap_inner_method(n00bb_link_analysis_t *analysis, th_type *receiver,
                        core_string_t method)
{
    n00bb_tu_state_t *state = analysis && analysis->units.len
        ? tu_state(analysis->units.data[0]) : nullptr;
    const n00bb_wrap_declaration_t *wrapper = state
        ? n00bb_wrap_layer_declaration(state->unit, receiver) : nullptr;
    ir_func_t *cached = wrapper
        ? cached_inner_operation(state, receiver, method) : nullptr;
    if (cached) return cached;
    parse_sym_entry_t *symbol = state
        ? inner_op_symbol(state, receiver, method) : nullptr;
    return symbol ? link_ir_function_for_symbol(analysis, symbol) : nullptr;
}

static uint8_t
inner_op_self_role(n00bb_link_analysis_t *analysis, n00bb_tu_state_t *state,
                   th_type *inner, core_string_t method)
{
    ir_func_t *op = nullptr;
    for (size_t depth = 0; inner && depth < 64; depth++) {
        const n00bb_wrap_declaration_t *wrapper =
            n00bb_wrap_layer_declaration(state->unit, inner);
        if (!wrapper) {
            parse_sym_entry_t *symbol = inner_op_symbol(state, inner, method);
            op = symbol
                ? link_ir_function_for_symbol(analysis, symbol) : nullptr;
            break;
        }
        th_type *next = n00bb_wrap_layer_inner(state->types, inner);
        const n00bb_wrap_clause_t *clause = next
            ? n00bb_wrap_select_clause(analysis, state->unit, wrapper, next,
                                       method)
            : nullptr;
        if (clause) {
            op = cached_clause_function(state, inner, clause->ordinal, method);
            break;
        }
        inner = next;
    }
    op = n00bb_cached_body(op);
    if (!op || !op->n_blocks)
        return N00BB_ROLE_READS | N00BB_ROLE_WRITES | N00BB_ROLE_LENDS;
    ir_summaries_t *summaries = analysis->summaries;
    if (!summaries)
        return N00BB_ROLE_READS | N00BB_ROLE_WRITES | N00BB_ROLE_LENDS;
    ir_summary_t *summary = nullptr;
    uint8_t phase = analysis->summary_phase;
    if (!ir_summary_known(summaries, op) && analysis->cache) {
        if (!phase) analysis->summary_phase = N00BB_PHASE_MAIN;
        summary = n00bb_stored_summary(analysis, summaries, op);
        analysis->summary_phase = phase;
    }
    if (!summary) summary = ir_summary_of(summaries, op);
    if (!summary)
        return N00BB_ROLE_READS | N00BB_ROLE_WRITES | N00BB_ROLE_LENDS;
    return n00bb_parameter_role(op, summary, 0);
}

static th_type *
layer_for_hash(n00bb_tu_state_t *state, uint64_t layer_hash)
{
    if (!state || !state->wrap_layer_types.buckets) return nullptr;
    th_type *found = nullptr;
    core_dict_foreach(&state->wrap_layer_types, entry) {
        th_type *layer = entry->value;
        if (layer && th_hash(state->types, th_resolve(layer)) == layer_hash) {
            found = layer;
            break;
        }
    }
    return found;
}

static ir_value_t *
candidate_layer_receiver(ir_instr_t *in)
{
    if (!in || in->n_operands < 2) return nullptr;
    ir_value_t *receiver = ir_operand_value(&in->operands[1]);
    for (size_t depth = 0; receiver && receiver->kind == IR_VAL_INSTR
         && receiver->def && depth < 8; depth++) {
        core_string_t name = {0};
        if (th_named_info(th_resolve(receiver->type), &name, nullptr, nullptr)
            && core_string_eq(name, N00BB_WRAP_LAYER_NAME))
            break;
        ir_instr_t *def = receiver->def;
        if (def->op != IR_OP_NOMINAL_CAST && def->op != IR_OP_BITCAST
            && def->op != IR_OP_LOAD && def->op != IR_OP_FIELD)
            break;
        if (def->n_operands < 1) break;
        ir_value_t *next = ir_operand_value(&def->operands[0]);
        if (!next) break;
        receiver = next;
    }
    return receiver;
}

static bool
route_candidate(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit,
                ir_func_t *caller, ir_instr_t *in, core_string_t evidence)
{
    n00bb_tu_state_t *state = tu_state(unit);
    ir_func_t *bound = n00bb_direct_call_target(in);
    if (bound && ir_annot_get(&bound->annots,
            CORE_STRING_STATIC("n00bb.wrap.target")))
        return true;
    if (!state || !evidence.u8_bytes) return true;
    uint64_t inner_hash = 0;
    size_t at = 0;
    while (at < evidence.u8_bytes && evidence.data[at] != ' ') {
        char c = (char)evidence.data[at++];
        uint32_t digit = c >= '0' && c <= '9' ? (uint32_t)(c - '0')
            : c >= 'a' && c <= 'f' ? (uint32_t)(c - 'a' + 10) : 16;
        if (digit > 15) return true;
        inner_hash = (inner_hash << 4) | digit;
    }
    core_string_t method = at < evidence.u8_bytes
        ? (core_string_t){.data = evidence.data + at + 1,
                          .u8_bytes = evidence.u8_bytes - at - 1}
        : (core_string_t){0};
    th_type *layer = layer_for_hash(state, inner_hash);
    const n00bb_wrap_declaration_t *wrapper = layer
        ? n00bb_wrap_layer_declaration(unit, layer) : nullptr;
    th_type *inner = layer
        ? n00bb_wrap_layer_inner(state->types, layer) : nullptr;
    const n00bb_wrap_clause_t *clause = wrapper && inner
        ? n00bb_wrap_select_clause(analysis, unit, wrapper, inner, method)
        : nullptr;
    if (!clause || n00bb_wrap_clause_target(clause).u8_bytes)
        return true;
    if (clause->archived && n00bb_direct_call_target(in)) {
        for (size_t t = 0; t < clause->template_count; t++)
            if (!clause->templates[t].function_name.u8_bytes
                && core_string_eq(clause->templates[t].method, method))
                return true;
    }
    ir_func_t *handler = nullptr;
    th_type *op = n00bb_wrap_close_inner_signature(state->types,
        inner_op_signature(state, inner, method), inner);
    th_type *ret = op ? th_func_ret(op) : nullptr;
    th_type *error = op ? th_func_error(op) : nullptr;
    ir_lowerer_t *lowerer = analysis ? analysis->wrapper_lowerer : nullptr;
    if (ret && error)
        handler = n00bb_wrap_lower_func_clause(lowerer, state->grammar, unit,
            &analysis->units, analysis->ir_context, wrapper, clause, layer,
            ret, error, method);
    ir_value_t *handler_addr = handler
        ? ir_func_address(handler->owner, handler) : nullptr;
    ir_value_t *layer_receiver = candidate_layer_receiver(in);
    if (!handler_addr || !layer_receiver) {
        if (!handler && clause->archived && wrapper->unit) {
            wrap_note_source_retry(analysis, wrapper, unit, method);
            if (core_string_eq(analysis->wrap_retry_module,
                               wrapper->unit->module.identifier)) {
                analysis->wrap_retry_unit = unit;
                analysis->wrap_retry_span = in->span;
            }
        }
        return false;
    }
    in->op = IR_OP_CALL;
    in->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE,
                                     .value = handler_addr};
    ir_instr_use_added(in, 0);
    in->operands[1] = (ir_operand_t){.kind = IR_OPD_VALUE,
                                     .value = layer_receiver};
    ir_instr_use_added(in, 1);
    return ir_instr_set_call_signature(in, handler->type)
        && n00bb_bind_call_target(caller, in, handler, true);
}

bool
n00bb_wrap_route_effects(n00bb_link_analysis_t *analysis)
{
    if (!analysis || !analysis->summaries) return true;
    bool ok = true;
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        n00bb_tu_state_t *state = tu_state(unit);
        ir_module_t *module = state ? state->ir_module : nullptr;
        if (!module) continue;
        for (size_t f = 0; f < ir_func_count(module); f++) {
            ir_func_t *caller = ir_func_at(module, f);
            if (!caller) continue;
            for (uint32_t b = 0; b < caller->n_blocks; b++) {
                ir_block_t *block = caller->blocks[b];
                for (uint32_t i = 0; i < block->n_instrs; i++) {
                    ir_instr_t *in = block->instrs[i];
                    ir_annot_t *tag = in
                        ? ir_annot_get(&in->annots,
                               CORE_STRING_STATIC("n00bb.wrap.candidate"))
                        : nullptr;
                    if (!tag || tag->kind != IR_ANNOT_STR) continue;
                    if (!route_candidate(analysis, unit, caller, in, tag->s))
                        ok = false;
                }
            }
        }
    }
    return ok && n00bb_cache_refresh_snapshots(analysis->cache, analysis);
}

static bool
wrap_predicate_eval(parse_grammar_t *grammar, parse_tree_t *node,
                    n00bb_link_analysis_t *analysis, n00bb_tu_state_t *state,
                    th_type *inner, core_string_t method, bool *value);

static bool
wrap_effect_query(parse_grammar_t *grammar, parse_tree_t *node,
                  n00bb_link_analysis_t *analysis, n00bb_tu_state_t *state,
                  th_type *inner, core_string_t method, bool *value)
{
    parse_tree_t *word = child_nt(grammar, node,
        CORE_STRING_STATIC("effect-query-word"));
    parse_tree_t *name = child_nt(grammar, node,
        CORE_STRING_STATIC("effect-query-name"));
    core_string_t query = word ? first_token_text(word) : (core_string_t){0};
    core_string_t target = name ? first_token_text(name) : (core_string_t){0};
    if (!core_string_eq(target, CORE_STRING_STATIC("self"))) return false;
    uint8_t role = inner_op_self_role(analysis, state, inner, method);
    if (core_string_eq(query, CORE_STRING_STATIC("may_write"))) {
        *value = (role & N00BB_ROLE_WRITES) != 0;
        return true;
    }
    if (core_string_eq(query, CORE_STRING_STATIC("may_read"))) {
        *value = (role & N00BB_ROLE_READS) != 0;
        return true;
    }
    return false;
}

static bool
wrap_predicate_eval(parse_grammar_t *grammar, parse_tree_t *node,
                    n00bb_link_analysis_t *analysis, n00bb_tu_state_t *state,
                    th_type *inner, core_string_t method, bool *value)
{
    if (!node) return false;
    if (nt_is(grammar, node, CORE_STRING_STATIC("effect-query")))
        return wrap_effect_query(grammar, node, analysis, state, inner,
                                 method, value);
    parse_tree_t *not_op = nt_is(grammar, node,
        CORE_STRING_STATIC("unary-expr"))
        ? child_nt(grammar, node, CORE_STRING_STATIC("not-op")) : nullptr;
    if (not_op) {
        for (size_t i = 0; i < core_tree_num_children(node); i++) {
            parse_tree_t *child = core_tree_child(node, i);
            if (child == not_op || core_tree_is_leaf(child)) continue;
            bool operand = false;
            if (!wrap_predicate_eval(grammar, child, analysis, state, inner,
                                     method, &operand))
                return false;
            *value = !operand;
            return true;
        }
        return false;
    }
    bool is_and = nt_is(grammar, node, CORE_STRING_STATIC("and-expr"))
        && child_nt(grammar, node, CORE_STRING_STATIC("and-op"));
    bool is_or = !is_and
        && nt_is(grammar, node, CORE_STRING_STATIC("or-expr"))
        && child_nt(grammar, node, CORE_STRING_STATIC("or-op"));
    if (!is_and && !is_or) {
        if (core_tree_is_leaf(node)) return false;
        for (size_t i = 0; i < core_tree_num_children(node); i++)
            if (wrap_predicate_eval(grammar, core_tree_child(node, i),
                                    analysis, state, inner, method, value))
                return true;
        return false;
    }
    bool combined = is_or ? false : true;
    bool any = false;
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        bool operand = false;
        if (!wrap_predicate_eval(grammar, core_tree_child(node, i),
                                 analysis, state, inner, method, &operand))
            continue;
        any = true;
        combined = is_and ? (combined && operand) : (combined || operand);
    }
    if (!any) return false;
    *value = combined;
    return true;
}

static bool
receiver_matches_inner(n00bb_tu_state_t *state,
                       const n00bb_wrap_declaration_t *wrapper,
                       const n00bb_wrap_clause_t *clause, th_type *inner)
{
    if (!state || !state->types || !wrapper || !clause || !inner) return false;
    wrap_clause_params_t collected = {
        .layer_type = nullptr,
        .receiver = nullptr,
        .positional = core_list_new(wrap_clause_param_t),
        .keyword = core_list_new(wrap_clause_param_t),
    };
    bool gathered = clause->archived
        || collect_clause_bindings(state->grammar, clause->signature,
                                   &collected);
    core_string_t clause_target = n00bb_wrap_clause_target(clause);
    bool storage_hook = core_string_eq(clause_target,
        CORE_STRING_STATIC("__allocate"));
    if (storage_hook) {
        core_list_free(collected.positional);
        core_list_free(collected.keyword);
        return true;
    }
    th_type *declared = clause->archived ? clause->archived_receiver
        : gathered && collected.receiver ? collected.receiver->type : nullptr;
    core_list_free(collected.positional);
    core_list_free(collected.keyword);
    if (!declared) {
        core_string_t target = n00bb_wrap_clause_target(clause);
        return core_string_eq(target, CORE_STRING_STATIC("__allocate"));
    }
    th_ctx *types = state->types;
    if (th_hash(types, th_resolve(declared))
        == th_hash(types, th_resolve(wrapper->symbol->type)))
        return true;
    if (th_hash(types, th_resolve(declared))
        == th_hash(types, th_resolve(inner)))
        return true;
    th_type *resolved = th_resolve(declared);
    parse_sym_entry_t *owner = parse_tree_sym(clause->node);
    core_list_t(th_trait_requirement) *bounds = owner
        ? parse_sym_binding(owner, N00BB_TYPE_BOUNDS_KEY) : nullptr;
    for (size_t i = 0; bounds && i < bounds->len; i++) {
        th_trait_requirement *req = &bounds->data[i];
        if (req->kind == TH_CON_IMPLEMENTS
            && th_hash(types, th_resolve(req->subject))
                   == th_hash(types, th_resolve(declared))
            && !th_env_implements(types, inner, req->iface))
            return false;
    }
    if (th_kind_of(resolved) == TH_TRAIT) {
        core_string_t trait = {0};
        return th_trait_name(resolved, &trait)
            && th_env_implements(types, inner, trait);
    }
    return th_env_type_pattern_accepts(types, declared, inner);
}

bool
n00bb_wrap_clause_matches_inner(core_translation_unit_t *unit,
                                const n00bb_wrap_declaration_t *wrapper,
                                const n00bb_wrap_clause_t *clause,
                                th_type *inner)
{
    return receiver_matches_inner(tu_state(unit), wrapper, clause, inner);
}

const n00bb_wrap_clause_t *
n00bb_wrap_find_clause_for_inner(core_translation_unit_t *unit,
                                 const n00bb_wrap_declaration_t *wrapper,
                                 th_type *inner, core_string_t target)
{
    if (!wrapper || !target.u8_bytes) return nullptr;
    for (size_t c = 0; c < wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
        if (clause->attachment != N00BB_WRAP_ATTACHMENT_FUNCTION
            || !core_string_eq(n00bb_wrap_clause_target(clause), target)
            || !receiver_matches_inner(tu_state(unit), wrapper, clause, inner))
            continue;
        return clause;
    }
    return nullptr;
}

static bool
wrap_archive_predicate_eval(const n00bb_wrap_pred_t *predicate,
    n00bb_link_analysis_t *analysis, n00bb_tu_state_t *state, th_type *inner,
    core_string_t method, bool *value)
{
    if (!predicate) return false;
    if (predicate->op == N00BB_WRAP_PRED_MAY_WRITE
        || predicate->op == N00BB_WRAP_PRED_MAY_READ) {
        uint8_t role = inner_op_self_role(analysis, state, inner, method);
        *value = predicate->op == N00BB_WRAP_PRED_MAY_WRITE
            ? (role & N00BB_ROLE_WRITES) != 0
            : (role & N00BB_ROLE_READS) != 0;
        return true;
    }
    if (predicate->op == N00BB_WRAP_PRED_NOT) {
        return predicate->child_count == 1
            && wrap_archive_predicate_eval(predicate->children[0], analysis,
                state, inner, method, value)
            && (*value = !*value, true);
    }
    if (predicate->op != N00BB_WRAP_PRED_AND
        && predicate->op != N00BB_WRAP_PRED_OR) return false;
    bool combined = predicate->op == N00BB_WRAP_PRED_AND;
    for (size_t i = 0; i < predicate->child_count; i++) {
        bool operand = false;
        if (!wrap_archive_predicate_eval(predicate->children[i], analysis,
                state, inner, method, &operand)) return false;
        combined = predicate->op == N00BB_WRAP_PRED_AND
            ? combined && operand : combined || operand;
    }
    *value = combined;
    return true;
}

const n00bb_wrap_clause_t *
n00bb_wrap_select_clause(n00bb_link_analysis_t *analysis,
                         core_translation_unit_t *unit,
                         const n00bb_wrap_declaration_t *wrapper,
                         th_type *inner, core_string_t method)
{
    if (!wrapper || !method.u8_bytes) return nullptr;
    const n00bb_wrap_clause_t *named =
        n00bb_wrap_find_clause_for_inner(unit, wrapper, inner, method);
    if (named) return named;
    n00bb_tu_state_t *state = tu_state(unit);
    const n00bb_wrap_clause_t *selected = nullptr;
    const n00bb_wrap_clause_t *archived_method = nullptr;
    bool selected_has_method = false, multiple_archived = false;
    for (size_t c = 0; c < wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
        core_string_t target = n00bb_wrap_clause_target(clause);
        bool predicate = clause->archived
            ? clause->archived_predicate != nullptr : clause->predicate != nullptr;
        if (clause->attachment != N00BB_WRAP_ATTACHMENT_FUNCTION
            || target.u8_bytes || !predicate
            || !n00bb_wrap_clause_has_body(clause)
            || !receiver_matches_inner(state, wrapper, clause, inner))
            continue;
        bool satisfied = false;
        bool has_method = false;
        for (size_t t = 0; clause->archived && t < clause->template_count; t++)
            has_method |= core_string_eq(clause->templates[t].method, method);
        if (has_method) {
            if (archived_method && archived_method != clause)
                multiple_archived = true;
            archived_method = clause;
        }
        bool evaluated = clause->archived
            ? wrap_archive_predicate_eval(clause->archived_predicate, analysis,
                  state, inner, method, &satisfied)
            : wrap_predicate_eval(state->grammar, clause->predicate, analysis,
                  state, inner, method, &satisfied);
        if (evaluated && satisfied && !selected) {
            selected = clause;
            selected_has_method = has_method;
        }
    }
    if (archived_method && !multiple_archived
        && (!selected || !selected_has_method))
        return archived_method;
    return selected;
}

static th_type *
wrap_dispatch_receiver_type(ir_instr_t *in)
{
    ir_value_t *value = in && in->n_operands > 1
        ? ir_operand_value(&in->operands[1]) : nullptr;
    for (size_t depth = 0; value && depth < 8; depth++) {
        if (value->kind == IR_VAL_LOCAL && value->local)
            return value->local->type;
        if (value->kind == IR_VAL_GLOBAL && value->global)
            return value->global->type;
        if (value->kind == IR_VAL_PARAM) return value->type;
        if (value->kind != IR_VAL_INSTR || !value->def
            || !value->def->n_operands)
            break;
        ir_op_t op = value->def->op;
        if (op == IR_OP_ALLOC && value->def->operands[0].kind == IR_OPD_TYPE)
            return value->def->operands[0].type;
        if (op != IR_OP_COPY && op != IR_OP_LOAD && op != IR_OP_FIELD
            && op != IR_OP_NOMINAL_CAST && op != IR_OP_BITCAST
            && op != IR_OP_ADDRESS_OF)
            break;
        value = ir_operand_value(&value->def->operands[0]);
    }
    return value ? value->type : nullptr;
}

static uint64_t
wrap_operation_optional_mask(parse_grammar_t *grammar,
                             parse_sym_entry_t *symbol)
{
    if (!symbol) return 0;
    size_t count = function_interface_parameter_count(symbol);
    uint64_t mask = 0;
    for (size_t i = 1; i < count && i <= 64; i++) {
        core_string_t name = {0};
        uint8_t flags = 0, mode = 0;
        if (function_interface_parameter(symbol, i, &name, &flags, &mode)
            && (flags & 1u))
            mask |= UINT64_C(1) << (i - 1);
    }
    if (!symbol->decl_node) return mask;
    parse_tree_t *decl = wrap_operation_param_decl(grammar, symbol);
    core_list_t(parse_sym_entry_ptr_t) params =
        core_list_new(parse_sym_entry_ptr_t);
    parse_sym_entry_t *rest = nullptr;
    if (decl) collect_ir_parameters(grammar, decl, &params, &rest);
    for (size_t i = 1; i < params.len && i <= 64; i++)
        if (params.data[i] && params.data[i]->is_optional)
            mask |= UINT64_C(1) << (i - 1);
    core_list_free(params);
    return mask;
}

static bool
wrap_operation_optional(parse_grammar_t *grammar, parse_sym_entry_t *symbol)
{
    return wrap_operation_optional_mask(grammar, symbol) != 0;
}

static void
wrap_note_direct_method(const n00bb_wrap_declaration_t *wrapper,
                        const n00bb_wrap_clause_t *clause,
                        core_string_t method)
{
    n00bb_tu_state_t *owner = tu_state(wrapper->unit);
    for (size_t i = 0; owner && i < owner->wrap_templates.len; i++) {
        const n00bb_wrap_template_record_t *item = &owner->wrap_templates.data[i];
        if (item->wrapper == wrapper && item->ordinal == clause->ordinal
            && !item->function_name.u8_bytes
            && core_string_eq(item->method, method))
            return;
    }
    if (owner)
        core_list_push(owner->wrap_templates, ((n00bb_wrap_template_record_t){
            .wrapper = wrapper, .method = method, .ordinal = clause->ordinal,
            .usable = true,
        }));
}

static bool
wrap_lower_used_catchall(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
    core_translation_unit_t *unit,
    core_list_t(core_translation_unit_ptr_t) *units, ir_ctx_t *ir_context,
    th_type *layer, const n00bb_wrap_declaration_t *wrapper,
    const n00bb_wrap_clause_t *clause)
{
    n00bb_tu_state_t *state = tu_state(unit);
    th_type *inner = n00bb_wrap_layer_inner(state->types, layer);
    uint64_t wanted = th_hash(state->types, th_resolve(layer));
    ir_module_t *module = unit_module(state);
    bool concrete = n00bb_wrap_layer_declaration(unit, inner)
        || wrap_body_has_cast(clause->body)
        || wrap_body_has_arithmetic(clause->body);
    for (size_t f = 0; !concrete && module && f < ir_func_count(module); f++) {
        ir_func_t *function = ir_func_at(module, f);
        for (uint32_t b = 0; function && b < function->n_blocks; b++)
            for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *in = function->blocks[b]->instrs[i];
                if (in->op != IR_OP_DISPATCH || in->n_operands < 2
                    || core_string_starts_with(in->operands[0].name,
                        CORE_STRING_STATIC("__")))
                    continue;
                th_type *type = wrap_dispatch_receiver_type(in);
                type = type ? th_resolve(type) : nullptr;
                if (type && th_kind_of(type) == TH_INDIRECTION)
                    type = th_resolve(th_ind_referent(type));
                if (!type || (th_is_closed(state->types, type)
                    && th_hash(state->types, type) != wanted))
                    continue;
                parse_sym_entry_t *operation = inner_op_symbol(state, inner,
                    in->operands[0].name);
                if (wrap_operation_optional(grammar, operation)) {
                    concrete = true;
                    break;
                }
            }
    }
    state->wrap_concrete_only = concrete;
    for (size_t f = 0; module && f < ir_func_count(module); f++) {
        ir_func_t *function = ir_func_at(module, f);
        for (uint32_t b = 0; function && b < function->n_blocks; b++)
            for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *in = function->blocks[b]->instrs[i];
                if (in->op != IR_OP_DISPATCH || in->n_operands < 2)
                    continue;
                th_type *type = wrap_dispatch_receiver_type(in);
                type = type ? th_resolve(type) : nullptr;
                if (type && th_kind_of(type) == TH_INDIRECTION)
                    type = th_resolve(th_ind_referent(type));
                if (!type || (th_is_closed(state->types, type)
                    && th_hash(state->types, type) != wanted))
                    continue;
                core_string_t method = in->operands[0].name;
                if (core_string_starts_with(method, CORE_STRING_STATIC("__")))
                    continue;
                th_type *op = n00bb_wrap_close_inner_signature(state->types,
                    inner_op_signature(state, inner, method), inner);
                if (!op) continue;
                if (!concrete) {
                    wrap_note_direct_method(wrapper, clause, method);
                    continue;
                }
                th_type *ret = th_func_ret(op);
                th_type *error = th_func_error(op);
                if (!ret || !error
                    || !wrap_lower_clause(lowerer, grammar, unit, units,
                        ir_context, wrapper, clause, layer, ret, error,
                        method, nullptr)) {
                    state->wrap_concrete_only = false;
                    return false;
                }
            }
    }
    state->wrap_concrete_only = false;
    return true;
}

bool
n00bb_wrap_lower_func_clauses(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                               core_translation_unit_t *unit,
                               core_list_t(core_translation_unit_ptr_t) *units,
                               ir_ctx_t *ir_context, th_type *layer,
                               const n00bb_wrap_declaration_t *wrapper)
{
    n00bb_tu_state_t *state = tu_state(unit);
    th_ctx *types = state ? state->types : nullptr;
    if (!types || !wrapper) return false;
    th_type *nil = n00bb_ir_builtin_type(unit_module(state),
        CORE_STRING_STATIC("nil"));
    if (!nil) return false;
    th_type *inner = n00bb_wrap_layer_inner(types, layer);
    for (size_t c = 0; c < wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
        if (clause->attachment != N00BB_WRAP_ATTACHMENT_FUNCTION
            || !n00bb_wrap_clause_has_body(clause)
            || !receiver_matches_inner(state, wrapper, clause, inner))
            continue;
        if (!n00bb_wrap_clause_target(clause).u8_bytes) {
            if (!wrap_lower_used_catchall(lowerer, grammar, unit, units,
                    ir_context, layer, wrapper, clause))
                return false;
            continue;
        }
        core_string_t target = n00bb_wrap_clause_target(clause);
        if (core_string_eq(target, CORE_STRING_STATIC("__init"))) {
            if (!n00bb_wrap_lower_init_clause(lowerer, grammar, unit, units,
                    ir_context, wrapper, clause, layer))
                return false;
            continue;
        }
        if (receiverless_memory_hook(target)) {
            th_type *ret = core_string_eq(target,
                CORE_STRING_STATIC("__allocate"))
                ? th_ind(types, 0, th_name(types, CORE_STRING_STATIC("byte")))
                : nil;
            if (!ret || !wrap_lower_clause(lowerer, grammar, unit,
                    units, ir_context, wrapper, clause, layer, ret, nil,
                    target, nullptr))
                return false;
            continue;
        }
        th_type *op = n00bb_wrap_close_inner_signature(types,
            inner_op_signature(state, inner, target), inner);
        const n00bb_wrap_declaration_t *inner_wrapper =
            n00bb_wrap_layer_declaration(unit, inner);
        if (!op && inner_wrapper) {
            if (!n00bb_wrap_lower_func_clauses(lowerer, grammar, unit, units,
                    ir_context, inner, inner_wrapper)) return false;
            op = n00bb_wrap_close_inner_signature(types,
                inner_op_signature(state, inner, target), inner);
        }
        if (!op && n00bb_wrap_clause_optional_proceed(grammar, clause)
            && th_is_closed(types, inner)) {
            if (!n00bb_wrap_lower_func_clause(lowerer, grammar, unit, units,
                    ir_context, wrapper, clause, layer, nullptr, nullptr,
                    target))
                return false;
            continue;
        }
        if (!op) continue;
        th_type *ret = th_func_ret(op);
        th_type *error = th_func_error(op);
        if (!ret || !error
            || !wrap_lower_clause(lowerer, grammar, unit, units,
                    ir_context, wrapper, clause, layer, ret, error, target,
                    nullptr))
            return false;
    }
    return true;
}

static const n00bb_wrap_clause_t *
find_allocate_clause(core_translation_unit_t *unit,
                     const n00bb_wrap_declaration_t *wrapper, th_type *inner)
{
    return find_target_clause(unit, wrapper, inner,
                              CORE_STRING_STATIC("__allocate"));
}

static bool
emit_storage_request(ir_lower_context_t *context, th_type *layer,
                     th_type *shape, ir_span_t span, ir_value_t **size_value,
                     ir_value_t **kind_value, ir_value_t **count_value)
{
    ir_lower_result_t type = n00bb_emit_type_literal(context, layer, span);
    ir_instr_t *size = type.status == IR_LOWER_VALUE
        ? ir_lower_emit_instruction(context, IR_OP_SIZEOF, span) : nullptr;
    ir_instr_t *count = size
        ? ir_lower_emit_instruction(context, IR_OP_CONST, span) : nullptr;
    th_type *uint_type = th_name(ir_module_types(context->module),
                                 CORE_STRING_STATIC("uint"));
    bool ok = size && count && uint_type
        && ir_lower_set_temp_dest(context, size,
               CORE_STRING_STATIC("__wrap_size_"), uint_type)
        && ir_instr_operand_type(size, shape)
        && ir_lower_set_temp_dest(context, count,
               CORE_STRING_STATIC("__wrap_count_"), uint_type)
        && ir_instr_operand_int_lit(count, ir_lit_of(1));
    if (ok) {
        *size_value = size->dest;
        *kind_value = type.value;
        *count_value = count->dest;
    }
    return ok;
}

static bool
emit_storage_call(ir_lower_context_t *context, ir_func_t *allocator,
                  th_type *layer, th_type *reference, th_type *shape,
                  ir_span_t span, ir_value_t **storage)
{
    ir_value_t *size = nullptr, *type = nullptr, *count = nullptr;
    bool requested = emit_storage_request(context, layer, shape, span,
                                          &size, &type, &count);
    ir_value_t *callee = allocator
        ? ir_func_address(allocator->owner, allocator) : nullptr;
    ir_instr_t *call = requested && callee
        ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    bool ok = requested && call
        && ir_lower_set_temp_dest(context, call,
               CORE_STRING_STATIC("__wrap_storage_"), reference)
        && ir_instr_operand_value(call, callee)
        && ir_instr_operand_value(call, size)
        && ir_instr_operand_value(call, type)
        && ir_instr_operand_value(call, count)
        && ir_instr_set_call_signature(call, allocator->type)
        && n00bb_bind_call_target(context->function, call, allocator, true);
    if (ok && storage) *storage = call->dest;
    return ok;
}

static bool
wrap_body_has_cast(parse_tree_t *node)
{
    if (!node) return false;
    if (core_tree_is_leaf(node)) {
        core_string_t text = parse_tree_leaf_text(node);
        return core_string_eq(text, CORE_STRING_STATIC("cast"))
            || core_string_eq(text, CORE_STRING_STATIC("unsafe_cast"));
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (wrap_body_has_cast(core_tree_child(node, i))) return true;
    return false;
}

static bool
wrap_body_has_arithmetic(parse_tree_t *node)
{
    if (!node) return false;
    if (core_tree_is_leaf(node)) {
        core_string_t text = parse_tree_leaf_text(node);
        static const core_string_t operators[] = {
            CORE_STRING_STATIC("+"), CORE_STRING_STATIC("-"),
            CORE_STRING_STATIC("*"), CORE_STRING_STATIC("/"),
            CORE_STRING_STATIC("+="), CORE_STRING_STATIC("-="),
            CORE_STRING_STATIC("*="), CORE_STRING_STATIC("/="),
            CORE_STRING_STATIC("="),
        };
        for (size_t i = 0; i < sizeof(operators) / sizeof(*operators); i++)
            if (core_string_eq(text, operators[i])) return true;
        return false;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (wrap_body_has_arithmetic(core_tree_child(node, i))) return true;
    return false;
}

static bool
clause_body_proceeds(parse_grammar_t *grammar, parse_tree_t *node)
{
    if (!node) return false;
    if (nt_is(grammar, node, CORE_STRING_STATIC("proceed-expr")))
        return true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (clause_body_proceeds(grammar, core_tree_child(node, i)))
            return true;
    return false;
}

static bool
wrap_inner_needs_construction(core_translation_unit_t *unit, th_type *inner)
{
    n00bb_tu_state_t *state = tu_state(unit);
    inner = inner ? th_resolve(inner) : nullptr;
    if (!state || !inner) return false;
    const n00bb_wrap_declaration_t *nested =
        n00bb_wrap_layer_declaration(unit, inner);
    if (nested) {
        th_type *next = n00bb_wrap_layer_inner(state->types, inner);
        const n00bb_wrap_clause_t *nested_init = next
            ? find_init_clause(unit, nested, next) : nullptr;
        if (nested_init
            && child_nt(state->grammar, nested_init->body,
                        CORE_STRING_STATIC("body-stmts")))
            return true;
        return next && wrap_inner_needs_construction(unit, next);
    }
    return n00bb_type_has_constructor(unit, inner);
}

static ir_lower_result_t
wrap_delegate_construction(ir_lower_context_t *context, parse_visit_t *visit,
                           ir_value_t *object, ir_span_t span,
                           size_t positional_skip,
                           const n00bb_deferred_callback_t *deferred)
{
    parse_grammar_t *grammar = visit->grammar;
    parse_tree_t *args = child_nt(grammar, visit->node,
                                  CORE_STRING_STATIC("call-args"));
    core_list_t(n00bb_tree_ptr_t) positional = core_list_new(n00bb_tree_ptr_t);
    collect_positional_nodes(visit->grammar,
        child_nt(grammar, args, CORE_STRING_STATIC("positional-args")),
        &positional);
    ir_value_t *inner_obj = n00bb_wrap_inner_view(context, object, span);
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    core_translation_unit_t *unit = lower ? lower->unit : nullptr;
    th_type *inner = object ? layer_inner_type(object->type) : nullptr;
    if (unit && inner
        && n00bb_callback_construction_type(unit, inner)
        && !n00bb_wrap_layer_declaration(unit, inner)
        && !n00bb_type_has_constructor(unit, inner)) {
        core_list_free(positional);
        return (ir_lower_result_t){IR_LOWER_VALUE, object};
    }
    ir_value_t **operands = core_alloc_array(ir_value_t *,
                                             positional.len + 1);
    bool ok = inner_obj && operands;
    if (ok) operands[0] = inner_obj;
    size_t forwarded = positional_skip < positional.len
        ? positional.len - positional_skip : 0;
    for (size_t i = 0; ok && i < forwarded; i++) {
        operands[i + 1] = deferred && i < deferred->argument_count
            ? deferred->arguments[i]
            : ir_lower_node_value(context,
                positional.data[positional_skip + i]);
        ok = operands[i + 1] != nullptr;
    }
    th_type *nil = n00bb_ir_builtin_type(context->module,
        CORE_STRING_STATIC("nil"));
    const n00bb_wrap_declaration_t *nested = unit && inner
        ? n00bb_wrap_layer_declaration(unit, inner) : nullptr;
    ir_func_t *nested_target = nested
        ? wrap_lower_nested_init(lower->lowerer, grammar, unit, lower->units,
            lower->ir_context, nested, inner) : nullptr;
    ir_value_t *init = nullptr;
    if (ok && nested_target) {
        ir_value_t *callee = ir_func_address(nested_target->owner,
                                             nested_target);
        ir_instr_t *call = callee
            ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
        ok = call && ir_lower_set_temp_dest(context, call,
            CORE_STRING_STATIC("__n00bb_"), nil)
            && ir_instr_operand_value(call, callee);
        for (size_t i = 0; ok && i <= forwarded; i++)
            ok = ir_instr_operand_value(call, operands[i]);
        ok = ok && ir_instr_set_call_signature(call, nested_target->type)
            && n00bb_bind_call_target(context->function, call, nested_target,
                                      true);
        init = ok ? call->dest : nullptr;
    }
    else if (ok && nil)
        init = n00bb_dispatch(context, CORE_STRING_STATIC("__init"), operands,
                              forwarded + 1, nil, span);
    if (ok && deferred) {
        core_list_t(n00bb_tree_ptr_t) keywords = core_list_new(n00bb_tree_ptr_t);
        collect_keyword_nodes(grammar,
            child_nt(grammar, args, CORE_STRING_STATIC("keyword-args")),
            &keywords);
        for (size_t i = 0; ok && i < keywords.len; i++) {
            size_t argument = positional.len - positional_skip + i;
            ir_value_t *value = argument < deferred->argument_count
                ? deferred->arguments[argument] : nullptr;
            ok = value && ir_instr_operand_named(init->def,
                call_keyword_name(keywords.data[i]), value);
        }
        core_list_free(keywords);
    }
    else if (ok) ok = n00bb_dispatch_keywords(context, grammar, visit->node,
                                               args, init->def);
    core_list_free(positional);
    core_free(operands);
    if (!ok)
        return lower_internal(context, span,
            "could not delegate construction to the inner type");
    return (ir_lower_result_t){IR_LOWER_VALUE, object};
}

typedef struct {
    core_string_t name;
    core_string_t owner;
} wrap_added_name_t;
core_list_decl(wrap_added_name_t);

static void
collect_added_constructor_names(parse_grammar_t *grammar,
    const n00bb_wrap_declaration_t *wrapper,
    const n00bb_wrap_clause_t *clause,
    core_list_t(wrap_added_name_t) *out)
{
    if (!clause || !clause->signature) return;
    core_list_t(parse_tree_ptr_t) bindings = core_list_new(parse_tree_ptr_t);
    collect_nt_nodes(grammar, clause->signature,
                     CORE_STRING_STATIC("wrapper-pos-binding"), &bindings);
    collect_nt_nodes(grammar, clause->signature,
                     CORE_STRING_STATIC("wrapper-key-binding"), &bindings);
    for (size_t i = 0; i < bindings.len; i++) {
        parse_tree_t *binding = bindings.data[i];
        if (binding_is_ignored(grammar, binding)
            || !binding_is_added(grammar, binding)) continue;
        parse_sym_entry_t *symbol = binding_symbol(grammar, binding);
        if (symbol && symbol->name.data)
            core_list_push(*out, ((wrap_added_name_t){
                .name = symbol->name, .owner = wrapper->symbol->name}));
    }
    core_list_free(bindings);
}

static void
collect_base_constructor_names(n00bb_tu_state_t *state, th_type *base,
                               core_list_t(wrap_added_name_t) *out)
{
    parse_sym_entry_t *init = inner_op_symbol(state, base,
        CORE_STRING_STATIC("__init"));
    if (!init) return;
    core_string_t owner = CORE_STRING_STATIC("__init");
    if (!init->decl_node) {
        size_t count = function_interface_parameter_count(init);
        for (size_t i = 1; i < count; i++) {
            core_string_t name = {0};
            if (function_interface_parameter(init, i, &name, nullptr, nullptr)
                && name.data)
                core_list_push(*out, ((wrap_added_name_t){name, owner}));
        }
        return;
    }
    parse_tree_t *signature = child_nt(state->grammar, init->decl_node,
        CORE_STRING_STATIC("func-type-signature"));
    parse_tree_t *param_decl = signature
        ? child_nt(state->grammar, signature, CORE_STRING_STATIC("param-decl"))
        : child_nt(state->grammar, init->decl_node,
                   CORE_STRING_STATIC("param-decl"));
    core_list_t(parse_sym_entry_ptr_t) params =
        core_list_new(parse_sym_entry_ptr_t);
    if (param_decl)
        collect_ir_parameters(state->grammar, param_decl, &params, nullptr);
    for (size_t i = 1; i < params.len; i++)
        if (params.data[i] && params.data[i]->name.data)
            core_list_push(*out,
                           ((wrap_added_name_t){params.data[i]->name, owner}));
    core_list_free(params);
}

static bool
wrap_constructor_names_conflict(ir_lower_context_t *context,
                                parse_visit_t *visit, th_type *layer,
                                ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    core_translation_unit_t *unit = lower ? lower->unit : nullptr;
    n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
    if (!state || !layer) return false;
    core_list_t(wrap_added_name_t) names = core_list_new(wrap_added_name_t);
    th_type *current = layer;
    for (size_t depth = 0; current && depth < 64; depth++) {
        const n00bb_wrap_declaration_t *wrapper =
            n00bb_wrap_layer_declaration(unit, current);
        if (!wrapper) {
            collect_base_constructor_names(state, current, &names);
            break;
        }
        th_type *inner = n00bb_wrap_layer_inner(state->types, current);
        const n00bb_wrap_clause_t *clause = inner
            ? find_init_clause(unit, wrapper, inner) : nullptr;
        collect_added_constructor_names(visit->grammar, wrapper, clause,
                                        &names);
        current = inner;
    }
    bool conflict = false;
    for (size_t i = 0; i < names.len && !conflict; i++)
        for (size_t j = 0; j < i; j++) {
            if (!core_string_eq(names.data[i].name, names.data[j].name))
                continue;
            lower_report(context, N00B_DIAG_WRAP_CONSTRUCTOR_PARAM_CONFLICT,
                         span, N00B_TEXT_ADDED_PARAM_NAME_CONFLICTS,
                         N00BB_ARGS(ARG_TEXT(names.data[i].name)));
            conflict = true;
            break;
        }
    core_list_free(names);
    return conflict;
}

static bool
wrap_embed_callback(ir_lower_context_t *context, ir_value_t *object,
                    ir_value_t *callback, ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    n00bb_tu_state_t *state = lower ? tu_state(lower->unit) : nullptr;
    ir_value_t *current = object;
    for (size_t depth = 0; state && current && depth < 64; depth++) {
        th_type *inner = layer_inner_type(current->type);
        if (!inner) return false;
        if (n00bb_record_shape(state, inner)) {
            current = n00bb_wrap_inner_view(context, current, span);
            continue;
        }
        ir_value_t *reference = n00bb_reference_view(context, current, span);
        ir_instr_t *field = reference
            ? ir_lower_emit_instruction(context, IR_OP_FIELD, span) : nullptr;
        return field
            && ir_lower_set_temp_dest(context, field,
                   CORE_STRING_STATIC("__wrap_inner_"),
                   th_ind(ir_module_types(context->module), 0, inner))
            && ir_instr_operand_value(field, reference)
            && ir_instr_operand_name(field, N00BB_WRAP_EMBED_INNER)
            && n00bb_emit_indirect_write(context, field->dest, callback, span);
    }
    return false;
}

static ir_lower_result_t
wrap_construct_layer_impl(ir_lower_context_t *context, parse_visit_t *visit,
                          th_type *layer, ir_span_t span,
                          ir_value_t *callback, size_t positional_skip,
                          const n00bb_deferred_callback_t *deferred)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    core_translation_unit_t *unit = lower ? lower->unit : nullptr;
    n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
    const n00bb_wrap_declaration_t *wrapper = unit
        ? n00bb_wrap_layer_declaration(unit, layer) : nullptr;
    if (!lower || !state || !wrapper)
        return (ir_lower_result_t){.status = IR_LOWER_FAILED};
    if (wrap_constructor_names_conflict(context, visit, layer, span))
        return (ir_lower_result_t){.status = IR_LOWER_FAILED};

    th_type *reference = n00bb_reference_definition(
        ir_module_types(context->module), layer);
    th_type *raw_reference = th_ind(ir_module_types(context->module), 0,
        th_name(ir_module_types(context->module), CORE_STRING_STATIC("byte")));
    th_type *shape = n00bb_record_shape(state, layer);
    if (!reference || !raw_reference || !shape)
        return lower_internal(context, span,
            "could not describe the wrapped allocation request");

    const n00bb_wrap_clause_t *allocate = find_allocate_clause(unit, wrapper,
        n00bb_wrap_layer_inner(state->types, layer));
    ir_func_t *allocator = nullptr;
    if (allocate)
        allocator = n00bb_wrap_lower_func_clause(lower->lowerer,
            visit->grammar, unit, lower->units, lower->ir_context, wrapper,
            allocate, layer, raw_reference,
            n00bb_ir_builtin_type(context->module, CORE_STRING_STATIC("nil")),
            CORE_STRING_STATIC("__allocate"));
    if (!allocator)
        allocator = n00bb_wrap_default_allocate(context, layer, span);
    ir_value_t *storage = nullptr;
    if (!allocator || !emit_storage_call(context, allocator, layer, raw_reference,
                                         shape, span, &storage))
        return lower_internal(context, span,
            "could not allocate the wrapped object");
    const n00bb_wrap_clause_t *release_clause = find_target_clause(unit,
        wrapper, n00bb_wrap_layer_inner(state->types, layer),
        CORE_STRING_STATIC("__release"));
    ir_func_t *release = release_clause
        ? n00bb_wrap_lower_func_clause(lower->lowerer, visit->grammar, unit,
            lower->units, lower->ir_context, wrapper, release_clause, layer,
            n00bb_ir_builtin_type(context->module, CORE_STRING_STATIC("nil")),
            n00bb_ir_builtin_type(context->module, CORE_STRING_STATIC("nil")),
            CORE_STRING_STATIC("__release")) : nullptr;
    if ((release_clause && !release) || (release && (!storage->def
            || !ir_annot_set(lower->ir_context, &storage->def->annots,
                (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.release"),
                             .kind = IR_ANNOT_VALUE,
                             .v = ir_func_address(release->owner, release)}))))
        return lower_internal(context, span,
            "could not lower the wrapper release hook");
    ir_instr_t *storage_view = storage
        ? ir_lower_emit_instruction(context, IR_OP_BITCAST, span) : nullptr;
    ir_instr_t *conversion = storage_view
        && ir_lower_set_temp_dest(context, storage_view,
               CORE_STRING_STATIC("__wrap_storage_view_"), reference)
        && ir_instr_operand_value(storage_view, storage)
        ? ir_lower_emit_instruction(context, IR_OP_NOMINAL_CAST, span)
        : nullptr;
    ir_value_t *object = conversion
        && ir_lower_set_temp_dest(context, conversion,
               CORE_STRING_STATIC("__n00bb_"), layer)
        && ir_instr_operand_value(conversion, storage_view->dest)
        ? conversion->dest : nullptr;
    if (!object)
        return lower_internal(context, span,
            "could not allocate the wrapped object");
    if (callback && !wrap_embed_callback(context, object, callback, span))
        return lower_internal(context, span,
            "could not embed the constructed callback in its wrapper");

    th_type *inner = n00bb_wrap_layer_inner(state->types, layer);
    const n00bb_wrap_clause_t *clause = find_init_clause(unit, wrapper,
                                                         inner);
    if (!clause)
        return wrap_delegate_construction(context, visit, object, span,
                                          positional_skip, deferred);
    bool proceeds = clause->archived ? clause->archived_proceeds
        : clause_body_proceeds(visit->grammar, clause->body);
    if (!proceeds && wrap_inner_needs_construction(unit, inner))
        return lower_report(context,
            N00B_DIAG_WRAP_CONSTRUCTOR_PROCEED_REQUIRED, span,
            N00B_TEXT_INNER_CONSTRUCTOR_NEVER_RUNS, N00BB_NO_ARGS);

    ir_func_t *init = n00bb_wrap_lower_init_clause(lower->lowerer,
        visit->grammar, unit, lower->units, lower->ir_context, wrapper,
        clause, layer);
    if (!init) {
        if (clause->archived)
            return (ir_lower_result_t){.status = IR_LOWER_FAILED};
        return lower_internal(context, span,
            "could not lower the wrapper constructor");
    }

    ir_value_t *callee = ir_func_address(init->owner, init);
    ir_instr_t *call = callee
        ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    parse_tree_t *args = child_nt(visit->grammar, visit->node,
        CORE_STRING_STATIC("call-args"));
    core_list_t(n00bb_tree_ptr_t) positional = core_list_new(n00bb_tree_ptr_t);
    collect_positional_nodes(visit->grammar,
        child_nt(visit->grammar, args, CORE_STRING_STATIC("positional-args")),
        &positional);
    core_list_t(n00bb_tree_ptr_t) keywords = core_list_new(n00bb_tree_ptr_t);
    collect_keyword_nodes(visit->grammar,
        child_nt(visit->grammar, args, CORE_STRING_STATIC("keyword-args")),
        &keywords);
    bool ok = call
        && ir_lower_set_temp_dest(context, call,
               CORE_STRING_STATIC("__wrap_init_"),
               n00bb_ir_builtin_type(context->module,
                   CORE_STRING_STATIC("nil")))
        && ir_instr_operand_value(call, callee)
        && ir_instr_operand_value(call, object);
    size_t visible_positional = positional_skip < positional.len
        ? positional.len - positional_skip : 0;
    size_t positional_capacity = 0;
    for (uint32_t p = 1; init && p < init->n_params; p++)
        if (!ir_func_parameter_is_optional(init, p))
            positional_capacity++;
    if (ok && init && visible_positional > positional_capacity) {
        core_string_t takes = n00bb_text(N00B_TEXT_POSITIONAL_ARGUMENT_COUNT,
            N00BB_ARGS(ARG_NUMBER(positional_capacity)));
        ir_lower_result_t reported = lower_report(context,
            N00B_DIAG_CALL_TOO_MANY_ARGUMENTS,
            visible_positional ? lower_span_for_tree(context,
                positional.data[positional_skip + positional_capacity]) : span,
            N00B_TEXT_FUNCTION_TAKES_BUT_CALL_PASSES,
            N00BB_ARGS(ARG_TEXT(takes), ARG_NUMBER(visible_positional),
                       ARG_TEXT((core_string_t){0})));
        core_free(takes.data);
        core_list_free(keywords);
        core_list_free(positional);
        return reported;
    }
    if (ok && init) {
        size_t required = 0;
        size_t missing_at = 0;
        for (uint32_t p = 1; p < init->n_params; p++) {
            if (ir_func_parameter_is_optional(init, p)) continue;
            required++;
            if (p <= visible_positional || missing_at) continue;
            bool by_name = false;
            for (size_t k = 0; !by_name && k < keywords.len; k++)
                by_name = init->params[p]->name.data
                    && core_string_eq(init->params[p]->name,
                                      call_keyword_name(keywords.data[k]));
            if (!by_name) missing_at = p;
        }
        if (missing_at) {
            core_string_t takes = n00bb_text(N00B_TEXT_ARGUMENT_COUNT,
                N00BB_ARGS(ARG_NUMBER(required)));
            ir_lower_result_t reported = lower_report(context,
                N00B_DIAG_CALL_TOO_MANY_ARGUMENTS, span,
                N00B_TEXT_FUNCTION_TAKES_BUT_CALL_PASSES,
                N00BB_ARGS(ARG_TEXT(takes),
                           ARG_NUMBER(visible_positional + keywords.len),
                           ARG_TEXT((core_string_t){0})));
            core_free(takes.data);
            core_list_free(keywords);
            core_list_free(positional);
            return reported;
        }
    }
    for (size_t i = 0; ok && i < keywords.len; i++) {
        core_string_t wanted = call_keyword_name(keywords.data[i]);
        bool known = false;
        for (uint32_t p = 0; !known && init && p < init->n_params; p++)
            known = init->params[p]->name.data
                && core_string_eq(init->params[p]->name, wanted);
        if (!known) {
            ir_lower_result_t reported = lower_report(context,
                N00B_DIAG_CALL_UNKNOWN_NAMED_ARGUMENT,
                lower_span_for_tree(context, keywords.data[i]),
                N00B_TEXT_THIS_FUNCTION_HAS_NO_PARAMETER,
                N00BB_ARGS(ARG_TEXT(wanted)));
            core_list_free(keywords);
            core_list_free(positional);
            return reported;
        }
    }
    for (size_t i = 0; ok && i < visible_positional; i++) {
        ir_value_t *value = deferred && i < deferred->argument_count
            ? deferred->arguments[i]
            : ir_lower_node_value(context,
                positional.data[positional_skip + i]);
        ok = value && ir_instr_operand_value(call, value);
    }
    for (size_t i = 0; ok && i < keywords.len; i++) {
        parse_tree_t *expression = child_nt(visit->grammar, keywords.data[i],
            CORE_STRING_STATIC("expression"));
        size_t argument = visible_positional + i;
        ir_value_t *value = deferred && argument < deferred->argument_count
            ? deferred->arguments[argument]
            : expression ? ir_lower_node_value(context, expression) : nullptr;
        ok = value && ir_instr_operand_named(call,
            call_keyword_name(keywords.data[i]), value);
    }
    core_list_free(keywords);
    core_list_free(positional);
    ok = ok && ir_instr_set_call_signature(call, init->type)
        && n00bb_place_named_arguments(call, init);
    if (!ok)
        return lower_internal(context, span,
            "could not emit the wrapper constructor call");
    return (ir_lower_result_t){IR_LOWER_VALUE, object};
}

ir_lower_result_t
n00bb_wrap_construct_layer(ir_lower_context_t *context, parse_visit_t *visit,
                           th_type *layer, ir_span_t span)
{
    return wrap_construct_layer_impl(context, visit, layer, span, nullptr, 0,
                                     nullptr);
}

ir_lower_result_t
n00bb_wrap_construct_callback_layer(ir_lower_context_t *context,
    parse_visit_t *visit, th_type *layer, ir_value_t *callback,
    const n00bb_deferred_callback_t *deferred, ir_span_t span)
{
    return wrap_construct_layer_impl(context, visit, layer, span, callback, 1,
                                     deferred);
}

ir_func_t *
n00bb_wrap_release_for_cast(ir_instr_t *cast, ir_instr_t **source,
                            ir_value_t **storage)
{
    ir_value_t *view = cast && cast->op == IR_OP_NOMINAL_CAST
        && cast->n_operands ? ir_operand_value(&cast->operands[0]) : nullptr;
    ir_instr_t *bitcast = view && view->kind == IR_VAL_INSTR
        ? view->def : nullptr;
    ir_value_t *raw = bitcast && bitcast->op == IR_OP_BITCAST
        && bitcast->n_operands ? ir_operand_value(&bitcast->operands[0])
                               : nullptr;
    ir_instr_t *call = raw && raw->kind == IR_VAL_INSTR ? raw->def : nullptr;
    ir_annot_t *annot = call && call->op == IR_OP_CALL
        ? ir_annot_get(&call->annots, CORE_STRING_STATIC("n00bb.wrap.release"))
        : nullptr;
    ir_func_t *release = annot && annot->kind == IR_ANNOT_VALUE
        && annot->v && annot->v->kind == IR_VAL_FUNC ? annot->v->owner
                                                     : nullptr;
    if (release && source) *source = call;
    if (release && storage) *storage = raw;
    return release;
}

bool
n00bb_wrap_emit_release(ir_lower_context_t *context, ir_func_t *release,
                        ir_value_t *storage, ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    n00bb_tu_state_t *state = lower ? tu_state(lower->unit) : nullptr;
    ir_annot_t *layer_annot = release ? ir_annot_get(&release->annots,
        CORE_STRING_STATIC("n00bb.wrap.layer")) : nullptr;
    th_type *layer = layer_annot && layer_annot->kind == IR_ANNOT_TYPE
        ? layer_annot->t : nullptr;
    th_type *shape = state && layer ? n00bb_record_shape(state, layer)
                                    : nullptr;
    ir_value_t *size = nullptr, *type = nullptr, *count = nullptr;
    bool requested = shape && emit_storage_request(context, layer, shape,
        span, &size, &type, &count);
    ir_value_t *callee = release
        ? ir_func_address(release->owner, release) : nullptr;
    ir_instr_t *call = requested && callee
        ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    return call
        && ir_lower_set_temp_dest(context, call,
               CORE_STRING_STATIC("__wrap_released_"),
               n00bb_ir_builtin_type(context->module, CORE_STRING_STATIC("nil")))
        && ir_instr_operand_value(call, callee)
        && ir_instr_operand_value(call, storage)
        && ir_instr_operand_value(call, size)
        && ir_instr_operand_value(call, type)
        && ir_instr_operand_value(call, count)
        && ir_instr_set_call_signature(call, release->type)
        && n00bb_bind_call_target(context->function, call, release, true);
}

bool
n00bb_wrap_function_target(const ir_func_t *function,
                           core_string_t target)
{
    ir_annot_t *annot = function
        ? ir_annot_get(&((ir_func_t *)function)->annots,
            CORE_STRING_STATIC("n00bb.wrap.target")) : nullptr;
    return annot && annot->kind == IR_ANNOT_STR
        && core_string_eq(annot->s, target);
}

bool
n00bb_wrap_memory_manager_hook(const ir_func_t *function)
{
    return n00bb_wrap_function_target(function,
        CORE_STRING_STATIC("__allocate"))
        || n00bb_wrap_function_target(function,
            CORE_STRING_STATIC("__release"))
        || n00bb_wrap_function_target(function,
            CORE_STRING_STATIC("__gc_seen"))
        || n00bb_wrap_function_target(function,
            CORE_STRING_STATIC("__gc_finished"));
}

ir_value_t *
n00bb_wrap_finalize_storage(ir_lower_context_t *context, ir_func_t *caller,
                            ir_value_t *raw, th_type *result_type,
                            ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    core_translation_unit_t *unit = lower ? lower->unit : nullptr;
    ir_annot_t *layer_annot = caller
        ? ir_annot_get(&caller->annots, CORE_STRING_STATIC("n00bb.wrap.layer"))
        : nullptr;
    th_type *layer = layer_annot && layer_annot->kind == IR_ANNOT_TYPE
        ? layer_annot->t : nullptr;
    th_type *inner = layer ? layer_inner_type(layer) : nullptr;
    th_env_method_t finalizer = {0};
    bool has_finalizer = inner
        && n00bb_type_finalizer(unit, inner, &finalizer);
    ir_module_t *owner = nullptr;
    ir_func_t *function = has_finalizer
        ? n00bb_record_field_method(context, &finalizer, &owner) : nullptr;
    ir_value_t *callee = owner && function
        ? ir_func_address(owner, function) : nullptr;
    ir_instr_t *call = raw && callee
        ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    return call
        && ir_lower_set_temp_dest(context, call,
               CORE_STRING_STATIC("__wrap_finalized_"), result_type)
        && ir_instr_operand_value(call, callee)
        && ir_instr_operand_value(call, raw)
        && ir_instr_set_call_signature(call, finalizer.signature)
        && n00bb_bind_call_target(context->function, call, function, true)
        ? call->dest : nullptr;
}

ir_func_t *
n00bb_wrap_default_allocate(ir_lower_context_t *context, th_type *type,
                            ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    n00bb_tu_state_t *state = lower ? tu_state(lower->unit) : nullptr;
    ir_module_t *module = context ? context->module : nullptr;
    th_ctx *types = module ? ir_module_types(module) : nullptr;
    th_type *layer = th_resolve(type);
    th_type *reference = nullptr;
    if (layer && th_kind_of(layer) == TH_INDIRECTION) {
        reference = layer;
        layer = th_resolve(th_ind_referent(layer));
    }
    th_type *shape = state && layer
        ? n00bb_record_shape(state, layer) : nullptr;
    if (!reference && layer)
        reference = n00bb_reference_definition(types, layer);
    th_type *size_type = types
        ? th_name(types, CORE_STRING_STATIC("uint")) : nullptr;
    th_type *raw_reference = types ? th_ind(types, 0,
        th_name(types, CORE_STRING_STATIC("byte"))) : nullptr;
    th_type *type_type = types
        ? th_name(types, CORE_STRING_STATIC("typespec")) : nullptr;
    if (!module || !types || !shape || !reference || !raw_reference
        || !size_type || !type_type)
        return nullptr;
    th_param params[] = {
        {.mode = TH_IN, .type = size_type},
        {.mode = TH_IN, .type = type_type},
        {.mode = TH_IN, .type = size_type},
    };
    th_type *signature = th_func_with_error(types, raw_reference,
        th_name(types, CORE_STRING_STATIC("nil")), params, 3, nullptr,
        nullptr, 0);
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_allocate_%llu",
        (unsigned long long)th_hash(types, th_resolve(layer)));
    ir_func_t *function = signature
        ? ir_func_find(module, core_buffer_string(&name)) : nullptr;
    if (!function && signature)
        function = ir_func_add(module, core_buffer_string(&name), signature,
                               IR_LINK_INTERNAL);
    core_buffer_release(&name);
    if (!function || function->n_blocks) return function;
    bool params_ok = ir_param_add(function, CORE_STRING_STATIC("_size"),
                                  size_type)
        && ir_param_add(function, CORE_STRING_STATIC("_type"), type_type)
        && ir_param_add(function, CORE_STRING_STATIC("_count"), size_type);
    if (!params_ok) return nullptr;
    ir_block_t *entry = ir_block_add(function, CORE_STRING_STATIC("entry"));
    if (!entry) return nullptr;
    n00bb_lower_context_t body_data = {
        .grammar = lower->grammar,
        .lowerer = lower->lowerer,
        .ir_context = lower->ir_context,
        .units = lower->units,
        .unit = lower->unit,
        .function_symbol = lower->function_symbol,
        .loops = core_list_new(n00bb_loop_frame_t),
        .default_params = core_list_new(n00bb_default_param_t),
        .solved = lower->solved,
    };
    ir_lower_context_t body = {
        .module = module,
        .function = function,
        .block = entry,
        .diagnostics = context->diagnostics,
        .file_id = context->file_id,
        .user = &body_data,
        .next_value_id = 1,
        .reachable = true,
    };
    ir_instr_t *allocation = ir_lower_emit_instruction(&body, IR_OP_ALLOC,
                                                       span);
    ir_instr_t *raw = allocation
        ? ir_lower_emit_instruction(&body, IR_OP_BITCAST, span) : nullptr;
    bool ok = allocation && raw
        && ir_lower_set_temp_dest(&body, allocation,
               CORE_STRING_STATIC("__n00bb_object_"), reference)
        && ir_instr_operand_type(allocation, shape)
        && ir_instr_set_fresh(allocation)
        && ir_lower_set_temp_dest(&body, raw,
               CORE_STRING_STATIC("__wrap_raw_storage_"), raw_reference)
        && ir_instr_operand_value(raw, allocation->dest)
        && n00bb_emit_success_return(&body, raw->dest, span);
    if (!ok) return nullptr;
    context->next_value_id = body.next_value_id;
    return function;
}

bool
n00bb_wrap_clause_body(parse_grammar_t *grammar, parse_tree_t *body)
{
    parse_tree_t *parent = body ? parse_tree_parent(body) : nullptr;
    return parent && nt_is(grammar, parent, CORE_STRING_STATIC("wrapper-clause"));
}

static th_type *
layer_inner_type(th_type *layer)
{
    layer = layer ? th_resolve(layer) : nullptr;
    if (!layer || th_kind_of(layer) != TH_NAMED
        || th_named_nargs(layer) < 1)
        return nullptr;
    const th_arg *arg = th_named_arg(layer, 0);
    return arg && arg->kind == TH_ARG_TYPE ? arg->type : nullptr;
}

ir_value_t *
n00bb_wrap_inner_view(ir_lower_context_t *context, ir_value_t *source,
                      ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    core_translation_unit_t *unit = lower ? lower->unit : nullptr;
    n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
    th_type *inner = source ? layer_inner_type(source->type) : nullptr;
    ir_annot_t *record_template = context->function
        ? ir_annot_get(&context->function->annots,
              CORE_STRING_STATIC("n00bb.wrap.template-record")) : nullptr;
    bool force_record = record_template
        && record_template->kind == IR_ANNOT_BOOL && record_template->b;
    th_type *shape = state && inner && !force_record
        ? n00bb_record_shape(state, inner) : nullptr;
    ir_value_t *reference = source
        ? n00bb_reference_view(context, source, span) : nullptr;
    if (reference && !shape && !force_record) {
        ir_instr_t *field = ir_lower_emit_instruction(context, IR_OP_FIELD,
                                                      span);
        bool embedded_ok = field
            && ir_lower_set_temp_dest(context, field,
                   CORE_STRING_STATIC("__wrap_inner_"),
                   th_ind(ir_module_types(context->module), 0, inner))
            && ir_instr_operand_value(field, reference)
            && ir_instr_operand_name(field, N00BB_WRAP_EMBED_INNER);
        return embedded_ok
            ? n00bb_emit_indirect_read(context, field->dest, inner, span)
            : nullptr;
    }
    th_type *inner_ref = reference && (shape || force_record)
        ? force_record ? th_ind(ir_module_types(context->module), 0, inner)
                       : n00bb_indirect_type(ir_module_types(context->module),
                                             shape)
        : nullptr;
    ir_instr_t *cast = reference && inner_ref
        ? ir_lower_emit_instruction(context, IR_OP_BITCAST, span) : nullptr;
    bool ok = cast
        && ir_lower_set_temp_dest(context, cast,
               CORE_STRING_STATIC("__wrap_inner_"), inner_ref)
        && ir_instr_operand_value(cast, reference);
    ir_instr_t *view = ok
        ? ir_lower_emit_instruction(context, IR_OP_NOMINAL_CAST, span)
        : nullptr;
    ok = view
        && ir_lower_set_temp_dest(context, view,
               CORE_STRING_STATIC("__wrap_inner_obj_"), inner)
        && ir_instr_operand_value(view, cast->dest);
    return ok ? view->dest : nullptr;
}

static ir_value_t *
wrap_inner_reference(ir_lower_context_t *context, ir_value_t *self,
                     th_type *inner, ir_span_t span)
{
    th_ctx *types = ir_module_types(context->module);
    ir_value_t *reference = n00bb_reference_view(context, self, span);
    ir_instr_t *field = reference
        ? ir_lower_emit_instruction(context, IR_OP_FIELD, span) : nullptr;
    bool ok = field
        && ir_lower_set_temp_dest(context, field,
            CORE_STRING_STATIC("__wrap_inner_"), th_ind(types, 0, inner))
        && ir_instr_operand_value(field, reference)
        && ir_instr_operand_name(field, N00BB_WRAP_EMBED_INNER);
    return ok ? field->dest : nullptr;
}

static bool
constructor_proceed_leaves_required_params(parse_grammar_t *grammar,
                                           n00bb_tu_state_t *state,
                                           th_type *inner)
{
    parse_sym_entry_t *init = inner_op_symbol(state, inner,
        CORE_STRING_STATIC("__init"));
    if (!init || !init->decl_node) return false;
    parse_tree_t *param_decl = wrap_operation_param_decl(grammar, init);
    core_list_t(parse_sym_entry_ptr_t) params =
        core_list_new(parse_sym_entry_ptr_t);
    if (param_decl)
        collect_ir_parameters(grammar, param_decl, &params, nullptr);
    bool required = false;
    for (size_t i = 1; i < params.len; i++)
        if (params.data[i] && !params.data[i]->is_optional) {
            required = true;
            break;
        }
    core_list_free(params);
    return required;
}

static ir_instr_t *
wrap_proceed_call(ir_lower_context_t *context, ir_func_t *target,
                  th_type *call_signature, ir_value_t *const *operands,
                  size_t operand_count, const size_t *presence_positions,
                  size_t presence_count, uint64_t omissions, th_type *ret,
                  ir_span_t span)
{
    ir_value_t *callee = target->owner
        ? ir_func_address(target->owner, target) : nullptr;
    ir_instr_t *call = callee
        ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    bool ok = call
        && ir_lower_set_temp_dest(context, call,
               CORE_STRING_STATIC("__n00bb_"), ret)
        && ir_instr_operand_value(call, callee);
    for (size_t p = 0; ok && p < operand_count; p++) {
        ir_value_t *operand = operands[p];
        const th_param *formal = call_signature
                && p < th_func_nparams(call_signature)
            ? th_func_param(call_signature, p) : nullptr;
        ir_instr_t *load = operand ? operand->def : nullptr;
        ir_value_t *address = load && load->op == IR_OP_LOAD
                && load->n_operands == 1
            ? ir_operand_value(&load->operands[0]) : nullptr;
        th_type *reference = address ? th_resolve(address->type) : nullptr;
        if (formal && th_mode_by_reference(formal->mode) && operand
            && th_kind_of(th_resolve(operand->type)) != TH_INDIRECTION
            && reference && th_kind_of(reference) == TH_INDIRECTION
            && th_same_type(th_resolve(th_ind_referent(reference)),
                            th_resolve(operand->type)))
            operand = address;
        size_t presence = presence_count;
        for (size_t e = 0; e < presence_count; e++)
            if (presence_positions[e] == p) {
                presence = e;
                break;
            }
        ok = presence < presence_count && (omissions >> presence & 1u)
            ? ir_instr_operand_missing(call)
            : ir_instr_operand_value(call, operand);
    }
    bool late = ir_annot_get(&target->annots,
        CORE_STRING_STATIC("n00bb.wrap.template-proceed")) != nullptr;
    ok = ok && ir_instr_set_call_signature(call, call_signature)
        && ir_annot_set(ir_module_ctx(context->module), &call->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.proceed-call"),
                         .kind = IR_ANNOT_BOOL, .b = true})
        && (!late || (ir_annot_set(ir_module_ctx(context->module), &call->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.inner-call"),
                         .kind = IR_ANNOT_BOOL, .b = true})
            && ir_annot_set(ir_module_ctx(context->module), &call->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.proceed"),
                         .kind = IR_ANNOT_BOOL, .b = true})));
    ok = ok && n00bb_bind_call_target(context->function, call, target, true);
    return ok ? call : nullptr;
}

static bool
wrap_proceed_leaf_call(ir_lower_context_t *context, ir_func_t *target,
                       th_type *call_signature,
                       ir_value_t *const *operands, size_t operand_count,
                       const size_t *presence_positions, size_t presence_count,
                       uint64_t omissions, th_type *ret, ir_block_t *join,
                       ir_instr_t *phi, ir_span_t span)
{
    ir_instr_t *call = wrap_proceed_call(context, target, call_signature,
        operands, operand_count, presence_positions, presence_count, omissions,
        ret, span);
    return call && (!phi || ir_instr_operand_phi_arm(phi, context->block,
                                                      call->dest))
        && n00bb_emit_jump(context, join, span);
}

static bool
wrap_proceed_presence(ir_lower_context_t *context,
                      n00bb_lower_context_t *lower,
                      ir_func_t *target, th_type *call_signature,
                      ir_value_t *const *operands, size_t operand_count,
                      const size_t *presence_positions,
                      const uint32_t *presence_sources, size_t presence_count,
                      size_t level, uint64_t omissions, th_type *ret,
                      ir_block_t *join, ir_instr_t *phi, ir_span_t span)
{
    if (level == presence_count)
        return wrap_proceed_leaf_call(context, target, call_signature,
                                      operands, operand_count,
                                      presence_positions, presence_count,
                                      omissions, ret, join, phi, span);
    ir_value_t *parameter = ir_func_param_value(context->function,
                                                presence_sources[level]);
    th_type *boolean = n00bb_ir_builtin_type(context->module,
        CORE_STRING_STATIC("bool"));
    ir_instr_t *present = parameter && boolean
        ? ir_lower_emit_instruction(context, IR_OP_PARAM_PRESENT, span)
        : nullptr;
    ir_block_t *given = present
        ? n00bb_branch_block(context, lower, "wrap_given") : nullptr;
    ir_block_t *omitted = given
        ? n00bb_branch_block(context, lower, "wrap_omitted") : nullptr;
    ir_instr_t *branch = present && given && omitted
        ? ir_instr_add(context->block, IR_OP_BRANCH) : nullptr;
    bool ok = branch
        && ir_lower_set_temp_dest(context, present,
               CORE_STRING_STATIC("__n00bb_present_"), boolean)
        && ir_instr_operand_value(present, parameter)
        && ir_instr_operand_value(branch, present->dest)
        && ir_instr_operand_block(branch, given)
        && ir_instr_operand_block(branch, omitted);
    if (!ok) return false;
    branch->span = span;
    context->block = given;
    context->reachable = true;
    if (!wrap_proceed_presence(context, lower, target, call_signature,
                               operands, operand_count, presence_positions,
                               presence_sources, presence_count, level + 1,
                               omissions & ~(UINT64_C(1) << level), ret,
                               join, phi, span))
        return false;
    context->block = omitted;
    context->reachable = true;
    return wrap_proceed_presence(context, lower, target, call_signature,
                                 operands, operand_count, presence_positions,
                                 presence_sources, presence_count, level + 1,
                                 omissions | (UINT64_C(1) << level), ret,
                                 join, phi, span);
}

static uint64_t
wrap_deferred_optional_mask(parse_grammar_t *grammar, n00bb_tu_state_t *state,
                            th_type *inner, core_string_t tag)
{
    parse_sym_entry_t *operation = inner_op_symbol(state, inner, tag);
    if (operation) return wrap_operation_optional_mask(grammar, operation);
    if (!core_string_eq(tag, CORE_STRING_STATIC("__call"))) return 0;
    n00bb_callback_contract_t *contract = wrap_callback_contract(state, inner);
    if (!contract || contract->custom_call || !contract->symbol) return 0;
    parse_tree_t *formals = callable_formal_parameters(grammar,
                                                       contract->symbol);
    th_type *handler = th_resolve(contract->handler_type);
    uint64_t optional = 0;
    size_t start = contract->state_type ? 1 : 0;
    for (size_t i = start; handler && i < th_func_nparams(handler) && i < 64;
         i++) {
        uint8_t flags = 0;
        size_t operation = contract->state_type ? i : i + 1;
        if (function_parameter_info(grammar, contract->symbol, formals, i,
                nullptr, nullptr, &flags, nullptr) && (flags & 1u))
            optional |= UINT64_C(1) << (operation - 1);
    }
    return optional;
}

static core_string_t
wrap_deferred_parameter_name(parse_grammar_t *grammar, n00bb_tu_state_t *state,
    th_type *inner, core_string_t tag, n00bb_callback_contract_t *callback,
    size_t operation_index, bool rest)
{
    parse_sym_entry_t *operation = inner_op_symbol(state, inner, tag);
    parse_sym_entry_t *symbol = operation;
    size_t source_index = operation_index;
    if (!symbol && callback && !callback->custom_call) {
        symbol = callback->symbol;
        source_index = callback->state_type ? operation_index
            : operation_index - 1;
    }
    if (rest) {
        th_type *signature = operation ? operation->type
            : callback ? callback->handler_type : nullptr;
        source_index = signature && th_kind_of(th_resolve(signature)) == TH_FUNCTION
            ? th_func_nparams(th_resolve(signature)) : 0;
    }
    core_string_t name = {0};
    if (symbol) {
        parse_tree_t *formals = callable_formal_parameters(grammar, symbol);
        if (function_parameter_info(grammar, symbol, formals, source_index,
                nullptr, &name, nullptr, nullptr) && name.data) return name;
    }
    return (core_string_t){0};
}

static bool
wrap_deferred_unwrap(ir_lower_context_t *base, ir_block_t *join,
                     ir_instr_t *phi, n00bb_lower_context_t *lower)
{
    ir_instr_t *raw = nullptr;
    for (uint32_t i = 0; join && i < join->n_instrs; i++) {
        ir_instr_t *candidate = join->instrs[i];
        ir_value_t *source = candidate->op == IR_OP_COPY
                && candidate->n_operands == 1
            ? ir_operand_value(&candidate->operands[0]) : nullptr;
        if (source == phi->dest && ir_annot_get(&candidate->annots,
                CORE_STRING_STATIC("n00bb.wrap.proceed-result"))) {
            raw = candidate;
            break;
        }
    }
    if (!raw) return false;
    char name_buffer[64];
    core_string_t name = n00bb_format_name(name_buffer, sizeof(name_buffer),
        "__n00bb_deferred_unwrap_%llu",
        (unsigned long long)lower->next_block_id++);
    ir_block_t *continuation = ir_block_split(join, raw->index, name);
    ir_lower_context_t context = *base;
    context.block = join;
    context.reachable = true;
    ir_instr_t *copy = continuation
        ? ir_lower_emit_instruction(&context, IR_OP_COPY, raw->span) : nullptr;
    bool ok = copy
        && ir_lower_set_temp_dest(&context, copy,
            CORE_STRING_STATIC("__n00bb_deferred_outcome_"), phi->dest->type)
        && ir_instr_operand_value(copy, phi->dest);
    parse_visit_t visit = {.grammar = lower->grammar};
    ir_value_t *success = nullptr;
    if (ok)
        ok = n00bb_unwrap_call_outcome(&context, &visit, copy->dest,
                                       raw->span, &success, false);
    if (ok && success) {
        raw->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE,
                                         .value = success};
        ir_instr_uses_changed(raw);
        ok = n00bb_emit_jump(&context, continuation, raw->span);
    }
    else ok = false;
    return ok;
}

static bool
wrap_deferred_rewrite_call(ir_func_t *copy, ir_instr_t *call, th_type *op,
                           uint64_t optional, bool default_callback,
                           n00bb_lower_context_t *lower)
{
    if (!copy || !call || call->n_operands < 2 || !call->dest || !op)
        return false;
    ir_value_t *receiver = ir_operand_value(&call->operands[1]);
    ir_value_t *old = call->dest;
    size_t count = th_func_nparams(op);
    char target_buffer[80];
    core_string_t target_name = n00bb_format_name(target_buffer,
        sizeof(target_buffer), "$wrap_deferred_proceed_%016llx",
        (unsigned long long)th_hash(ir_module_types(copy->owner), op));
    ir_func_t *target = ir_func_find(copy->owner, target_name);
    if (!target) target = ir_func_add(copy->owner, target_name, op,
                                      IR_LINK_EXTERN);
    if (target && !ir_annot_get(&target->annots,
            CORE_STRING_STATIC("n00bb.wrap.template-proceed")))
        ir_annot_set(ir_module_ctx(copy->owner), &target->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.template-proceed"),
                         .kind = IR_ANNOT_BOOL, .b = true});
    for (size_t p = 1; target && p < count && p <= 64; p++)
        if ((optional & (UINT64_C(1) << (p - 1)))
            && !ir_func_set_parameter_optional(target, (uint32_t)p, true))
            return false;
    ir_value_t **operands = core_alloc_array(ir_value_t *, count ? count : 1);
    if (!target || !receiver || !operands || !count) return false;
    operands[0] = receiver;
    for (size_t p = 1; p < count; p++)
        operands[p] = ir_func_param_value(copy, (uint32_t)p);
    char join_buffer[64];
    core_string_t join_name = n00bb_format_name(join_buffer,
        sizeof(join_buffer), "__n00bb_deferred_join_%llu",
        (unsigned long long)lower->next_block_id++);
    ir_block_t *block = call->block;
    ir_block_t *join = ir_block_split(block, call->index + 1, join_name);
    th_type *proceed_type = old->type;
    th_type *failure = th_func_error(op);
    if (failure && th_is_closed(ir_module_types(copy->owner), failure)
        && th_is_nil(failure)
        && ir_type_is_call_outcome(old->type))
        proceed_type = th_func_ret(op);
    ir_lower_context_t context = {
        .module = copy->owner, .function = copy, .block = join,
        .reachable = true, .user = lower,
    };
    ir_instr_t *phi = join ? ir_instr_add(join, IR_OP_PHI) : nullptr;
    bool ok = phi && proceed_type
        && ir_lower_set_temp_dest(&context, phi,
            CORE_STRING_STATIC("__n00bb_deferred_"), proceed_type)
        && ir_instr_move(phi, join, 0)
        && ir_annot_set(ir_module_ctx(copy->owner), &phi->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.proceed"),
                         .kind = IR_ANNOT_BOOL, .b = true});
    if (ok) {
        ir_value_replace_uses(copy, old, phi->dest, nullptr, nullptr);
        ok = ir_instr_erase(call);
    }
    context.block = block;
    size_t positions[64];
    uint32_t sources[64];
    size_t presence_count = 0;
    for (size_t p = 1; ok && p < count && p <= 64; p++) {
        if (!(optional & (UINT64_C(1) << (p - 1)))) continue;
        positions[presence_count] = p;
        sources[presence_count] = p;
        presence_count++;
    }
    if (ok)
        ok = wrap_proceed_presence(&context, lower, target, op, operands,
            count, positions, sources, presence_count, 0, 0, proceed_type,
            join, phi, call->span);
    if (ok && default_callback)
        for (uint32_t b = 0; b < copy->n_blocks; b++)
            for (uint32_t i = 0; i < copy->blocks[b]->n_instrs; i++) {
                ir_instr_t *in = copy->blocks[b]->instrs[i];
                ir_value_t *callee = in->op == IR_OP_CALL && in->n_operands
                    ? ir_operand_value(&in->operands[0]) : nullptr;
                if (!callee || callee->kind != IR_VAL_FUNC
                    || callee->owner != target
                    || !ir_annot_get(&in->annots,
                        CORE_STRING_STATIC("n00bb.wrap.proceed-call")))
                    continue;
                ok = ir_annot_set(ir_module_ctx(copy->owner), &in->annots,
                    (ir_annot_t){
                        .key = CORE_STRING_STATIC("n00bb.wrap.deferred-callback"),
                        .kind = IR_ANNOT_BOOL, .b = true}) && ok;
            }
    if (ok && th_func_error(op) && !th_is_nil(th_func_error(op)))
        ok = wrap_deferred_unwrap(&context, join, phi, lower);
    core_free(operands);
    return ok;
}

static ir_func_t *
wrap_lower_deferred_instance(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
    core_translation_unit_t *unit, core_list_t(core_translation_unit_ptr_t) *units,
    ir_ctx_t *ir_context, const n00bb_wrap_clause_t *clause,
    core_string_t tag,
    ir_func_t *generic, th_type *layer, th_type *ret, th_type *error,
    th_type *op)
{
    n00bb_tu_state_t *state = tu_state(unit);
    th_type *inner = layer_inner_type(layer);
    op = op ? th_resolve(op) : nullptr;
    bool absent_init = !op && core_string_eq(tag,
        CORE_STRING_STATIC("__init"));
    bool variadic = op && th_kind_of(op) == TH_FUNCTION && th_func_rest(op);
    if (variadic) op = th_func_collect_rest(state->types, op);
    size_t count = op && th_kind_of(op) == TH_FUNCTION
        ? th_func_nparams(op) : absent_init ? 1 : 0;
    if (!state || !inner || !generic || !count || count > 66) return nullptr;
    uint64_t optional = wrap_deferred_optional_mask(grammar, state, inner,
                                                     tag);
    n00bb_callback_contract_t *callback = core_string_eq(tag,
        CORE_STRING_STATIC("__call"))
        ? wrap_callback_contract(state, inner) : nullptr;
    bool default_callback = callback && !callback->custom_call;
    th_type *nil = n00bb_ir_builtin_type(unit_module(state),
        CORE_STRING_STATIC("nil"));
    th_param *params = core_alloc_array(th_param, count);
    const th_param *self = th_func_nparams(generic->type)
        ? th_func_param(generic->type, 0) : nullptr;
    bool valid = nil && params && self;
    for (size_t p = 0; valid && p < count; p++) {
        const th_param *actual = p ? th_func_param(op, (uint32_t)p) : nullptr;
        if (!p) params[p] = (th_param){.mode = self->mode, .type = layer};
        else if (!actual) valid = false;
        else params[p] = *actual;
    }
    th_type *result = ret ? ret : absent_init ? nil : th_func_ret(op);
    th_type *failure = error ? error : absent_init ? nil : th_func_error(op);
    th_type *signature = valid && result && failure
        ? th_func_with_error(state->types, result, failure, params, count,
            nullptr, nullptr, 0) : nullptr;
    core_free(params);
    n00bb_specialization_t instance = {0};
    ir_func_t *copy = signature
        ? wrap_specialize_template(ir_context, generic, signature, inner,
            1, 0, &instance) : nullptr;
    valid = copy && copy->n_params == 1;
    if (valid && copy->n_optional_parameters < count) {
        bool *flags = ir_alloc(ir_module_ctx(copy->owner), count * sizeof(*flags));
        valid = flags != nullptr;
        if (valid) {
            memset(flags, 0, count * sizeof(*flags));
            if (copy->n_optional_parameters)
                memcpy(flags, copy->optional_parameters,
                    copy->n_optional_parameters * sizeof(*flags));
            copy->optional_parameters = flags;
            copy->n_optional_parameters = (uint32_t)count;
        }
    }
    for (size_t p = 1; valid && p < count; p++) {
        const th_param *formal = th_func_param(op, (uint32_t)p);
        bool rest_parameter = variadic && p + 1 == count;
        core_string_t actual_name = wrap_deferred_parameter_name(grammar,
            state, inner, tag, callback, rest_parameter ? 0 : p,
            rest_parameter);
        char generated[48];
        if (!actual_name.data)
            actual_name = n00bb_format_name(generated, sizeof(generated),
                                            "__deferred_%zu", p);
        ir_value_t *parameter = formal
            ? ir_param_add(copy, actual_name, formal->type) : nullptr;
        valid = parameter && (!(optional & (UINT64_C(1) << (p - 1)))
            || ir_param_set_optional(parameter, true));
    }
    core_list_t(n00bb_ir_instr_ptr_t) proceeds =
        core_list_new(n00bb_ir_instr_ptr_t);
    for (uint32_t b = 0; copy && b < copy->n_blocks; b++)
        for (uint32_t i = 0; i < copy->blocks[b]->n_instrs; i++) {
            ir_instr_t *in = copy->blocks[b]->instrs[i];
            if (ir_annot_get(&in->annots,
                    CORE_STRING_STATIC("n00bb.wrap.proceed-call")))
                core_list_push(proceeds, in);
        }
    n00bb_lower_context_t lower = {
        .grammar = grammar, .lowerer = lowerer, .ir_context = ir_context,
        .units = units, .unit = unit,
    };
    th_type *interned = copy ? ir_type_intern(copy->owner, signature) : nullptr;
    if (copy && interned) copy->type = interned;
    valid = valid && interned && ir_func_set_callable_contract(copy, interned)
        && ir_annot_set(ir_module_ctx(copy->owner), &copy->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.deferred-instance"),
                         .kind = IR_ANNOT_BOOL, .b = true});
    for (size_t i = 0; valid && i < proceeds.len; i++) {
        ir_instr_t *proceed = proceeds.data[i];
        if (!absent_init) {
            valid = wrap_deferred_rewrite_call(copy, proceed, op, optional,
                                               default_callback, &lower);
            continue;
        }
        proceed->op = IR_OP_NIL;
        proceed->n_operands = 0;
        valid = ir_annot_set(ir_module_ctx(copy->owner), &proceed->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.proceed-call"),
                         .kind = IR_ANNOT_BOOL, .b = false})
            && ir_annot_set(ir_module_ctx(copy->owner), &proceed->annots,
                (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.inner-call"),
                             .kind = IR_ANNOT_BOOL, .b = false});
    }
    ir_lower_context_t registration = {
        .module = copy ? copy->owner : nullptr, .function = copy,
        .user = &lower,
    };
    for (uint32_t b = 0; valid && b < copy->n_blocks; b++)
        for (uint32_t i = 0; i < copy->blocks[b]->n_instrs; i++)
            n00bb_rewrite_later(&registration, copy->blocks[b]->instrs[i]);
    core_list_free(proceeds);
    if (!valid) {
        core_list_free(instance.outcomes);
        return nullptr;
    }
    ir_func_t *finished = wrap_finish_archived(state, layer, clause, tag,
        copy, &instance, false);
    return finished;
}

static ir_value_t *
wrap_template_proceed_call(ir_lower_context_t *context, ir_func_t *target,
                           ir_value_t *const *operands, size_t operand_count,
                           th_type *ret, ir_span_t span)
{
    ir_instr_t *call = wrap_proceed_call(context, target, target->type,
        operands, operand_count, nullptr, 0, 0, ret, span);
    return call ? call->dest : nullptr;
}

static ir_lower_result_t
complete_proceed(ir_lower_context_t *context, parse_visit_t *visit,
                 ir_span_t span, bool optional_null)
{
    ir_module_t *module = context->module;
    th_ctx *types = ir_module_types(module);
    ir_instr_t *statement = ir_lower_emit_instruction(context, IR_OP_NIL, span);
    if (!statement
        || !ir_lower_set_temp_dest(context, statement,
               CORE_STRING_STATIC("__n00bb_"), th_nil(types)))
        return lower_internal(context, span, "could not complete proceed");
    ir_annot_set(ir_module_ctx(module), &statement->annots,
        (ir_annot_t){.key = CORE_STRING_STATIC("ir.result_discarded"),
                     .kind = IR_ANNOT_BOOL, .b = true});
    ir_annot_set(ir_module_ctx(module), &statement->annots,
        (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.proceed"),
                     .kind = IR_ANNOT_BOOL, .b = true});
    if (optional_null)
        ir_annot_set(ir_module_ctx(module), &statement->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.optional-null"),
                         .kind = IR_ANNOT_BOOL, .b = true});
    ir_lower_set_node_value(context, visit->node, statement->dest);
    return (ir_lower_result_t){IR_LOWER_VALUE, statement->dest};
}

static ir_value_t *
wrap_callback_proceed(ir_lower_context_t *context, parse_visit_t *visit,
                      n00bb_callback_contract_t *contract, th_type *inner,
                      ir_value_t *const *operands, size_t operand_count,
                      th_type *ret, ir_span_t span)
{
    th_ctx *types = ir_module_types(context->module);
    th_type *signature = n00bb_specialize_callback_signature(types, contract,
        inner, contract->call_type);
    signature = signature ? th_func_collect_rest(types, signature) : nullptr;
    bool rest = th_func_rest(th_resolve(contract->call_type)) != nullptr;
    size_t rest_operand = th_func_nparams(th_resolve(signature));
    ir_value_t **values = core_alloc_array(ir_value_t *, operand_count);
    bool ok = values != nullptr;
    for (size_t i = 0; ok && i < operand_count; i++) {
        values[i] = operands[i];
        if (rest && i == rest_operand && values[i])
            values[i] = n00bb_dispatch(context, CORE_STRING_STATIC("__copy"),
                &values[i], 1, values[i]->type, span);
        ok = values[i] != nullptr;
    }
    ir_instr_t *call = ok && signature
        ? ir_lower_emit_instruction(context, IR_OP_CALLBACK_INVOKE, span)
        : nullptr;
    ok = call && ir_lower_set_temp_dest(context, call,
        CORE_STRING_STATIC("__n00bb_proceed"), ret);
    for (size_t i = 0; ok && i < operand_count; i++)
        ok = ir_instr_operand_value(call, values[i]);
    core_free(values);
    ok = ok && ir_instr_set_call_signature(call, signature)
        && ir_instr_set_callback_invoke_handler(call,
            n00bb_specialize_callback_signature(types, contract, inner,
                                                contract->handler_type))
        && ir_annot_set(ir_module_ctx(context->module), &call->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.proceed-call"),
                         .kind = IR_ANNOT_BOOL, .b = true});
    uint64_t optional = 0;
    parse_tree_t *formals = callable_formal_parameters(visit->grammar,
                                                        contract->symbol);
    th_type *handler = th_resolve(contract->handler_type);
    for (size_t i = 0; handler && i < th_func_nparams(handler); i++) {
        uint8_t flags = 0;
        if (!function_parameter_info(visit->grammar, contract->symbol,
                formals, i, nullptr, nullptr, &flags, nullptr)) continue;
        if ((flags & 1u) && i >= 64) return nullptr;
        if (flags & 1u) optional |= UINT64_C(1) << i;
    }
    if (optional && !ir_annot_set(ir_module_ctx(context->module), &call->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.callback-optionals"),
                         .kind = IR_ANNOT_INT, .i = {.mag = optional}}))
        return nullptr;
    return ok ? call->dest : nullptr;
}

ir_lower_result_t
n00bb_wrap_lower_proceed(ir_lower_context_t *context, parse_visit_t *visit,
                         ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    core_translation_unit_t *unit = lower ? lower->unit : nullptr;
    if (!lower || !unit || !context->function || !context->function->n_params)
        return lower_internal(context, span,
            "proceed outside a wrapper clause");
    ir_value_t *self = ir_func_param_value(context->function, 0);
    th_type *layer = self ? self->type : nullptr;

    th_ctx *types = ir_module_types(context->module);
    ir_annot_t *target_annot = ir_annot_get(&context->function->annots,
        CORE_STRING_STATIC("n00bb.wrap.target"));
    core_string_t target = target_annot && target_annot->kind == IR_ANNOT_STR
        ? target_annot->s : CORE_STRING_STATIC("__init");
    ir_annot_t *template_annot = ir_annot_get(&context->function->annots,
        CORE_STRING_STATIC("n00bb.wrap.proceed-target"));
    ir_func_t *template_proceed = template_annot
        && template_annot->kind == IR_ANNOT_VALUE && template_annot->v
        && template_annot->v->kind == IR_VAL_FUNC
            ? template_annot->v->owner : nullptr;
    bool is_allocate = core_string_eq(target, CORE_STRING_STATIC("__allocate"));
    if (is_allocate) {
        ir_annot_t *layer_annot = ir_annot_get(&context->function->annots,
            CORE_STRING_STATIC("n00bb.wrap.layer"));
        if (layer_annot && layer_annot->kind == IR_ANNOT_TYPE)
            layer = layer_annot->t;
    }
    th_type *inner = layer_inner_type(layer);
    bool optional = core_tree_num_children(visit->node) > 1;
    if (optional && !optional_target_present(unit, inner, target))
        return complete_proceed(context, visit, span, true);
    ir_value_t *inner_obj = nullptr;
    if (!is_allocate) {
        inner_obj = n00bb_wrap_inner_view(context, self, span);
        if (!inner_obj)
            return lower_internal(context, span,
                "could not read the inner object for proceed");
    }
    if (is_allocate) {
        ir_func_t *fallback = n00bb_wrap_default_allocate(context, layer,
                                                          span);
        ir_value_t *storage = nullptr;
        th_type *reference = th_ind(types, 0,
            th_name(types, CORE_STRING_STATIC("byte")));
        th_type *shape = n00bb_record_shape(tu_state(unit), layer);
        if (!fallback || !reference || !shape
            || !emit_storage_call(context, fallback, layer, reference, shape,
                                  span, &storage))
            return lower_internal(context, span,
                "could not lower allocation proceed");
        return (ir_lower_result_t){IR_LOWER_VALUE, storage};
    }
    if (!self || !inner)
        return lower_internal(context, span,
            "proceed has no inner layer to initialize");
    bool is_init = core_string_eq(target, CORE_STRING_STATIC("__init"));
    if (is_init && inner && !n00bb_wrap_layer_declaration(unit, inner)
        && n00bb_callback_contract_for_type(tu_state(unit), inner)
        && !n00bb_type_has_constructor(unit, inner))
        return complete_proceed(context, visit, span, false);
    size_t forward_start = 0, forward_count = 0;
    if (is_init) {
        ir_annot_t *forwarded = ir_annot_get(&context->function->annots,
            CORE_STRING_STATIC("n00bb.wrap.forwarded"));
        if (forwarded && forwarded->kind == IR_ANNOT_INT) {
            uint64_t packed = (uint64_t)forwarded->i.mag;
            forward_start = (size_t)(packed >> 32);
            forward_count = (size_t)(packed & UINT64_C(0xffffffff));
        }
    }
    bool init_uncovered = is_init && !forward_count
        && constructor_proceed_leaves_required_params(visit->grammar,
                                                      tu_state(unit), inner);
    if (init_uncovered) {
        ir_lower_result_t failure = lower_report(context,
            N00B_DIAG_WRAP_CONSTRUCTOR_PROCEED_MISMATCH, span,
            N00B_TEXT_ERASING_ADDED_CONSTRUCTOR_ARGUMENTS, N00BB_NO_ARGS);
        ir_instr_t *nil = ir_lower_emit_instruction(context, IR_OP_NIL, span);
        if (nil && ir_lower_set_temp_dest(context, nil,
                CORE_STRING_STATIC("__n00bb_"), th_nil(types)))
            return (ir_lower_result_t){IR_LOWER_VALUE, nil->dest};
        return failure;
    }
    th_type *signature = th_resolve(context->function->type);
    th_type *ret = is_init
        ? n00bb_ir_builtin_type(context->module, CORE_STRING_STATIC("nil"))
        : ir_call_outcome_type(context->module, signature);
    size_t n_operands = is_init ? 1 + forward_count
                                : context->function->n_params;
    ir_value_t **operands = core_alloc_array(ir_value_t *,
                                             n_operands ? n_operands : 1);
    operands[0] = inner_obj;
    bool operands_ok = operands != nullptr;
    for (size_t p = 1; operands_ok && p < n_operands; p++) {
        uint32_t source = is_init ? (uint32_t)(forward_start + p - 1)
                                  : (uint32_t)p;
        operands[p] = ir_func_param_value(context->function, source);
        if (ir_func_parameter_is_optional(context->function, source)) {
            for (size_t d = 0; d < lower->default_params.len; d++) {
                n00bb_default_param_t *parameter = &lower->default_params.data[d];
                parse_sym_entry_t *symbol = parameter->symbol;
                if (!symbol || !context->function->params[source]
                    || !core_string_eq(symbol->name,
                                       context->function->params[source]->name))
                    continue;
                ir_value_t *resolved = ir_lower_bound_value(context, symbol);
                if (!resolved && parameter->local)
                    resolved = ir_local_value(context->function,
                                              parameter->local);
                if (resolved) operands[p] = resolved;
                break;
            }
        }
        operands_ok = operands[p] != nullptr;
    }
    ir_value_t *proceed_result = nullptr;
    ir_func_t *inner_init = nullptr;
    if (is_init && operands_ok && inner) {
        const n00bb_wrap_declaration_t *inner_wrapper =
            n00bb_wrap_layer_declaration(unit, inner);
        th_type *inner_inner = inner_wrapper
            ? n00bb_wrap_layer_inner(types, inner) : nullptr;
        const n00bb_wrap_clause_t *inner_clause = inner_wrapper && inner_inner
            ? find_init_clause(unit, inner_wrapper, inner_inner) : nullptr;
        inner_init = inner_clause
            ? n00bb_wrap_lower_init_clause(lower->lowerer, visit->grammar,
                  unit, lower->units, lower->ir_context, inner_wrapper,
                  inner_clause, inner)
            : nullptr;
    }
    bool presence_done = false;
    size_t operation_count = is_init ? forward_count
        : template_proceed && n_operands ? n_operands - 1 : 0;
    if ((is_init || template_proceed) && operands_ok && operation_count && ret) {
        size_t presence_positions[64];
        uint32_t presence_sources[64];
        size_t presence_count = 0;
        for (size_t k = 0; k < operation_count && presence_count < 64; k++) {
            uint32_t source = is_init ? (uint32_t)(forward_start + k)
                                      : (uint32_t)(k + 1);
            if (!ir_func_parameter_is_optional(context->function, source))
                continue;
            bool has_default = false;
            for (size_t d = 0; !has_default && d < lower->default_params.len;
                 d++) {
                n00bb_default_param_t *parameter =
                    &lower->default_params.data[d];
                has_default = parameter->symbol
                    && context->function->params[source]
                    && core_string_eq(parameter->symbol->name,
                                      context->function->params[source]->name);
            }
            if (has_default) continue;
            presence_positions[presence_count] = k + 1;
            presence_sources[presence_count] = source;
            presence_count++;
        }
        if (presence_count) {
            n00bb_tu_state_t *state = tu_state(unit);
            ir_func_t *target = is_init ? inner_init : template_proceed;
            th_type *call_signature = target
                ? th_resolve(target->type) : nullptr;
            if (!target && template_proceed) {
                target = template_proceed;
                call_signature = th_resolve(target->type);
            }
            if (!target) {
                parse_sym_entry_t *init_symbol = inner_op_symbol(state, inner,
                    CORE_STRING_STATIC("__init"));
                target = init_symbol
                    ? link_ir_function_for_symbol(state->link_analysis,
                                                  init_symbol)
                    : nullptr;
                call_signature = target
                    ? n00bb_wrap_close_inner_signature(types,
                          inner_op_signature(state, inner,
                                             CORE_STRING_STATIC("__init")),
                          inner)
                    : nullptr;
            }
            ir_block_t *join = target && call_signature
                ? n00bb_branch_block(context, lower, "wrap_proceed_join")
                : nullptr;
            ir_instr_t *phi = join && !is_init
                ? ir_instr_add(join, IR_OP_PHI) : nullptr;
            bool result_ok = is_init || (phi
                && ir_instr_set_fresh_dest(phi, "__n00bb_proceed", ret)
                && ir_annot_set(ir_module_ctx(context->module), &phi->annots,
                    (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.wrap.proceed"),
                                 .kind = IR_ANNOT_BOOL, .b = true}));
            presence_done = join && result_ok
                && wrap_proceed_presence(context, lower, target,
                                         call_signature, operands, n_operands,
                                         presence_positions, presence_sources,
                                         presence_count, 0, 0, ret, join, phi,
                                         span);
            if (presence_done && phi) proceed_result = phi->dest;
            if (join) {
                context->block = join;
                context->reachable = true;
            }
            if (!presence_done)
                return lower_internal(context, span,
                    "could not forward constructor arguments through proceed");
        }
    }
    if (is_init && !presence_done && inner_init && ret) {
        ir_value_t *callee = ir_func_address(inner_init->owner, inner_init);
        ir_instr_t *call = callee
            ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
        bool call_ok = call
            && ir_lower_set_temp_dest(context, call,
                   CORE_STRING_STATIC("__n00bb_"), ret)
            && ir_instr_operand_value(call, callee);
        for (size_t p = 0; call_ok && p < n_operands; p++)
            call_ok = ir_instr_operand_value(call, operands[p]);
        call_ok = call_ok
            && ir_instr_set_call_signature(call, inner_init->type)
            && n00bb_bind_call_target(context->function, call, inner_init,
                                      true);
        if (call_ok) proceed_result = call->dest;
    }
    if (!presence_done && !proceed_result && ret && operands_ok) {
        n00bb_callback_contract_t *callback = !is_init
            && core_string_eq(target, CORE_STRING_STATIC("__call"))
            && !n00bb_wrap_layer_declaration(unit, inner)
            ? n00bb_callback_contract_for_type(tu_state(unit), inner) : nullptr;
        if (callback && !callback->custom_call)
            proceed_result = wrap_callback_proceed(context, visit, callback,
                inner, operands, n_operands, ret, span);
        else if (callback && callback->call_hook) {
            ir_func_t *target_function = link_ir_function_for_symbol(
                tu_state(unit)->link_analysis, callback->call_hook);
            const th_param *receiver = target_function
                ? th_func_param(th_resolve(target_function->type), 0) : nullptr;
            ir_value_t **direct = core_alloc_array(ir_value_t *, n_operands);
            if (direct) memcpy(direct, operands,
                               n_operands * sizeof(*direct));
            if (direct && receiver && th_mode_by_reference(receiver->mode))
                direct[0] = wrap_inner_reference(context, self, inner, span);
            ir_instr_t *call = target_function && direct && direct[0]
                ? wrap_proceed_call(context, target_function,
                    target_function->type, direct, n_operands, nullptr, 0, 0,
                    ret, span) : nullptr;
            core_free(direct);
            proceed_result = call ? call->dest : nullptr;
        }
        else if (template_proceed)
            proceed_result = wrap_template_proceed_call(context,
                template_proceed, operands, n_operands, ret, span);
        else {
            const n00bb_wrap_declaration_t *nested =
                n00bb_wrap_layer_declaration(unit, inner);
            ir_func_t *nested_target = nullptr;
            if (nested && core_string_eq(target,
                    CORE_STRING_STATIC("__init")))
                nested_target = wrap_lower_nested_init(lower->lowerer,
                    visit->grammar, unit, lower->units, lower->ir_context,
                    nested, inner);
            if (nested && !nested_target)
                nested_target = n00bb_wrap_inner_method(
                    tu_state(unit)->link_analysis, inner, target);
            if (nested_target) {
                ir_instr_t *call = wrap_proceed_call(context, nested_target,
                    nested_target->type, operands, n_operands, nullptr, 0, 0,
                    ret, span);
                proceed_result = call ? call->dest : nullptr;
            }
            else {
                proceed_result = n00bb_dispatch(context, target, operands,
                                                n_operands, ret, span);
                if (proceed_result && proceed_result->def
                    && !ir_annot_set(ir_module_ctx(context->module),
                        &proceed_result->def->annots,
                        (ir_annot_t){
                            .key = CORE_STRING_STATIC("n00bb.wrap.proceed-call"),
                            .kind = IR_ANNOT_BOOL, .b = true}))
                    proceed_result = nullptr;
            }
        }
    }
    core_free(operands);
    if (!presence_done && !proceed_result)
        return lower_internal(context, span,
            "could not lower proceed to the next layer");
    if (!is_init) {
        ir_value_t *success = proceed_result;
        if (ir_type_is_call_outcome(ret)
            && !n00bb_unwrap_call_outcome(context, visit, proceed_result,
                                          span, &success, false))
            return (ir_lower_result_t){.status = IR_LOWER_FAILED};
        n00bb_lower_context_t *lower_data = context->user;
        parse_sym_entry_t *result_symbol = lower_data
                && lower_data->function_symbol
            ? parse_sym_binding(lower_data->function_symbol, N00BB_RESULT_KEY)
            : nullptr;
        ir_local_t *result_local = result_symbol
            ? ir_lower_bound_local(context, result_symbol) : nullptr;
        size_t result_write_at = context->block->n_instrs;
        if (success && result_local
            && !n00bb_emit_local_write(context, result_local, success, span))
            return lower_internal(context, span,
                "could not store proceed's result");
        if (success && result_local)
            for (uint32_t i = result_write_at; i < context->block->n_instrs;
                 i++) {
                ir_instr_t *in = context->block->instrs[i];
                if (writes_local(in, result_local))
                    ir_annot_set(ir_module_ctx(context->module), &in->annots,
                        (ir_annot_t){.key = CORE_STRING_STATIC(
                            "n00bb.wrap.proceed-result"),
                                     .kind = IR_ANNOT_BOOL, .b = true});
            }
    }
    return complete_proceed(context, visit, span, false);
}
