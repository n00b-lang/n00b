#include "lower_internal.h"
#include "static_eval_internal.h"
#include "native_dependencies.h"

static void
collect_dynamic_sym_declarations(parse_grammar_t *grammar,
                                 n00bb_tu_state_t *state, parse_tree_t *node,
                                 core_list_t(n00bb_tree_ptr_t) *roots);
static void
collect_dynamic_global_initializers(parse_grammar_t *grammar,
                                    core_translation_unit_t *unit,
                                    parse_tree_t *node,
                                    core_list_t(n00bb_tree_ptr_t) *roots);
static bool
collect_one_module_initializer_root(parse_grammar_t *grammar,
                                    core_translation_unit_t *unit,
                                    parse_tree_t *statement,
                                    core_list_t(n00bb_tree_ptr_t) *roots);
static bool
collect_module_initializer_roots(parse_grammar_t *grammar,
                                 core_translation_unit_t *unit,
                                 core_list_t(n00bb_tree_ptr_t) *roots);
static ir_func_t *
add_module_initializer(ir_ctx_t *ir_context, core_translation_unit_t *unit,
                       core_string_t name);
static bool
lower_initializer_body(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                       core_translation_unit_t *unit,
                       core_list_t(core_translation_unit_ptr_t) *units,
                       ir_ctx_t *ir_context, ir_func_t *function,
                       core_list_t(n00bb_tree_ptr_t) *roots);
static bool
lower_module_initializer(ir_lowerer_t *lowerer,
                         parse_grammar_t *grammar,
                         core_translation_unit_t *unit,
                         core_list_t(core_translation_unit_ptr_t) *units,
                         ir_ctx_t *ir_context);

static bool
collect_phase_reachable_function(ir_func_t *function, void *raw);
static ir_func_t *
reachable_function_body(ir_func_t *function, void *raw);
static bool
walk_reachable_functions(const n00bb_link_analysis_t *analysis,
                         core_list_t(n00bb_ir_func_ptr_t) *roots,
                         core_list_t(n00bb_ir_func_ptr_t) *reachable,
                         core_list_t(n00bb_ir_func_ptr_t) *cached);
static bool
function_has_body(ir_func_t *function);
static void
suggest_program_function(core_diagnostics_t *diagnostics, core_string_t name,
    core_list_t(core_translation_unit_ptr_t) *initializer_order);
static bool
polymorphic_backup_lowerable(ir_module_t *module, ir_func_t *function);
static bool
attach_cached_initializers(n00bb_link_analysis_t *analysis,
                           core_translation_unit_t *unit,
                           ir_ctx_t *ir_context);
static bool
build_emitted_functions(n00bb_link_analysis_t *analysis);
static void
collect_dynamic_implementations(n00bb_link_analysis_t *analysis,
    const core_list_t(n00bb_ir_func_ptr_t) *functions,
    core_list_t(n00bb_ir_func_ptr_t) *roots, core_dict_t *processed);

static ir_global_t *
declared_global(parse_grammar_t *grammar, n00bb_tu_state_t *state,
                parse_tree_t *node, parse_sym_entry_t **symbol)
{
    *symbol = nt_is(grammar, node, CORE_STRING_STATIC("sym-decl"))
            && child_nt(grammar, node, CORE_STRING_STATIC("expression"))
            && state && state->ir_module
        ? parse_tree_sym(node) : nullptr;
    return *symbol ? link_ir_global_for_symbol(state->link_analysis, *symbol)
                   : nullptr;
}

bool
n00bb_static_declaration(parse_grammar_t *grammar, n00bb_tu_state_t *state,
                         parse_tree_t *node)
{
    parse_sym_entry_t *symbol = nullptr;
    ir_global_t *global = declared_global(grammar, state, node, &symbol);
    return global && global->has_static_initializer
        && global->static_initializer
        && global->static_initializer->kind != IR_GLOBAL_INIT_PHASE_RESULT
        && symbol->mutability == PARSE_SYM_MUTABLE
        && !symbol->is_thread_local;
}

static void
collect_dynamic_sym_declarations(parse_grammar_t *grammar,
                                 n00bb_tu_state_t *state, parse_tree_t *node,
                                 core_list_t(n00bb_tree_ptr_t) *roots)
{
    if (nt_is(grammar, node, CORE_STRING_STATIC("sym-decl"))) {
        parse_sym_entry_t *symbol = nullptr;
        ir_global_t *global = declared_global(grammar, state, node, &symbol);
        parse_sym_entry_t *declared = !global && state && state->ir_module
            ? parse_tree_sym(node) : nullptr;
        ir_global_t *sized = declared
            && declared->mutability != PARSE_SYM_CONST
            ? link_ir_global_for_symbol(state->link_analysis, declared)
            : nullptr;
        if ((global && (!global->has_static_initializer
                        || n00bb_static_declaration(grammar, state, node)))
            || n00bb_global_needs_runtime_array(sized))
            core_list_push(*roots, node);
        return;
    }
    if (!nt_is(grammar, node, CORE_STRING_STATIC("sym-decl-list"))) return;
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        parse_tree_t *child = core_tree_child(node, i);
        if (nt_is(grammar, child, CORE_STRING_STATIC("sym-decl"))
            || nt_is(grammar, child, CORE_STRING_STATIC("sym-decl-list")))
            collect_dynamic_sym_declarations(grammar, state, child, roots);
    }
}

static void
collect_dynamic_global_initializers(parse_grammar_t *grammar,
                                    core_translation_unit_t *unit,
                                    parse_tree_t *node,
                                    core_list_t(n00bb_tree_ptr_t) *roots)
{
    if (!nt_is(grammar, node, CORE_STRING_STATIC("variable-decl"))) return;
    if (child_nt(grammar, node, CORE_STRING_STATIC("binding-pattern"))) {
        core_list_push(*roots, node);
        return;
    }
    parse_tree_t *list = child_nt(grammar, node, CORE_STRING_STATIC("sym-decl-list"));
    collect_dynamic_sym_declarations(grammar, tu_state(unit), list, roots);
}

static bool
collect_one_module_initializer_root(parse_grammar_t *grammar,
                                    core_translation_unit_t *unit,
                                    parse_tree_t *statement,
                                    core_list_t(n00bb_tree_ptr_t) *roots)
{
    if (!statement || module_initializer_declaration(grammar, statement))
        return true;
    if (nt_is(grammar, statement, CORE_STRING_STATIC("variable-decl"))) {
        collect_dynamic_global_initializers(grammar, unit, statement, roots);
        return true;
    }
    core_list_push(*roots, statement);
    return true;
}

static bool
collect_module_initializer_roots(parse_grammar_t *grammar,
                                 core_translation_unit_t *unit,
                                 core_list_t(n00bb_tree_ptr_t) *roots)
{
    n00bb_tu_state_t *state = tu_state(unit);
    if (!state) return false;
    for (size_t i = 0; i < state->module_top_level_statements.len; i++)
        if (!collect_one_module_initializer_root(grammar, unit,
                state->module_top_level_statements.data[i], roots))
            return false;
    return true;
}

static ir_func_t *
add_module_initializer(ir_ctx_t *ir_context, core_translation_unit_t *unit,
                       core_string_t name)
{
    n00bb_tu_state_t *state = tu_state(unit);
    ir_module_t *module = unit_module(state);
    if (!module) return nullptr;
    if (ir_func_find(module, name)) {
        n00bb_internal_error(core_translation_unit_diagnostics(unit), unit,
            (core_diag_location_t){0}, "creating module initializers",
            "a declaration already uses the initializer name `%.*s`",
            (int)name.u8_bytes, name.data);
        return nullptr;
    }
    th_type *nil_type = n00bb_ir_builtin_type(module, CORE_STRING_STATIC("nil"));
    th_type *type = nil_type
        ? th_func_with_error(state->types, nil_type, nil_type,
                             nullptr, 0, nullptr, nullptr, 0)
        : nullptr;
    ir_func_t *function = type
        ? ir_func_add(module, name, type, state->interface_module
            ? IR_LINK_EXTERN : IR_LINK_INTERNAL) : nullptr;
    bool annotated = function
        && ir_func_set_initializer(ir_context, function, true);
    return annotated ? function : nullptr;
}

static bool
lower_initializer_body(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                       core_translation_unit_t *unit,
                       core_list_t(core_translation_unit_ptr_t) *units,
                       ir_ctx_t *ir_context, ir_func_t *function,
                       core_list_t(n00bb_tree_ptr_t) *roots)
{
    parse_tree_t *tree = n00bb_tu_parsed_tree(tu_state(unit));
    parse_sym_entry_t symbol = {
        .name = function->name,
        .kind = PARSE_SYM_FUNCTION,
        .type = function->type,
    };
    core_list_t(parse_sym_entry_ptr_t) parameters =
        core_list_new(parse_sym_entry_ptr_t);
    bool ok = tree && lower_ir_body(lowerer, grammar, unit, &symbol,
        tree, function, &parameters, roots, nullptr,
        false, ir_context, units, nullptr, nullptr);
    core_list_free(parameters);
    return ok;
}

bool
n00bb_const_initializer(const ir_func_t *function)
{
    return function && core_string_starts_with(function->name,
        CORE_STRING_STATIC(N00BB_CONST_INIT_NAME));
}

static bool
declares_const(parse_tree_t *node)
{
    parse_sym_entry_t *symbol = node ? parse_tree_sym(node) : nullptr;
    if (symbol && symbol->decl_node == node)
        return symbol->mutability == PARSE_SYM_CONST;
    for (size_t i = 0; node && !core_tree_is_leaf(node)
         && i < core_tree_num_children(node); i++)
        if (declares_const(core_tree_child(node, i))) return true;
    return false;
}

static bool
const_root(parse_grammar_t *grammar, parse_tree_t *root)
{
    parse_sym_entry_t *symbol = nt_is(grammar, root,
                                      CORE_STRING_STATIC("sym-decl"))
        ? parse_tree_sym(root) : nullptr;
    if (symbol) return symbol->mutability == PARSE_SYM_CONST;
    return nt_is(grammar, root, CORE_STRING_STATIC("variable-decl"))
        && declares_const(child_nt(grammar, root,
                                   CORE_STRING_STATIC("binding-pattern")));
}

static parse_tree_t *
static_literal_declaration(parse_grammar_t *grammar, parse_tree_t *node)
{
    if (nt_is(grammar, node, CORE_STRING_STATIC("sym-decl"))) {
        parse_sym_entry_t *symbol = parse_tree_sym(node);
        return symbol && (symbol->is_thread_local
            || symbol->mutability == PARSE_SYM_IMMUTABLE) ? node : nullptr;
    }
    for (size_t i = 0; node && !core_tree_is_leaf(node)
         && i < core_tree_num_children(node); i++) {
        parse_tree_t *found = static_literal_declaration(grammar,
            core_tree_child(node, i));
        if (found) return found;
    }
    return nullptr;
}

static bool
literal_global_root(parse_grammar_t *grammar, n00bb_tu_state_t *state,
                    parse_tree_t *root)
{
    if (!nt_is(grammar, root, CORE_STRING_STATIC("variable-decl"))
        && !nt_is(grammar, root, CORE_STRING_STATIC("sym-decl"))) return false;
    parse_tree_t *declaration = static_literal_declaration(grammar, root);
    parse_tree_t *initializer = declaration
        ? child_nt(grammar, declaration, CORE_STRING_STATIC("expression"))
        : nullptr;
    n00bb_static_value_t value = {0};
    parse_sym_entry_t *symbol = parse_tree_sym(declaration);
    if (initializer && n00bb_trivial_static_value(grammar, state,
                                                   initializer, &value))
        return (symbol && symbol->is_thread_local)
            || value.kind == N00BB_STATIC_VALUE_SEQUENCE;
    if (!symbol || !symbol->is_thread_local) return false;
    parse_tree_t *node = initializer;
    while (node && !core_tree_is_leaf(node)
           && core_tree_num_children(node) == 1)
        node = core_tree_child(node, 0);
    return node && (nt_is(grammar, node, CORE_STRING_STATIC("dict-or-set-lit"))
        || nt_is(grammar, node, CORE_STRING_STATIC("list-lit"))
        || (nt_is(grammar, node, CORE_STRING_STATIC("tuple-or-paren"))
            && child_nt(grammar, node, CORE_STRING_STATIC("named-field-list"))));
}


static bool
lower_module_initializer(ir_lowerer_t *lowerer,
                         parse_grammar_t *grammar,
                         core_translation_unit_t *unit,
                         core_list_t(core_translation_unit_ptr_t) *units,
                         ir_ctx_t *ir_context)
{
    n00bb_tu_state_t *state = tu_state(unit);
    if (!n00bb_tu_parsed_tree(state)) return false;
    ir_func_t *function = add_module_initializer(ir_context, unit,
        CORE_STRING_STATIC(N00BB_MODULE_INIT_NAME));
    if (!function) return false;
    if (state->interface_module) return true;
    core_list_t(n00bb_tree_ptr_t) roots = core_list_new(n00bb_tree_ptr_t);
    core_dict_t deferred;
    core_dict_init(&deferred, nullptr, nullptr);
    bool ok = collect_module_initializer_roots(grammar, unit, &roots);
    for (size_t i = 0; ok && i < roots.len; i++) {
        if (!const_root(grammar, roots.data[i])
            && !literal_global_root(grammar, state, roots.data[i])) continue;
        char buffer[64];
        core_string_t name = n00bb_format_name(buffer, sizeof(buffer),
            "%s.%zu", N00BB_CONST_INIT_NAME, i);
        ir_func_t *constant = add_module_initializer(ir_context, unit, name);
        core_list_t(n00bb_tree_ptr_t) single = core_list_new(n00bb_tree_ptr_t);
        core_list_push(single, roots.data[i]);
        ok = constant && ir_func_set_initializer(ir_context, constant, false)
            && lower_initializer_body(lowerer, grammar, unit, units,
                                      ir_context, constant, &single);
        core_list_free(single);
        if (ok) core_dict_put(&deferred, roots.data[i], constant);
    }
    state->deferred_consts = &deferred;
    ok = ok && lower_initializer_body(lowerer, grammar, unit, units,
                                      ir_context, function, &roots);
    state->deferred_consts = nullptr;
    core_dict_free(&deferred);
    for (size_t i = 0; ok && i < state->hoisted_literals.len; i++) {
        char buffer[64];
        core_string_t name = n00bb_format_name(buffer, sizeof(buffer),
            "%s.literal.%zu", N00BB_CONST_INIT_NAME, i);
        ir_func_t *initializer = add_module_initializer(ir_context, unit, name);
        core_list_t(n00bb_tree_ptr_t) single = core_list_new(n00bb_tree_ptr_t);
        core_list_push(single, state->hoisted_literals.data[i].node);
        ok = initializer && ir_func_set_initializer(ir_context, initializer,
                                                    false)
            && lower_initializer_body(lowerer, grammar, unit, units,
                                      ir_context, initializer, &single);
        core_list_free(single);
    }
    core_list_free(roots);
    return ok;
}


static bool
collect_phase_reachable_function(ir_func_t *function, void *raw)
{
    reachable_collection_t *collection = raw;
    if (!collection->cached
        || !n00bb_cache_owns(collection->cache, function->owner))
        core_list_push(*collection->functions, function);
    else if (collection->cached && function->n_blocks)
        core_list_push(*collection->cached, function);
    return true;
}

static ir_func_t *
reachable_function_body(ir_func_t *function, void *raw)
{
    (void)raw;
    return n00bb_cached_body(function);
}

static bool
walk_reachable_functions(const n00bb_link_analysis_t *analysis,
                         core_list_t(n00bb_ir_func_ptr_t) *roots,
                         core_list_t(n00bb_ir_func_ptr_t) *reachable,
                         core_list_t(n00bb_ir_func_ptr_t) *cached)
{
    reachable->len = 0;
    if (cached) cached->len = 0;
    reachable_collection_t collection = {reachable, cached, analysis->cache};
    return ir_walk_reachable_functions(roots->data, roots->len,
        collect_phase_reachable_function, reachable_function_body,
        &collection);
}

static bool
function_has_body(ir_func_t *function)
{
    return function->n_blocks
        || ir_annot_get(&function->annots, CORE_STRING_STATIC("n00bb.cached_body"));
}

static ir_module_t *
ordered_module(core_list_t(core_translation_unit_ptr_t) *order, size_t i,
               core_string_t *name)
{
    ir_module_t *module = unit_module(tu_state(order->data[i]));
    *name = module ? ir_module_name(module) : (core_string_t){};
    return module;
}

static void
suggest_program_function(core_diagnostics_t *diagnostics, core_string_t name,
    core_list_t(core_translation_unit_ptr_t) *initializer_order)
{
    size_t dot = name.u8_bytes;
    while (dot > 0 && name.data[dot - 1] != '.') dot--;
    core_string_t wanted_module = dot ? core_string_slice(name, 0, dot - 1)
                                      : (core_string_t){};
    bool module_known = false;
    for (size_t i = 0; i < initializer_order->len && wanted_module.u8_bytes;
         i++) {
        ir_module_t *module = unit_module(tu_state(initializer_order->data[i]));
        module_known |= module
            && core_string_eq(ir_module_name(module), wanted_module);
    }
    core_list_t(core_string_t) candidates = core_list_new(core_string_t);
    for (size_t i = 0; i < initializer_order->len; i++) {
        core_string_t module_name;
        ir_module_t *module = ordered_module(initializer_order, i,
                                             &module_name);
        if (!module_name.u8_bytes
            || (module_known && !core_string_eq(module_name, wanted_module)))
            continue;
        for (size_t j = 0; j < ir_func_count(module); j++) {
            ir_func_t *function = ir_func_at(module, j);
            if (!function || !function_has_body(function)
                || core_string_find_byte(function->name, '$') >= 0
                || core_string_starts_with(function->name,
                                           CORE_STRING_STATIC("__")))
                continue;
            core_buffer_t *qualified = core_buffer_empty();
            if (!module_known) {
                core_buffer_append_string(qualified, module_name);
                core_buffer_puts(qualified, ".");
            }
            core_buffer_append_string(qualified, function->name);
            core_list_push(candidates, core_buffer_take_string(qualified));
        }
    }
    core_string_t compared = module_known
        ? core_string_slice(name, dot, name.u8_bytes - dot) : name;
    n00bb_diag_did_you_mean(diagnostics, compared, candidates.data,
                            candidates.len);
    for (size_t i = 0; i < candidates.len; i++)
        core_free(candidates.data[i].data);
    core_list_free(candidates);
}

static bool
collect_program_roots(
    n00bb_link_analysis_t *analysis,
    core_list_t(core_translation_unit_ptr_t) *initializer_order,
    core_diagnostics_t *diagnostics,
    core_list_t(n00bb_ir_func_ptr_t) *out)
{
    core_list_t(n00bb_ir_func_ptr_t) roots =
        core_list_new(n00bb_ir_func_ptr_t);
    for (size_t i = 0; i < initializer_order->len; i++) {
        ir_module_t *module = unit_module(
            tu_state(initializer_order->data[i]));
        ir_func_t *initializer = module ? ir_func_find(module,
            CORE_STRING_STATIC(N00BB_MODULE_INIT_NAME)) : nullptr;
        if (initializer) core_list_push(roots, initializer);
    }
    n00bb_static_eval_function_roots(analysis, &roots);
    for (size_t i = 0; i < initializer_order->len; i++) {
        core_string_t module_name;
        ir_module_t *module = ordered_module(initializer_order, i,
                                             &module_name);
        if (!module_name.data) continue;
        for (size_t j = 0; j < ir_func_count(module); j++) {
            ir_func_t *function = ir_func_at(module, j);
            if (!function || !function_has_body(function)
                || !th_is_closed(ir_module_types(module), function->type))
                continue;
            if (core_string_eq(function->name,
                               CORE_STRING_STATIC("__finalize"))
                || core_string_starts_with(function->name,
                                           CORE_STRING_STATIC("__finalize#")))
                core_list_push(roots, function);
        }
        size_t prefix = module_name.u8_bytes;
        size_t cursor = 0;
        const n00bb_runtime_native_root_t *native;
        while ((native = n00bb_native_root_in_module(module_name,
                                                     &cursor))) {
            if (native->late && !analysis->closed_world) continue;
            ir_func_t *function = ir_func_find(module,
                n00bb_native_root_function(native, prefix));
            if (function && function_has_body(function))
                core_list_push(roots, function);
        }
    }
    for (size_t r = 0; r < analysis->native_root_count; r++) {
        bool found = false;
        for (size_t i = 0; i < initializer_order->len && !found; i++) {
            core_string_t owner;
            ir_module_t *module = ordered_module(initializer_order, i,
                                                 &owner);
            if (!owner.data) continue;
            for (size_t j = 0; j < ir_func_count(module); j++) {
                ir_func_t *function = ir_func_at(module, j);
                if (!function || !function_has_body(function)
                    || !native_root_matches(analysis->native_roots[r],
                        owner, function->name))
                    continue;
                core_list_push(roots, function);
                found = true;
                break;
            }
        }
        if (!found) {
            n00bb_report(diagnostics, nullptr, N00B_DIAG_NATIVE_ROOT_MISSING,
                (core_diag_location_t){0}, N00B_TEXT_NATIVE_ROOT_NAMES_BUT_THE,
                N00BB_ARGS(ARG_TEXT(analysis->native_roots[r])));
            suggest_program_function(diagnostics, analysis->native_roots[r],
                                     initializer_order);
            core_list_free(roots);
            return false;
        }
    }
    for (size_t r = 0; r < n00bb_native_root_registered_count(); r++) {
        core_string_t name = core_string_from_cstr(
            n00bb_native_root_registered_at(r)->qualified_name);
        bool found = false;
        for (size_t i = 0; i < initializer_order->len && !found; i++) {
            core_string_t module_name;
            ir_module_t *module = ordered_module(initializer_order, i,
                                                 &module_name);
            size_t prefix = module_name.u8_bytes;
            ir_func_t *function = prefix
                && core_string_starts_with(name, module_name)
                && name.u8_bytes > prefix && name.data[prefix] == '.'
                ? ir_func_find(module, core_string_slice(name, prefix + 1,
                    name.u8_bytes - prefix - 1)) : nullptr;
            found = function && function_has_body(function);
        }
        if (!found) {
            n00bb_report(diagnostics, nullptr,
                N00B_DIAG_PROVIDED_FUNCTION_MISSING, (core_diag_location_t){0},
                N00B_TEXT_AN_FFI_BINDING_PROVIDES_BUT,
                N00BB_ARGS(ARG_TEXT(name)));
            suggest_program_function(diagnostics, name, initializer_order);
            core_free(name.data);
            core_list_free(roots);
            return false;
        }
        core_free(name.data);
    }
    *out = roots;
    return true;
}

bool
build_reachable_functions(
    n00bb_link_analysis_t *analysis,
    core_list_t(core_translation_unit_ptr_t) *initializer_order,
    core_diagnostics_t *diagnostics)
{
    core_list_t(n00bb_ir_func_ptr_t) roots = {0};
    if (!collect_program_roots(analysis, initializer_order, diagnostics,
                               &roots)) return false;
    bool ok = walk_reachable_functions(analysis, &roots,
                                       &analysis->reachable_functions,
                                       nullptr);
    core_list_free(roots);
    return ok && build_emitted_functions(analysis);
}

static void collect_emission_roots(n00bb_link_analysis_t *analysis,
                                   core_list_t(n00bb_ir_func_ptr_t) *roots,
                                   bool generated_whole);

bool
n00bb_boxed_signature_position(ir_module_t *module, th_type *type)
{
    th_ctx *types = ir_module_types(module);
    th_type *resolved = th_resolve(type);
    th_kind kind = th_kind_of(resolved);
    if (kind == TH_VAR || kind == TH_TRAIT || kind == TH_SUM) return true;
    if (th_is_closed(types, resolved)) return false;
    if (kind == TH_SEQUENCE || kind == TH_INDIRECTION || kind == TH_RECORD)
        return true;
    bool variant = false;
    if (kind == TH_NAMED && th_named_info(resolved, nullptr, &variant,
                                          nullptr) && variant)
        return true;
    if (th_builtin_kind_of(resolved) == TH_BUILTIN_TUPLE) return true;
    th_type *definition = kind == TH_NAMED
        ? ir_type_definition(module, resolved) : nullptr;
    return definition && (th_kind_of(definition) == TH_RECORD
                          || th_kind_of(definition) == TH_INDIRECTION);
}

static bool
polymorphic_backup_lowerable(ir_module_t *module, ir_func_t *function)
{
    th_ctx *types = ir_module_types(module);
    th_type **variables = nullptr;
    size_t count = th_free_vars(types, function->type, &variables);
    th_type *result = th_func_ret(function->type);
    for (size_t v = 0; v < count; v++) {
        bool recovered = result
            && n00bb_boxed_signature_position(module, result)
            && th_occurs(types, variables[v], result);
        for (size_t p = 0; !recovered && p < th_func_nparams(function->type);
             p++) {
            const th_param *parameter = th_func_param(function->type, p);
            recovered = parameter && parameter->type
                && n00bb_boxed_signature_position(module, parameter->type)
                && th_occurs(types, variables[v], parameter->type);
        }
        if (!recovered) return false;
    }
    return true;
}

static bool
native_function_already_emitted(const n00bb_link_analysis_t *analysis,
                                ir_func_t *function)
{
    for (size_t i = 0; i < analysis->emitted_functions.len
         + analysis->cached_functions.len; i++) {
        ir_func_t *present = i < analysis->emitted_functions.len
            ? analysis->emitted_functions.data[i]
            : analysis->cached_functions.data[
                i - analysis->emitted_functions.len];
        if (present == function
            || reachable_function_body(present, nullptr) == function)
            return true;
    }
    return false;
}

static void
collect_cached_source_roots(n00bb_link_analysis_t *analysis,
                            core_translation_unit_t *unit,
                            ir_module_t *module,
                            core_list_t(n00bb_ir_func_ptr_t) *roots)
{
    n00bb_tu_state_t *state = tu_state(unit);
    if (!state || state->interface_module || !analysis->cache
        || (state->link && unit == core_link_unit_root(state->link, 0)))
        return;
    n00bb_cache_module_object_t cached = {0};
    if (!n00bb_cache_module_object(analysis->cache, unit->module.identifier,
                                   &cached)) return;
    core_string_t prefix = unit->module.identifier;
    core_list_t(core_string_t) definitions =
        n00bb_native_dependencies_definitions(cached.dependencies,
                                              cached.dependencies_bytes);
    for (size_t i = 0; i < definitions.len; i++) {
        core_string_t symbol = definitions.data[i];
        if (symbol.u8_bytes <= prefix.u8_bytes
            || !core_string_starts_with(symbol, prefix)
            || symbol.data[prefix.u8_bytes] != '.') continue;
        core_string_t name = core_string_slice(symbol, prefix.u8_bytes + 1,
            symbol.u8_bytes - prefix.u8_bytes - 1);
        ir_func_t *function = ir_func_find(module, name);
        ir_func_t *body = function
            ? reachable_function_body(function, nullptr) : nullptr;
        if (body && body->n_blocks
            && native_function_already_emitted(analysis, body))
            core_list_push(*roots, body);
    }
    for (size_t i = 0; i < definitions.len; i++)
        core_free(definitions.data[i].data);
    core_list_free(definitions);
}

static void
collect_emission_roots(n00bb_link_analysis_t *analysis,
                       core_list_t(n00bb_ir_func_ptr_t) *roots,
                       bool generated_whole)
{
    for (size_t i = 0; i < analysis->specializations.len; i++)
        core_list_push(*roots, analysis->specializations.data[i].instance);
    for (size_t i = 0; i < analysis->boxed_functions.len; i++)
        core_list_push(*roots, analysis->boxed_functions.data[i]);
    for (size_t i = 0; i < analysis->boxed_hooks.addresses.len; i++)
        core_list_push(*roots,
            analysis->boxed_hooks.addresses.data[i].function);
    for (size_t i = 0; i < analysis->boxed_hooks.mutable_addresses.len; i++)
        core_list_push(*roots,
            analysis->boxed_hooks.mutable_addresses.data[i].function);
    for (size_t i = 0; i < analysis->units.len; i++) {
        core_translation_unit_t *unit = analysis->units.data[i];
        n00bb_tu_state_t *state = tu_state(unit);
        bool generated = n00bb_generated_source(
            core_source_file_path(&unit->source));
        bool root = state && state->link && !state->initializer_excluded
            && unit == core_link_unit_root(state->link, 0);
        ir_module_t *module = analysis->final_program_emission
                && state && state->interface_module
            ? interface_body_module(analysis, unit->module.identifier)
            : unit_module(state);
        if (analysis->final_program_emission) {
            collect_cached_source_roots(analysis, unit, module, roots);
            core_string_t module_name = unit->module.identifier;
            size_t cursor = 0;
            const n00bb_runtime_native_root_t *native;
            while ((native = n00bb_native_root_in_module(module_name,
                                                         &cursor))) {
                if (!native->late) continue;
                ir_func_t *declared = ir_func_find(module,
                    n00bb_native_root_function(native, module_name.u8_bytes));
                ir_func_t *body = declared
                    ? reachable_function_body(declared, nullptr) : nullptr;
                if (body && body->n_blocks) core_list_push(*roots, body);
            }
        }
        for (size_t j = 0; module && j < ir_func_count(module); j++) {
            ir_func_t *declared = ir_func_at(module, j);
            ir_func_t *function = declared ? n00bb_cached_body(declared)
                                           : nullptr;
            ir_annot_t *value_method = function ? ir_annot_get(
                &function->annots,
                CORE_STRING_STATIC("n00bb.generated-value-method")) : nullptr;
            if (!value_method && declared)
                value_method = ir_annot_get(&declared->annots,
                    CORE_STRING_STATIC("n00bb.generated-value-method"));
            if (function && function->n_blocks && value_method
                && th_is_closed(ir_module_types(function->owner),
                                function->type))
                core_list_push(*roots, function);
            else if (function && function->n_blocks && value_method
                && (core_string_starts_with(function->name,
                       CORE_STRING_STATIC("__n00bb_dispatch_"))
                    || analysis->final_program_emission)
                && (!analysis->final_program_emission
                    || native_function_already_emitted(analysis, function))
                && polymorphic_backup_lowerable(function->owner, function))
                core_list_push(*roots, function);
        }
        if (root || (generated && !generated_whole)) continue;
        if (analysis->final_program_emission) continue;
        for (size_t j = 0; module && j < ir_func_count(module); j++) {
            ir_func_t *function = ir_func_at(module, j);
            ir_func_t *body = function ? n00bb_cached_body(function) : nullptr;
            if (n00bb_const_initializer(function)
                || n00bb_const_initializer(body)) continue;
            bool wrap_template = body && ir_annot_get(&body->annots,
                CORE_STRING_STATIC("n00bb.wrap.template"));
            if (body && body->n_blocks && !wrap_template
                && (th_is_closed(ir_module_types(body->owner), body->type)
                    || (!analysis->closed_world
                        && polymorphic_backup_lowerable(body->owner, body))))
                core_list_push(*roots, body);
        }
    }
}

static void
collect_dynamic_implementations(n00bb_link_analysis_t *analysis,
    const core_list_t(n00bb_ir_func_ptr_t) *functions,
    core_list_t(n00bb_ir_func_ptr_t) *roots, core_dict_t *processed)
{
    for (size_t f = 0; f < functions->len; f++) {
        ir_func_t *declared = functions->data[f];
        ir_func_t *function = reachable_function_body(declared, nullptr);
        for (uint32_t b = 0; function && b < function->n_blocks; b++) {
            ir_block_t *block = function->blocks[b];
            for (uint32_t n = 0; block && n < block->n_instrs; n++) {
                ir_instr_t *selection = block->instrs[n];
                ir_value_t *requirement = selection
                    && selection->op == IR_OP_TRAIT_METHOD
                    && selection->n_operands >= 4
                    ? ir_operand_value(&selection->operands[3]) : nullptr;
                ir_func_t *key = requirement
                    && requirement->kind == IR_VAL_FUNC
                    ? requirement->owner : nullptr;
                if (!key || core_dict_contains(processed, key)) continue;
                core_dict_put(processed, key, key);
                core_list_t(n00bb_ir_func_ptr_t) *targets =
                    n00bb_trait_implementations(analysis,
                        selection->operands[0].name,
                        selection->operands[1].name);
                for (size_t i = 0; targets && i < targets->len; i++)
                    core_list_push(*roots, targets->data[i]);
                if (targets) {
                    core_list_free(*targets);
                    core_free(targets);
                }
            }
        }
    }
}

static bool
build_emitted_functions(n00bb_link_analysis_t *analysis)
{
    core_list_t(n00bb_ir_func_ptr_t) roots =
        core_list_new(n00bb_ir_func_ptr_t);
    for (size_t i = 0; i < analysis->reachable_functions.len; i++)
        core_list_push(roots, analysis->reachable_functions.data[i]);
    collect_emission_roots(analysis, &roots, true);
    core_dict_t processed;
    core_dict_init(&processed, nullptr, nullptr);
    bool ok = true;
    bool again = true;
    while (ok && again) {
        ok = walk_reachable_functions(analysis, &roots,
                                       &analysis->emitted_functions,
                                       &analysis->cached_functions);
        size_t before = roots.len;
        if (ok) collect_dynamic_implementations(analysis,
            &analysis->emitted_functions, &roots, &processed);
        if (ok) collect_dynamic_implementations(analysis,
            &analysis->cached_functions, &roots, &processed);
        again = roots.len != before;
    }
    core_dict_free(&processed);
    core_list_free(roots);
    return ok;
}

void
runtime_global_final_state(
    n00bb_runtime_init_analysis_t *runtime,
    ir_func_t *const *roots, size_t root_count, ir_global_t *global,
    bool *runtime_succeeds, bool *definitely_initialized,
    bool *has_successful_write)
{
    ir_splace_t place = ir_splace_global(global);
    uint8_t state = global->has_static_initializer ? IR_PATH_PASSED
                                                   : IR_PATH_UNPASSED;
    uint8_t write_state = IR_PATH_UNPASSED;
    *runtime_succeeds = true;
    for (size_t i = 0; i < root_count; i++) {
        uint8_t effects = ir_summary_effect(
            ir_summary_of(runtime->summaries, roots[i]), &place,
            IR_PATH_SUCCESS);
        if (!effects) {
            *runtime_succeeds = false;
            state = 0;
            break;
        }
        state = ir_path_apply(state, effects);
        write_state = ir_path_apply(write_state, effects);
    }
    *definitely_initialized = state && !(state & IR_PATH_UNPASSED);
    *has_successful_write = (write_state & IR_PATH_PASSED) != 0;
}

static bool
attach_cached_initializers(n00bb_link_analysis_t *analysis,
                           core_translation_unit_t *unit,
                           ir_ctx_t *ir_context)
{
    n00bb_tu_state_t *state = tu_state(unit);
    if (!state->interface_module) return true;
    ir_module_t *cached = interface_body_module(analysis,
                                                unit->module.identifier);
    ir_module_t *module = unit_module(state);
    for (size_t i = 0; cached && module && i < ir_func_count(cached); i++) {
        ir_func_t *body = ir_func_at(cached, i);
        if (!body->n_blocks) continue;
        bool initializer = core_string_eq(body->name,
            CORE_STRING_STATIC(N00BB_MODULE_INIT_NAME));
        ir_annot_t *generated = ir_annot_get(&body->annots,
            CORE_STRING_STATIC("n00bb.generated-value-method"));
        bool adapter = generated && core_string_starts_with(body->name,
            CORE_STRING_STATIC("__n00bb_dispatch_"));
        if (!initializer && !adapter) continue;
        ir_func_t *function = ir_func_find(module, body->name);
        if (!function && adapter)
            function = ir_func_add(module, body->name, body->type,
                                   IR_LINK_EXTERN);
        if (!function) {
            if (adapter) return false;
            continue;
        }
        if (!function->n_blocks
            && !attach_cached_body(ir_context, function, body)) return false;
    }
    for (size_t i = 0; cached && module && i < ir_global_count(module); i++) {
        ir_global_t *global = ir_global_at(module, i);
        ir_global_t *original = global && !global->has_static_initializer
            ? ir_global_find(cached, global->name) : nullptr;
        if (original && original->has_static_initializer
            && original->static_initializer
            && !ir_global_adopt_static_initializer(module, global,
                   original->static_initializer)) return false;
    }
    return true;
}

bool
lower_all_module_initializers(
    n00bb_link_analysis_t *analysis, ir_lowerer_t *lowerer,
    parse_grammar_t *grammar,
    core_list_t(core_translation_unit_ptr_t) *units,
    ir_ctx_t *ir_context)
{
    bool lowered = true;
    for (size_t i = 0; i < units->len; i++) {
        core_translation_unit_t *unit = units->data[i];
        if (lower_module_initializer(lowerer, grammar, unit, units,
                                     ir_context)
            && attach_cached_initializers(analysis, unit, ir_context))
            continue;
        lowered = false;
        tu_state(unit)->initializer_excluded = true;
        ir_module_t *module = unit_module(tu_state(unit));
        ir_func_t *function = module ? ir_func_find(module,
            CORE_STRING_STATIC(N00BB_MODULE_INIT_NAME)) : nullptr;
        if (function && function->n_blocks)
            (void)exclude_function(analysis, unit, function);
    }
    return lowered;
}
