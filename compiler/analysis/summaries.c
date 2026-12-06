#include "lower/lower_internal.h"
#include "compiler_wrap.h"

static bool
thread_runtime_entry_function(parse_grammar_t *grammar,
                              parse_sym_entry_t *symbol);
static bool
runtime_init_target_add(n00bb_runtime_init_analysis_t *runtime,
                        ir_global_t *global);
static void
runtime_function_add(core_list_t(n00bb_ir_func_ptr_t) *functions,
                     ir_func_t *function);
static uint32_t
n00bb_summary_adjust(void *context, const ir_func_t *function, uint32_t flags);
static th_type *
n00bb_bookkeeping_receiver(const ir_func_t *function);
static uint64_t
n00bb_summary_bookkeeping(void *context, const ir_func_t *function,
                          const ir_summary_t *summary);

static bool
thread_runtime_entry_function(parse_grammar_t *grammar,
                              parse_sym_entry_t *symbol)
{
    return symbol && symbol->kind == PARSE_SYM_FUNCTION
        && symbol->decl_node && nt_is(grammar, symbol->decl_node, CORE_STRING_STATIC("func-def"))
        && !symbol_is_private(symbol);
}

void
runtime_init_analysis_release(n00bb_runtime_init_analysis_t *runtime)
{
    core_list_free(runtime->initializer_roots);
    core_list_free(runtime->entry_functions);
    core_dict_free(&runtime->targets);
    core_dict_free(&runtime->reachable);
}

static bool
runtime_init_target_add(n00bb_runtime_init_analysis_t *runtime,
                        ir_global_t *global)
{
    ir_global_t *identity = global ? ir_global_identity(global) : nullptr;
    if (!identity) return false;
    core_dict_put(&runtime->targets, identity, identity);
    return true;
}

bool
runtime_init_is_target(n00bb_runtime_init_analysis_t *runtime,
                       ir_global_t *global)
{
    return global && runtime->summaries
        && core_dict_contains(&runtime->targets, ir_global_identity(global));
}

static void
runtime_function_add(core_list_t(n00bb_ir_func_ptr_t) *functions,
                     ir_func_t *function)
{
    for (size_t i = 0; i < functions->len; i++)
        if (functions->data[i] == function) return;
    core_list_push(*functions, function);
}

bool
visit_runtime_symbols(runtime_scan_t *scan, runtime_symbol_fn visit)
{
    parse_grammar_t *grammar = scan->grammar;
    for (size_t i = 0; i < scan->analysis->units.len; i++) {
        n00bb_tu_state_t *state = tu_state(scan->analysis->units.data[i]);
        parse_symtab_t *symtab = state && state->annotations
            ? state->annotations->symtab : nullptr;
        if (!symtab) return false;
        for (parse_scope_t *scope = symtab->all_scopes; scope;
             scope = scope->all_next) {
            for (parse_sym_entry_t *symbol = scope->first_in_scope; symbol;
                 symbol = symbol->next_in_scope) {
                bool tracked = symbol->kind == PARSE_SYM_VARIABLE
                    && is_module_global_symbol(grammar, symbol)
                    && (symbol->is_thread_local
                        || !global_has_explicit_initializer(grammar,
                                                            symbol));
                ir_global_t *global = tracked
                    ? link_ir_global_for_symbol(scan->analysis, symbol)
                    : nullptr;
                tracked = tracked && (global || symbol->is_thread_local);
                if (!visit(scan, symbol, global, tracked)) return false;
            }
        }
    }
    return true;
}

static bool
add_runtime_symbol(runtime_scan_t *scan, parse_sym_entry_t *symbol,
                   ir_global_t *global, bool tracked)
{
    if (tracked && !runtime_init_target_add(scan->runtime, global))
        return false;
    if (!thread_runtime_entry_function(scan->grammar, symbol)) return true;
    ir_func_t *function = link_ir_function_for_symbol(scan->analysis, symbol);
    if (function && function->n_blocks)
        runtime_function_add(&scan->runtime->entry_functions, function);
    return true;
}

bool
runtime_init_entries(parse_grammar_t *grammar,
                     n00bb_link_analysis_t *analysis,
                     n00bb_runtime_init_analysis_t *runtime)
{
    runtime->initializer_roots = core_list_new(n00bb_ir_func_ptr_t);
    runtime->entry_functions = core_list_new(n00bb_ir_func_ptr_t);
    core_dict_init(&runtime->targets, nullptr, nullptr);
    core_dict_init(&runtime->reachable, nullptr, nullptr);
    runtime_scan_t scan = {grammar, analysis, runtime};
    return visit_runtime_symbols(&scan, add_runtime_symbol);
}

bool
runtime_init_analysis_build(
    core_list_t(core_translation_unit_ptr_t) *runtime_initializer_order,
    const core_list_t(n00bb_initializer_read_t) *reads,
    n00bb_runtime_init_analysis_t *runtime)
{
    for (size_t i = 0; i < reads->len; i++)
        if (!runtime_init_target_add(runtime, reads->data[i].global))
            return false;
    if (!core_dict_len(&runtime->targets)) return true;
    for (size_t i = 0; i < runtime_initializer_order->len; i++) {
        n00bb_tu_state_t *state = tu_state(runtime_initializer_order->data[i]);
        ir_func_t *initializer = state && state->ir_module
            ? ir_func_find(state->ir_module, CORE_STRING_STATIC(N00BB_MODULE_INIT_NAME)) : nullptr;
        if (!initializer) return false;
        runtime_function_add(&runtime->initializer_roots, initializer);
    }
    return true;
}

typedef struct {
    ir_pdg_target_fn add;
    void            *sink;
} program_targets_t;

static void
program_target(void *context, const ir_func_t *target,
               const ir_summary_t *summary)
{
    (void)summary;
    program_targets_t *targets = context;
    ir_func_t *body = n00bb_cached_body((ir_func_t *)target);
    targets->add(targets->sink, body ? body : (ir_func_t *)target);
}

static bool
program_call_targets(void *context, const ir_instr_t *call,
                     ir_pdg_target_fn add, void *sink)
{
    n00bb_link_analysis_t *analysis = context;
    program_targets_t targets = {.add = add, .sink = sink};
    return ir_summary_call_callees(analysis->summaries, call, program_target,
                                   &targets);
}

static void
program_function_add(core_list_t(n00bb_ir_func_ptr_t) *functions,
                     core_dict_t *seen, ir_func_t *function)
{
    ir_func_t *body = function ? n00bb_cached_body(function) : nullptr;
    if (!body) body = function;
    if (body && body->n_blocks && core_dict_add(seen, body, 1))
        core_list_push(*functions, body);
}

bool
build_program_graph(n00bb_link_analysis_t *analysis,
                    n00bb_runtime_init_analysis_t *runtime)
{
    core_list_t(n00bb_ir_func_ptr_t) functions =
        core_list_new(n00bb_ir_func_ptr_t);
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    for (size_t i = 0; i < analysis->emitted_functions.len; i++)
        program_function_add(&functions, &seen,
                             analysis->emitted_functions.data[i]);
    for (size_t i = 0; i < runtime->initializer_roots.len; i++)
        program_function_add(&functions, &seen,
                             runtime->initializer_roots.data[i]);
    for (size_t i = 0; i < runtime->entry_functions.len; i++)
        program_function_add(&functions, &seen,
                             runtime->entry_functions.data[i]);
    ir_pdg_hooks_t hooks = {.context = analysis,
                            .call_targets = program_call_targets};
    ir_group_pdg_free(analysis->program);
    analysis->program = functions.len
        ? ir_group_pdg_of(functions.data, functions.len, &hooks) : nullptr;
    bool built = analysis->program || !functions.len;
    core_list_t(n00bb_ir_func_ptr_t) pending =
        core_list_new(n00bb_ir_func_ptr_t);
    for (size_t i = 0; built && i < runtime->initializer_roots.len; i++)
        program_function_add(&pending, &runtime->reachable,
                             runtime->initializer_roots.data[i]);
    for (size_t i = 0; built && i < runtime->entry_functions.len; i++)
        program_function_add(&pending, &runtime->reachable,
                             runtime->entry_functions.data[i]);
    while (pending.len) {
        ir_func_t *function = pending.data[--pending.len];
        for (uint32_t c = 0;
             c < ir_group_pdg_callee_count(analysis->program, function); c++)
            program_function_add(&pending, &runtime->reachable,
                ir_group_pdg_callee_at(analysis->program, function, c));
    }
    core_list_free(pending);
    core_dict_free(&seen);
    core_list_free(functions);
    return built;
}

void
release_program_graph(n00bb_link_analysis_t *analysis,
                      n00bb_runtime_init_analysis_t *runtime)
{
    ir_group_pdg_free(analysis->program);
    analysis->program = nullptr;
    core_dict_free(&runtime->reachable);
    core_dict_init(&runtime->reachable, nullptr, nullptr);
}

static uint32_t
n00bb_summary_adjust(void *context, const ir_func_t *function, uint32_t flags)
{
    (void)context;
    return n00bb_llvm_mutator_flags(function, flags);
}

static th_type *
n00bb_bookkeeping_receiver(const ir_func_t *function)
{
    th_type *type = function->params[0] && function->params[0]->type
        ? th_resolve(function->params[0]->type) : nullptr;
    while (type && th_kind_of(type) == TH_INDIRECTION)
        type = th_resolve(th_ind_referent(type));
    return type && th_kind_of(type) == TH_NAMED ? type : nullptr;
}

static bool
n00bb_field_refers_elsewhere(n00bb_link_analysis_t *analysis, th_type *type)
{
    type = type ? th_resolve(type) : nullptr;
    if (!type) return true;
    if (th_kind_of(type) == TH_INDIRECTION) return true;
    parse_sym_entry_t *symbol = th_kind_of(type) == TH_NAMED
        ? n00bb_nominal_symbol(analysis, type, nullptr) : nullptr;
    return symbol && core_string_eq(symbol->adt_kind,
                                    CORE_STRING_STATIC("object"));
}

static bool
n00bb_finalizer_reaches_other(n00bb_link_analysis_t *analysis,
                              const ir_summary_t *summary,
                              parse_scope_t *fields)
{
    for (uint32_t i = 0; i < ir_summary_path_count(summary); i++) {
        const ir_spath_t *path = ir_summary_path_at(summary, i);
        if (path->root != IR_SPLACE_PARAM || path->param
            || !(path->flags & IR_SPATH_WRITE)) continue;
        parse_scope_t *scope = fields;
        bool through_reference = false;
        for (uint32_t step = 0; step < path->depth; step++) {
            if (through_reference) return true;
            if (n00bb_builtin_member(path->steps[step])) continue;
            parse_sym_entry_t *field = scope
                ? parse_symtab_lookup_in(scope, path->steps[step]) : nullptr;
            if (!field) return true;
            through_reference = n00bb_field_refers_elsewhere(analysis,
                                                             field->type);
            th_type *next = field->type ? th_resolve(field->type) : nullptr;
            scope = next && th_kind_of(next) == TH_NAMED
                ? record_scope_for_type(analysis, next, nullptr) : nullptr;
        }
    }
    return false;
}

static uint64_t
n00bb_summary_bookkeeping(void *context, const ir_func_t *function,
                          const ir_summary_t *summary)
{
    n00bb_link_analysis_t *analysis = context;
    core_string_t root = function ? n00bb_function_root(function->name)
                                  : (core_string_t){0};
    if (!analysis || !function || !function->n_params
        || (!core_string_eq(root, CORE_STRING_STATIC("__ref_create"))
            && !core_string_eq(root, CORE_STRING_STATIC("__finalize"))))
        return 0;
    for (size_t i = analysis->bookkeeping_writes.len; i > 0; i--)
        if (analysis->bookkeeping_writes.data[i - 1].function == function)
            core_list_delete(analysis->bookkeeping_writes, i - 1);
    th_type *receiver = n00bb_bookkeeping_receiver(function);
    parse_scope_t *fields = receiver
        ? record_scope_for_type(analysis, receiver, nullptr) : nullptr;
    if (core_string_eq(root, CORE_STRING_STATIC("__finalize")))
        return n00bb_finalizer_reaches_other(analysis, summary, fields)
            ? 0 : 1;
    for (uint32_t i = 0; i < ir_summary_path_count(summary); i++) {
        const ir_spath_t *path = ir_summary_path_at(summary, i);
        if (path->root != IR_SPLACE_PARAM || path->param
            || !(path->flags & IR_SPATH_WRITE)) continue;
        core_string_t offending = {0};
        parse_scope_t *scope = fields;
        th_type *owner = receiver;
        for (uint32_t step = 0; !offending.data && step < path->depth;
             step++) {
            if (n00bb_builtin_member(path->steps[step])) continue;
            parse_sym_entry_t *field = scope
                ? parse_symtab_lookup_in(scope, path->steps[step]) : nullptr;
            if (!field || !symbol_is_private(field)) {
                offending = path->steps[step];
                break;
            }
            th_type *next = field->type ? th_resolve(field->type) : nullptr;
            while (next && th_kind_of(next) == TH_INDIRECTION)
                next = th_resolve(th_ind_referent(next));
            scope = next && th_kind_of(next) == TH_NAMED
                ? record_scope_for_type(analysis, next, nullptr) : nullptr;
            owner = next;
        }
        if (!offending.data) continue;
        core_list_push(analysis->bookkeeping_writes,
            ((n00bb_bookkeeping_write_t){function, offending, owner}));
        break;
    }
    return 1;
}

bool
report_bookkeeping_writes(n00bb_link_analysis_t *analysis)
{
    for (size_t i = 0; i < analysis->bookkeeping_writes.len; i++) {
        n00bb_bookkeeping_write_t *write = &analysis->bookkeeping_writes.data[i];
        core_translation_unit_t *unit = nullptr;
        for (size_t u = 0; !unit && u < analysis->units.len; u++)
            if (tu_state(analysis->units.data[u])->ir_module
                    == write->function->owner)
                unit = analysis->units.data[u];
        if (!unit) continue;
        n00bb_tu_state_t *state = tu_state(unit);
        core_string_t type_text = write->owner && state
            ? n00bb_print_type(state->types, write->owner)
            : CORE_STRING_STATIC("?");
        n00bb_report(core_translation_unit_diagnostics(unit), unit,
            N00B_DIAG_BOOKKEEPING_WRITE, n00bb_span_location(write->function->span),
            N00B_TEXT_BOOKKEEPING_WRITE,
            N00BB_ARGS(ARG_TEXT(n00bb_function_root(write->function->name)),
                       ARG_TEXT(write->field), ARG_TEXT(type_text)));
        n00bb_report_help(core_translation_unit_diagnostics(unit),
            N00B_TEXT_KEEP_BOOKKEEPING_PRIVATE, N00BB_NO_ARGS);
    }
    return analysis->bookkeeping_writes.len == 0;
}

static bool
effect_function(n00bb_link_analysis_t *analysis, const ir_func_t *callee)
{
    bool found = false;
    ir_func_t *body = n00bb_cached_body((ir_func_t *)callee);
    if (analysis->effect_functions_ready && analysis->user_effects.len)
        (void)core_dict_get(&analysis->effect_functions, body, &found);
    core_string_t native = !found && body && !body->n_blocks
        && analysis->effect_natives.len ? n00bb_native_symbol(body)
                                        : (core_string_t){0};
    for (size_t n = 0; native.u8_bytes && !found
         && n < analysis->effect_natives.len; n++)
        found = core_string_eq(native, analysis->effect_natives.data[n]);
    return found;
}

bool
clause_applies(n00bb_link_analysis_t *analysis,
               const core_list_t(n00bb_effect_clause_t) *clauses,
               const ir_func_t *caller, const ir_func_t *callee)
{
    ir_func_t *body = n00bb_cached_body((ir_func_t *)callee);
    core_translation_unit_t *unit = nullptr;
    bool looked_up = false;
    for (size_t c = 0; c < clauses->len; c++) {
        const n00bb_effect_clause_t *clause = &clauses->data[c];
        if (!n00bb_clause_matches(clause, body)) continue;
        if (!looked_up) {
            unit = caller ? unit_for_module(analysis, caller->owner) : nullptr;
            looked_up = true;
        }
        if (!unit || clause->unit == unit
            || n00bb_unit_reaches_import(unit, clause->unit))
            return true;
    }
    return false;
}

static bool
n00bb_summary_inherits_effect(void *context, const ir_func_t *caller,
                              const ir_func_t *callee, core_string_t effect)
{
    n00bb_bound_t bound;
    if (n00bb_bound_parse(effect, &bound)) return false;
    n00bb_user_effect_t *user = user_effect(context, effect);
    if (user && !n00bb_effect_crosses(user, caller, callee)) return false;
    if (!effect_function(context, callee)) return true;
    return !user || !clause_applies(context, &user->handlers, caller, callee);
}

static void
n00bb_summary_callee_effects(void *context, const ir_func_t *callee,
                             ir_summary_t *caller)
{
    n00bb_link_analysis_t *analysis = context;
    if (!effect_function(analysis, callee)) return;
    const ir_func_t *function = ir_summary_function(caller);
    for (size_t e = 0; e < analysis->user_effects.len; e++) {
        n00bb_user_effect_t *user = &analysis->user_effects.data[e];
        if (!clause_applies(analysis, &user->sources, function, callee)
            || clause_applies(analysis, &user->handlers, function, callee))
            continue;
        if (user->bits)
            ir_summary_set_flags(caller, ir_summary_flags(caller)
                                         | (uint32_t)user->bits);
        else (void)ir_summary_add_effect(caller, user->qualified);
    }
}

static bool
n00bb_summary_owned_field(void *context, th_type *record, core_string_t field)
{
    (void)context;
    return core_string_eq(field, CORE_STRING_STATIC("storage"))
        && lease_storage_record(record);
}

core_translation_unit_t *
n00bb_visibility_unit(n00bb_link_analysis_t *analysis,
                      const ir_module_t *module)
{
    bool found = false;
    core_translation_unit_t *unit = core_dict_get(&analysis->visibility_units,
                                                  (void *)module, &found);
    if (found) return unit;
    core_string_t name = ir_module_name((ir_module_t *)module);
    int64_t cut = core_string_find(name, CORE_STRING_STATIC("$spec$"));
    if (cut >= 0) name = core_string_slice(name, 0, (size_t)cut);
    unit = n00bb_unit_named(analysis, name);
    core_dict_put(&analysis->visibility_units, (void *)module, unit);
    return unit;
}

static core_dict_t *
import_closure(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit)
{
    core_dict_t *closure = core_dict_get(&analysis->import_closures, unit,
                                         nullptr);
    if (closure) return closure;
    closure = core_alloc(core_dict_t);
    core_dict_init(closure, nullptr, nullptr);
    core_list_t(core_translation_unit_ptr_t) pending =
        core_list_new(core_translation_unit_ptr_t);
    core_list_push(pending, unit);
    while (pending.len) {
        core_translation_unit_t *next = pending.data[--pending.len];
        if (!core_dict_add(closure, next, next)) continue;
        for (size_t i = 0; i < core_translation_unit_import_count(next); i++)
            core_list_push(pending, core_translation_unit_import(next, i));
    }
    core_list_free(pending);
    core_dict_put(&analysis->import_closures, unit, closure);
    return closure;
}

bool
n00bb_module_sees(void *context, const ir_module_t *viewer,
                  const ir_module_t *other)
{
    n00bb_link_analysis_t *analysis = context;
    core_translation_unit_t *from = n00bb_visibility_unit(analysis, viewer);
    core_translation_unit_t *to   = n00bb_visibility_unit(analysis, other);
    return !from || !to || from == to
        || core_dict_contains(import_closure(analysis, from), to);
}

void
n00bb_unit_bodies(n00bb_link_analysis_t *analysis,
                  core_list_t(n00bb_ir_func_ptr_t) *out)
{
    for (size_t u = 0; u < analysis->units.len; u++) {
        ir_module_t *module = unit_module(tu_state(analysis->units.data[u]));
        for (size_t f = 0; module && f < ir_func_count(module); f++) {
            ir_func_t *body = n00bb_cached_body(ir_func_at(module, f));
            if (body && body->n_blocks) core_list_push(*out, body);
        }
    }
}

static void
reinterpretation_sources(void *context, ir_summary_target_fn add, void *sink)
{
    core_list_t(n00bb_ir_func_ptr_t) bodies =
        core_list_new(n00bb_ir_func_ptr_t);
    n00bb_unit_bodies(context, &bodies);
    for (size_t f = 0; f < bodies.len; f++) add(sink, bodies.data[f]);
    core_list_free(bodies);
}

static bool
reinterpretation_sees(void *context, const ir_module_t *viewer,
                      const ir_module_t *other)
{
    return viewer == other
        || (core_string_find(ir_module_name((ir_module_t *)other),
                             CORE_STRING_STATIC("$spec$")) < 0
            && n00bb_module_sees(context, viewer, other));
}

static void
discard_target(void *sink, ir_func_t *target)
{
    (void)sink;
    (void)target;
}

bool
n00bb_closed_module(n00bb_link_analysis_t *analysis, const ir_module_t *module,
                    bool package)
{
    core_translation_unit_t *unit = module && !analysis->may_link_further
        ? n00bb_visibility_unit(analysis, module) : nullptr;
    return unit && analysis->units.len
        && (package ? n00bb_same_package(unit, analysis->units.data[0])
                    : unit == analysis->units.data[0]);
}

bool
n00bb_summary_open(n00bb_link_analysis_t *analysis, const ir_module_t *module)
{
    if (analysis->may_link_further) return true;
    if (analysis->program_layer) return false;
    return !n00bb_closed_module(analysis, module, !analysis->summary_phase);
}

void
bind_summary_hooks(n00bb_link_analysis_t *analysis, bool defer_trap_proofs)
{
    if (!analysis->visibility_ready) {
        core_dict_init(&analysis->visibility_units, nullptr, nullptr);
        core_dict_init(&analysis->import_closures, nullptr, nullptr);
        analysis->visibility_ready = true;
    }
    ir_reinterpretations_set_visibility(analysis->ir_context,
                                        reinterpretation_sees, analysis);
    analysis->summary_hooks = (ir_summary_hooks_t){
        .context = analysis,
        .call_targets = n00bb_summary_call_targets,
        .call_flags = n00bb_summary_call_flags,
        .call_finalizers = n00bb_summary_call_finalizers,
        .owned_field = n00bb_summary_owned_field,
        .axiom = n00bb_summary_axiom,
        .adjust = n00bb_summary_adjust,
        .entries = n00bb_summary_entries,
        .global_reachable = n00bb_summary_global_reachable,
        .global_named = n00bb_summary_global_named,
        .global_hidden = n00bb_summary_global_hidden,
        .bookkeeping = n00bb_summary_bookkeeping,
        .inherits_effect = n00bb_summary_inherits_effect,
        .stored = n00bb_stored_summary,
        .reinterpretation_sources = reinterpretation_sources,
        .defer_trap_proofs = defer_trap_proofs,
    };
    collect_user_effects(analysis);
    if (analysis->user_effects.len)
        analysis->summary_hooks.callee_effects = n00bb_summary_callee_effects;
    if (analysis->bounded_targets_ready)
        core_dict_free(&analysis->bounded_targets);
    core_dict_init(&analysis->bounded_targets, nullptr, nullptr);
    analysis->bounded_targets_ready = true;
    collect_callback_handlers(analysis);
    analysis->entry_owner = nullptr;
    core_list_t(n00bb_ir_func_ptr_t) bodies =
        core_list_new(n00bb_ir_func_ptr_t);
    n00bb_unit_bodies(analysis, &bodies);
    for (size_t f = 0; f < bodies.len; f++)
        for (uint32_t b = 0; b < bodies.data[f]->n_blocks; b++)
            for (uint32_t i = 0; i < bodies.data[f]->blocks[b]->n_instrs;
                 i++) {
                ir_instr_t *in = bodies.data[f]->blocks[b]->instrs[i];
                if (in->op == IR_OP_CALL || in->op == IR_OP_CALLBACK_INVOKE)
                    (void)n00bb_summary_call_targets(analysis, in,
                                                     discard_target, nullptr);
            }
    core_list_free(bodies);
}

bool
build_function_summaries(n00bb_link_analysis_t *analysis,
    const core_list_t(n00bb_ir_func_ptr_t) *initializers,
    const core_list_t(n00bb_ir_func_ptr_t) *entries)
{
    core_list_t(n00bb_ir_func_ptr_t) roots =
        core_list_new(n00bb_ir_func_ptr_t);
    const core_list_t(n00bb_ir_func_ptr_t) *lists[] = {
        &analysis->emitted_functions, &analysis->reachable_functions,
        initializers, entries,
    };
    for (size_t l = 0; l < sizeof(lists) / sizeof(*lists); l++)
        for (size_t i = 0; i < lists[l]->len; i++)
            core_list_push(roots, n00bb_cached_body(lists[l]->data[i]));
    for (size_t u = 0; u < analysis->units.len; u++) {
        n00bb_tu_state_t *state = tu_state(analysis->units.data[u]);
        if (!state || !state->ir_module
            || (state->interface_module && !n00bb_generated_source(
                    core_source_file_path(&analysis->units.data[u]->source))))
            continue;
        th_ctx *types = ir_module_types(state->ir_module);
        for (size_t f = 0; f < ir_func_count(state->ir_module); f++) {
            ir_func_t *body = n00bb_cached_body(
                ir_func_at(state->ir_module, f));
            if (body && body->n_blocks && th_is_closed(types, body->type))
                core_list_push(roots, body);
        }
    }
    if (analysis->has_wrappers) {
        core_list_t(n00bb_ir_func_ptr_t) bodies = core_list_new(n00bb_ir_func_ptr_t);
        n00bb_unit_bodies(analysis, &bodies);
        for (size_t f = 0; f < bodies.len; f++) {
            ir_func_t *function = bodies.data[f];
            if (!th_is_closed(ir_module_types(function->owner), function->type)) continue;
            bool guarded = false;
            for (uint32_t b = 0; !guarded && b < function->n_blocks; b++)
                for (uint32_t i = 0; !guarded && i < function->blocks[b]->n_instrs; i++) {
                    ir_instr_t *instruction = function->blocks[b]->instrs[i];
                    guarded = instruction->op == IR_OP_CALL
                        && (ir_annot_get(&instruction->annots, N00BB_WRAPPED_CONSTRUCTOR_KEY)
                            || ir_annot_bool(&instruction->annots, N00BB_WRAP_OPERATION_GUARD_KEY));
                }
            if (guarded) core_list_push(roots, function);
        }
        core_list_free(bodies);
    }
    size_t subjects = roots.len;
    visit_effect_queries(analysis, &roots);
    push_effect_check_subjects(analysis, &roots);
    push_effects_of_roots(analysis, &roots);
    analysis->summary_phase = analysis->boxes_rewritten ? N00BB_PHASE_FINAL
                                                        : N00BB_PHASE_MAIN;
    bind_summary_hooks(analysis, false);
    n00bb_push_summary_roots(analysis, &roots);
    ir_summaries_t *previous = analysis->summaries;
    ir_summaries_t *earlier = analysis->library_summaries;
    if (previous && ir_analysis_summaries() == previous)
        ir_analysis_bind_summaries(nullptr);
    analysis->library_summaries = ir_summaries_recompute(roots.data,
        roots.len, &analysis->summary_hooks, earlier);
    analysis->summaries = analysis->library_summaries;
    core_list_t(n00bb_ir_func_ptr_t) program =
        core_list_new(n00bb_ir_func_ptr_t);
    for (size_t r = 0; r < roots.len; r++)
        if (r >= subjects
            || n00bb_closed_module(analysis, roots.data[r]->owner, true))
            core_list_push(program, roots.data[r]);
    analysis->program_layer = true;
    if (analysis->library_summaries && !analysis->boxes_rewritten)
        analysis->summaries = ir_summaries_over(program.data, program.len,
            &analysis->summary_hooks, analysis->library_summaries);
    analysis->program_layer = false;
    analysis->summary_phase = 0;
    if (previous != earlier) ir_summaries_free(previous);
    ir_summaries_free(earlier);
    ir_analysis_bind_summaries(analysis->summaries);
    core_list_free(program);
    core_list_free(roots);
    return analysis->summaries != nullptr;
}
