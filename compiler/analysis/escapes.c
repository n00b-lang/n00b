#include "lower/lower_internal.h"

static bool
release_token(th_type *type);
static void
merge_call_return(void *context, const ir_func_t *target,
                  const ir_summary_t *summary);
static bool
mark_external_call_return(n00bb_link_analysis_t *analysis,
                          ir_func_t *function, ir_instr_t *call);
static bool
span_within(ir_span_t inner, ir_span_t outer);
static bool
rule_step_seen(n00bb_rule_chain_t *chain, const ir_summary_step_t *step);
static core_string_t
describe_callee(const ir_func_t *callee);
static core_string_t
describe_summary_place(const ir_splace_t *place);
static core_string_t
describe_flag(core_string_t flag);

bool
build_escape_facts(n00bb_link_analysis_t *analysis)
{
    core_list_t(n00bb_ir_func_ptr_t) roots =
        core_list_new(n00bb_ir_func_ptr_t);
    n00bb_unit_bodies(analysis, &roots);
    if (analysis->has_wrappers) {
        core_list_t(n00bb_ir_func_ptr_t) wrappers = core_list_new(n00bb_ir_func_ptr_t);
        n00bb_wrapper_bodies(analysis, &wrappers);
        for (size_t f = 0; f < wrappers.len; f++) {
            ir_func_t *function = wrappers.data[f];
            if (!ir_annot_get(&function->annots, N00BB_WRAP_HANDLER_TYPE_KEY)
                || !th_is_closed(ir_module_types(function->owner), function->type)) continue;
            bool consumes = false;
            for (uint32_t b = 0; !consumes && b < function->n_blocks; b++)
                for (uint32_t i = 0; !consumes && i < function->blocks[b]->n_instrs; i++) {
                    ir_instr_t *instruction = function->blocks[b]->instrs[i];
                    consumes = instruction->op == IR_OP_CONSUME && instruction->n_operands == 2;
                }
            if (consumes) core_list_push(roots, function);
        }
        core_list_free(wrappers);
    }
    analysis->summary_phase = N00BB_PHASE_ESCAPES;
    bind_summary_hooks(analysis, true);
    n00bb_push_summary_roots(analysis, &roots);
    ir_summaries_free(analysis->escapes);
    analysis->escaped_ready = false;
    analysis->escapes = ir_escapes_compute(roots.data, roots.len,
                                           &analysis->summary_hooks);
    ir_analysis_bind_summaries(analysis->escapes);
    core_list_free(roots);
    if (analysis->escapes) n00bb_collect_escaped_globals(analysis);
    analysis->summary_phase = 0;
    return analysis->escapes != nullptr;
}

static void
merge_call_return(void *context, const ir_func_t *target,
                  const ir_summary_t *summary)
{
    (void)target;
    call_return_t *outcome  = context;
    ir_sreturn_t   returned = ir_summary_return(summary);
    bool same = returned.kind == outcome->returned.kind
        && returned.param == outcome->returned.param
        && returned.global == outcome->returned.global;
    if (outcome->targets++ && !same)
        returned = (ir_sreturn_t){.kind = IR_SRETURN_UNKNOWN};
    outcome->returned = returned;
}

static bool
mark_external_call_return(n00bb_link_analysis_t *analysis,
                          ir_func_t *function, ir_instr_t *call)
{
    ir_value_t *result = call->dest_kind == IR_DEST_VALUE ? call->dest
                                                          : nullptr;
    if (!result || !type_may_contain_reference_alias(
            ir_module_types(function->owner), result->type)) return true;
    call_return_t outcome = {0};
    if (!ir_summary_call_callees(analysis->escapes, call, merge_call_return,
                                 &outcome)
        || !outcome.targets
        || outcome.returned.kind != IR_SRETURN_FRESH_EXTERNAL) return true;
    return ir_value_set_external_writable_storage(analysis->ir_context,
                                                  result);
}

bool
mark_calls(n00bb_link_analysis_t *analysis, bool diverging)
{
    for (size_t u = 0; u < analysis->units.len; u++) {
        n00bb_tu_state_t *state = tu_state(analysis->units.data[u]);
        if (!state || !state->ir_module || state->interface_module) continue;
        ir_module_t *module = state->ir_module;
        for (size_t f = 0; f < ir_func_count(module); f++) {
            ir_func_t *function = ir_func_at(module, f);
            for (uint32_t b = 0; b < function->n_blocks; b++)
                for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                    ir_instr_t *call = function->blocks[b]->instrs[i];
                    if (call->op != IR_OP_CALL
                        && call->op != IR_OP_CALLBACK_INVOKE) continue;
                    if (diverging
                        ? ir_summary_call_diverges(analysis->escapes, call)
                          && !ir_annot_set(analysis->ir_context,
                              &call->annots, (ir_annot_t){
                                  .key = CORE_STRING_STATIC("ir.diverges"),
                                  .kind = IR_ANNOT_BOOL, .b = true})
                        : !mark_external_call_return(analysis, function,
                                                     call))
                        return false;
                }
        }
    }
    return true;
}

core_string_t
ir_value_source_name(const ir_value_t *value)
{
    if (!value) return (core_string_t){0};
    if (value->local && value->local->source_name.u8_bytes
        && !value->local->synthetic)
        return value->local->source_name;
    if (value->global) return n00bb_name_leaf(value->global->name);
    return (core_string_t){0};
}

typedef ir_local_t *local_ptr_t;
core_list_decl(local_ptr_t);

static bool
finalizes_local(const ir_instr_t *in)
{
    const ir_block_t *block = in->block;
    const ir_instr_t *next = in->op == IR_OP_ADDRESS_OF && in->dest
        && in->index + 1 < block->n_instrs ? block->instrs[in->index + 1]
                                           : nullptr;
    return next && next->op == IR_OP_CONSUME && next->n_operands == 1
        && ir_operand_value(&next->operands[0]) == in->dest;
}

static ir_local_t *
storage_local(const ir_value_t *value)
{
    for (size_t depth = 0; value && depth < 32; depth++) {
        if (value->kind == IR_VAL_LOCAL) return value->local;
        ir_annot_t *source = ir_annot_get((ir_annots_t *)&value->annots, N00BB_SOURCE_LOCAL_KEY);
        if (source && source->kind == IR_ANNOT_VALUE && source->v
            && source->v->kind == IR_VAL_LOCAL) return source->v->local;
        const ir_instr_t *in = value->def;
        if (!in || !in->n_operands || (in->op != IR_OP_COPY && in->op != IR_OP_CAST
            && in->op != IR_OP_NOMINAL_CAST && in->op != IR_OP_ADDRESS_OF)) return nullptr;
        ir_local_t *local = ir_operand_local(&in->operands[0]);
        if (local) return local;
        value = ir_operand_value(&in->operands[0]);
    }
    return nullptr;
}

static ir_local_t *
written_local(const ir_instr_t *in)
{
    if (in->dest_kind == IR_DEST_LOCAL) return in->dest_local;
    return in->op == IR_OP_STORE && in->n_operands
        ? storage_local(ir_operand_value(&in->operands[0])) : nullptr;
}

static ir_local_t *value_local(const ir_value_t *value);

static bool
reads_local(const ir_instr_t *in, const ir_local_t *local)
{
    if (finalizes_local(in)) return false;
    if (in->op == IR_OP_EXTRACT && ir_annot_bool(&in->annots, N00BB_WRAP_SLOT_ACCESS_KEY)
        && in->dest && storage_local(in->dest) == local) return true;
    if (in->op == IR_OP_LOAD && in->n_operands
        && storage_local(ir_operand_value(&in->operands[0])) == local) return true;
    for (uint32_t o = 0; o < in->n_operands; o++) {
        if (in->op == IR_OP_CONSUME && o == 1) continue;
        if (ir_operand_local(&in->operands[o]) == local
            || value_local(ir_operand_value(&in->operands[o])) == local)
            return true;
    }
    return false;
}

static bool
writes_local(const ir_instr_t *in, const ir_local_t *local)
{
    return written_local(in) == local;
}

static ir_local_t *
value_local(const ir_value_t *value)
{
    if (value && value->kind == IR_VAL_PARAM) return storage_local(value);
    for (uint32_t depth = 0; value && value->kind == IR_VAL_INSTR
         && value->def && depth < 32; depth++) {
        ir_instr_t *def = value->def;
        if (def->op == IR_OP_LOAD && def->n_operands)
            return storage_local(ir_operand_value(&def->operands[0]));
        if (def->op == IR_OP_OPTION_SOME || def->op == IR_OP_OPTION_GET) {
            value = def->n_operands ? ir_operand_value(&def->operands[0]) : nullptr;
            continue;
        }
        if (def->op != IR_OP_COPY && def->op != IR_OP_NOMINAL_CAST
            && def->op != IR_OP_CAST) return nullptr;
        ir_local_t *local = def->n_operands
            ? ir_operand_local(&def->operands[0]) : nullptr;
        if (local) return local;
        value = def->n_operands ? ir_operand_value(&def->operands[0])
                                : nullptr;
    }
    return nullptr;
}

static ir_local_t *
copied_local(const ir_instr_t *write)
{
    const ir_value_t *value = write->op == IR_OP_COPY && write->n_operands
        ? ir_operand_value(&write->operands[0])
        : (write->op == IR_OP_STORE || write->op == IR_OP_GLOBAL_STORE) && write->n_operands > 1
        ? ir_operand_value(&write->operands[1]) : nullptr;
    return value_local(value);
}

static bool
argument_view_borrows(const ir_value_t *value, const core_list_t(local_ptr_t) *aliases)
{
    core_list_t(n00bb_ir_value_ptr_t) pending = core_list_new(n00bb_ir_value_ptr_t);
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    core_list_push(pending, (ir_value_t *)value);
    bool found = false;
    while (!found && pending.len) {
        const ir_value_t *at = pending.data[--pending.len];
        if (!at || !core_dict_add(&seen, (void *)at, (void *)at)) continue;
        ir_local_t *local = value_local(at);
        for (size_t a = 0; local && a < aliases->len; a++)
            if (local == aliases->data[a]) found = true;
        const ir_instr_t *in = at->def;
        if (found || !in || (in->op != IR_OP_AGGREGATE && in->op != IR_OP_COPY
                && in->op != IR_OP_NOMINAL_CAST && in->op != IR_OP_CAST && in->op != IR_OP_PHI
                && in->op != IR_OP_ADDRESS_OF)) continue;
        for (uint32_t p = 0; p < in->n_operands; p++) {
            ir_local_t *slot = ir_operand_local(&in->operands[p]);
            for (size_t a = 0; slot && a < aliases->len; a++)
                if (slot == aliases->data[a]) found = true;
            core_list_push(pending, ir_operand_value(&in->operands[p]));
        }
    }
    core_dict_free(&seen);
    core_list_free(pending);
    return found;
}

static void
collect_aliases(ir_func_t *function, ir_local_t *consumed,
                core_list_t(local_ptr_t) *aliases)
{
    th_ctx *types = ir_module_types(function->owner);
    core_list_push(*aliases, consumed);
    bool shared = n00bb_type_reaches_shared_state(types, consumed->type);
    if (!shared) {
        bool views = false;
        for (uint32_t l = 0; !views && l < function->n_locals; l++)
            views = n00bb_wrapper_arguments_signature(function->locals[l]->type) != nullptr;
        if (!views) return;
    }
    for (bool grew = true; grew;) {
        grew = false;
        for (uint32_t b = 0; b < function->n_blocks; b++)
            for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *in = function->blocks[b]->instrs[i];
                ir_local_t *destination = written_local(in);
                ir_local_t *source = destination ? copied_local(in) : nullptr;
                bool from_alias = false, to_alias = false;
                for (size_t a = 0; a < aliases->len; a++) {
                    from_alias |= aliases->data[a] == source;
                    to_alias |= aliases->data[a] == destination;
                }
                const ir_value_t *view = destination && n00bb_wrapper_arguments_signature(destination->type)
                    ? in->op == IR_OP_COPY ? ir_operand_value(&in->operands[0])
                        : in->op == IR_OP_STORE && in->n_operands > 1 ? ir_operand_value(&in->operands[1]) : nullptr
                    : nullptr;
                if (view && !to_alias && argument_view_borrows(view, aliases)) {
                    core_list_push(*aliases, destination);
                    grew = true;
                    to_alias = true;
                }
                if (shared && source && from_alias && destination && !to_alias) {
                    core_list_push(*aliases, destination);
                    grew = true;
                }
                if (shared && destination && to_alias && source && !from_alias) {
                    core_list_push(*aliases, source);
                    grew = true;
                }
            }
    }
}

static bool
argument_view_carrier_read(const ir_func_t *function, const ir_instr_t *in)
{
    if ((in->op == IR_OP_COPY || in->op == IR_OP_LOAD || in->op == IR_OP_PHI
            || in->op == IR_OP_ADDRESS_OF) && in->dest
        && n00bb_wrapper_arguments_signature(in->dest->type)) return true;
    if (in->op == IR_OP_NOMINAL_CAST && in->n_operands == 1) {
        const ir_value_t *source = ir_operand_value(&in->operands[0]);
        if (source && n00bb_wrapper_arguments_signature(source->type)) return true;
    }
    if (in->op != IR_OP_EXTRACT || !in->dest || in->n_operands != 2
        || in->operands[1].kind != IR_OPD_NAME
        || !ir_annot_bool(&in->annots, N00BB_WRAP_SLOT_ACCESS_KEY)) return false;
    if (storage_local(in->dest)) return true;
    const ir_value_t *record = ir_operand_value(&in->operands[0]);
    const ir_instr_t *cast = record ? record->def : nullptr;
    const ir_value_t *view = cast && cast->op == IR_OP_NOMINAL_CAST && cast->n_operands == 1
        ? ir_operand_value(&cast->operands[0]) : nullptr;
    th_type *signature = view ? n00bb_wrapper_arguments_signature(view->type) : nullptr;
    th_type *fields = record ? th_resolve(record->type) : nullptr;
    for (size_t s = 0; signature && fields && th_kind_of(fields) == TH_RECORD && s < th_record_len(fields); s++) {
        if (!core_string_eq(th_record_member(fields, s)->name, in->operands[1].name)) continue;
        const th_param *slot = th_func_param(signature, s);
        return slot && (th_mode_by_reference(slot->mode)
            || !n00bb_type_reaches_shared_state(ir_module_types(function->owner), slot->type));
    }
    return false;
}

static const ir_instr_t *
read_after(const ir_instr_t *consume, const ir_local_t *local)
{
    core_dict_t visited;
    core_dict_init(&visited, nullptr, nullptr);
    core_list_t(n00bb_ir_block_ptr_t) pending =
        core_list_new(n00bb_ir_block_ptr_t);
    const ir_instr_t *found = nullptr;
    const ir_value_t *origin = consume->n_operands == 2 ? ir_operand_value(&consume->operands[1])
        : consume->n_operands == 1 ? ir_operand_value(&consume->operands[0]) : nullptr;
    bool borrowed_view = local != storage_local(origin) && n00bb_wrapper_arguments_signature(local->type);
    ir_block_t *block = consume->block;
    uint32_t start = consume->index + 1;
    while (block && !found) {
        bool stopped = false;
        for (uint32_t i = start; !stopped && !found && i < block->n_instrs;
             i++) {
            const ir_instr_t *in = block->instrs[i];
            if (borrowed_view && argument_view_carrier_read(consume->block->owner, in)) continue;
            if (reads_local(in, local) && ir_span_known(in->span)
                && !in->span.implied)
                found = in;
            else stopped = writes_local(in, local);
        }
        ir_instr_t *end = stopped || found ? nullptr
                                           : ir_block_terminator(block);
        for (uint32_t s = 0; end && s < ir_succ_count(end); s++) {
            ir_block_t *next = ir_succ_at(end, s);
            if (next && core_dict_add(&visited, next, next))
                core_list_push(pending, next);
        }
        block = pending.len ? pending.data[--pending.len] : nullptr;
        start = 0;
    }
    core_dict_free(&visited);
    core_list_free(pending);
    return found;
}

static bool
contains_local(const core_list_t(local_ptr_t) *aliases, const ir_local_t *local)
{
    for (size_t a = 0; local && a < aliases->len; a++)
        if (aliases->data[a] == local) return true;
    return false;
}

static bool
retained_before_consume(n00bb_link_analysis_t *analysis, ir_func_t *function,
                        const ir_instr_t *consume, const core_list_t(local_ptr_t) *aliases)
{
    core_dict_t previous;
    core_dict_init(&previous, nullptr, nullptr);
    core_list_t(n00bb_ir_block_ptr_t) pending = core_list_new(n00bb_ir_block_ptr_t);
    core_list_push(pending, consume->block);
    core_dict_put(&previous, consume->block, consume->block);
    ir_doms_t *doms = ir_doms_of(function);
    for (size_t next = 0; doms && next < pending.len; next++) {
        ir_block_t *block = pending.data[next];
        for (uint32_t p = 0; p < ir_pred_count(doms, block); p++) {
            ir_block_t *predecessor = ir_pred_at(doms, block, p);
            if (core_dict_add(&previous, predecessor, predecessor)) core_list_push(pending, predecessor);
        }
    }
    bool retained = false;
    for (size_t b = 0; !retained && b < pending.len; b++) {
        ir_block_t *block = pending.data[b];
        uint32_t end = block == consume->block ? consume->index : block->n_instrs;
        for (uint32_t i = 0; !retained && i < end; i++) {
            ir_instr_t *instruction = block->instrs[i];
            if ((instruction->op == IR_OP_STORE || instruction->op == IR_OP_GLOBAL_STORE)
                && !written_local(instruction) && contains_local(aliases, copied_local(instruction))) {
                retained = true;
                break;
            }
            if (instruction->op != IR_OP_CALL && instruction->op != IR_OP_CALLBACK_INVOKE) continue;
            ir_func_t *callee = n00bb_direct_call_target(instruction);
            ir_summary_t *summary = callee ? ir_summary_for(analysis->escapes, callee) : nullptr;
            n00bb_flow_t flow;
            n00bb_summary_flow(summary, &flow);
            uint64_t retained_parameters = flow.stored[N00BB_FLOW_SELF]
                | flow.escapes[N00BB_FLOW_SELF] | flow.leaks[N00BB_FLOW_SELF];
            for (uint32_t o = 1; !retained && o < instruction->n_operands; o++) {
                ir_local_t *local = value_local(ir_operand_value(&instruction->operands[o]));
                if (contains_local(aliases, local)
                    && (!callee || flow.opaque || o > 64
                        || (retained_parameters & (UINT64_C(1) << (o - 1)))))
                    retained = true;
            }
        }
    }
    if (doms) ir_doms_free(doms);
    core_dict_free(&previous);
    core_list_free(pending);
    return retained;
}

static bool
check_use_after_consume(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit, ir_func_t *function,
                        const ir_instr_t *consume, core_dict_t *reported)
{
    ir_local_t *consumed = consume->n_operands == 2
        ? storage_local(ir_operand_value(&consume->operands[1]))
        : consume->n_operands == 1 ? storage_local(ir_operand_value(&consume->operands[0])) : nullptr;
    if (!consumed || !consumed->source_name.u8_bytes)
        return true;
    core_list_t(local_ptr_t) aliases = core_list_new(local_ptr_t);
    collect_aliases(function, consumed, &aliases);
    bool ok = true;
    bool wrapper_transfer = ir_annot_get((ir_annots_t *)&consume->annots, N00BB_CONSUME_NAME_KEY) != nullptr;
    for (size_t a = 0; wrapper_transfer && a < aliases.len; a++) {
        ir_annot_t *origin = ir_annot_get(&aliases.data[a]->annots, N00BB_BINDING_MODE_KEY);
        if (!origin || origin->kind != IR_ANNOT_INT || origin->i.mag == TH_CONSUME || origin->i.mag == TH_OUT)
            continue;
        n00bb_report(core_translation_unit_diagnostics(unit), unit,
            N00B_DIAG_CONSUME_UNOWNED_PARAMETER, n00bb_span_location(consume->span),
            N00B_TEXT_CONSUME_NOT_OWNED, N00BB_ARGS(ARG_TEXT(aliases.data[a]->source_name),
                ARG_TEXT(n00bb_text_form(origin->i.mag == TH_VIEW ? N00B_TEXT_VIEW_PARAMETER
                    : origin->i.mag == TH_INOUT ? N00B_TEXT_MODIFY_PARAMETER : N00B_TEXT_IN_PARAMETER))));
        ok = false;
        break;
    }
    if (ok && (wrapper_transfer || release_token(consumed->type))
        && retained_before_consume(analysis, function, consume, &aliases)) {
        n00bb_report(core_translation_unit_diagnostics(unit), unit,
            N00B_DIAG_CONSUME_ESCAPED, n00bb_span_location(consume->span),
            N00B_TEXT_CANNOT_BE_CONSUMED_HERE_A, N00BB_ARGS(ARG_TEXT(consumed->source_name)));
        ok = false;
    }
    for (size_t a = 0; a < aliases.len; a++) {
        ir_local_t *local = aliases.data[a];
        const ir_instr_t *read = !local->source_name.u8_bytes ? nullptr
            : read_after(consume, local);
        if (!read || !core_dict_add(reported, (void *)read, (void *)read))
            continue;
        core_diagnostics_t *diagnostics =
            core_translation_unit_diagnostics(unit);
        n00bb_report(diagnostics, unit, N00B_DIAG_USE_AFTER_CONSUME,
            n00bb_span_location(read->span), N00B_TEXT_USED_AFTER_CONSUME,
            N00BB_ARGS(ARG_TEXT(local->source_name)));
        n00bb_report_secondary(diagnostics, nullptr,
            n00bb_span_location(consume->span), N00B_TEXT_IS_CONSUMED_HERE,
            N00BB_ARGS(ARG_TEXT(consumed->source_name)));
        n00bb_report_help(diagnostics, N00B_TEXT_A_CONSUMED_VALUE_CANNOT_BE,
                          N00BB_NO_ARGS);
        ok = false;
    }
    core_list_free(aliases);
    return ok;
}

static bool
release_token(th_type *type)
{
    core_string_t name = {0};
    return type && th_named_info(th_resolve(type), &name, nullptr, nullptr)
        && core_string_eq(name, CORE_STRING_STATIC("sys.internal.storage_types.Allocation"));
}

typedef struct {
    ir_value_t *parameter;
    ir_value_t *storage;
    core_list_t(local_ptr_t) aliases;
} release_disposition_t;

static bool
release_binding(release_disposition_t *state, const ir_value_t *value)
{
    for (uint32_t depth = 0; value && depth < 32; depth++) {
        if (value == state->parameter || value == state->storage
            || contains_local(&state->aliases, storage_local(value))) return true;
        const ir_instr_t *source = value->def;
        if (!source || !source->n_operands || (source->op != IR_OP_CONSUME
                && source->op != IR_OP_COPY && source->op != IR_OP_LOAD)) return false;
        value = ir_operand_value(&source->operands[source->op == IR_OP_CONSUME && source->n_operands == 2 ? 1 : 0]);
    }
    return false;
}

static uint8_t
release_disposition_step(void *context, const ir_instr_t *instruction, ir_path_outcome_t outcome)
{
    (void)outcome;
    release_disposition_t *state = context;
    ir_func_t *target = instruction->op == IR_OP_CALL ? n00bb_direct_call_target(instruction) : nullptr;
    target = target ? n00bb_cached_body(target) : nullptr;
    if (!target || !target->n_blocks) return IR_PATH_UNPASSED;
    th_type *signature = th_resolve(ir_instr_call_signature(instruction));
    if (!signature) signature = th_resolve(target->type);
    for (uint32_t p = 0; p < ir_call_argument_count(instruction) && p < th_func_nparams(signature); p++) {
        const th_param *parameter = th_func_param(signature, p);
        if (parameter->mode == TH_CONSUME && release_token(parameter->type)
            && release_binding(state, ir_call_argument(instruction, p).value)) return IR_PATH_PASSED;
    }
    return IR_PATH_UNPASSED;
}

static bool
validate_release_disposition(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit,
                              ir_func_t *function)
{
    if (!analysis->has_wrappers || !function->n_blocks) return true;
    if (core_string_eq(unit->module.identifier, CORE_STRING_STATIC("sys.internal.storage_types"))
        && core_string_eq(n00bb_function_root(function->name), CORE_STRING_STATIC("release"))) return true;
    bool ok = true;
    th_type *signature = th_resolve(function->type);
    for (uint32_t p = 0; p < function->n_params && p < th_func_nparams(signature); p++) {
        const th_param *parameter = th_func_param(signature, p);
        if (parameter->mode != TH_CONSUME || !release_token(parameter->type)) continue;
        release_disposition_t state = {.parameter = function->params[p], .aliases = core_list_new(local_ptr_t)};
        ir_local_t *binding = storage_local(state.parameter);
        for (uint32_t b = 0; !binding && !state.storage && b < function->n_blocks; b++)
            for (uint32_t i = 0; !binding && !state.storage && i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *instruction = function->blocks[b]->instrs[i];
                if (instruction->op == IR_OP_COPY && instruction->dest_kind == IR_DEST_LOCAL
                    && instruction->n_operands && release_binding(&state, ir_operand_value(&instruction->operands[0])))
                    binding = instruction->dest_local;
                if (instruction->op == IR_OP_STORE && instruction->n_operands == 2
                    && release_binding(&state, ir_operand_value(&instruction->operands[1])))
                    state.storage = ir_operand_value(&instruction->operands[0]);
            }
        if (binding) collect_aliases(function, binding, &state.aliases);
        ir_path_exits_t exits = {0};
        bool solved = ir_paths_flow(function, IR_PATH_UNPASSED, release_disposition_step, &state, &exits);
        core_list_free(state.aliases);
        if (solved && !(exits.returned & IR_PATH_UNPASSED)) continue;
        n00bb_report(core_translation_unit_diagnostics(unit), unit, N00B_DIAG_WRAPPER_DECLARATION,
            n00bb_span_location(function->span), N00B_TEXT_WRAPPER_DETAIL,
            N00BB_ARGS(ARG_TEXT(CORE_STRING_STATIC("a release token must be disposed through its captured provider on every return"))));
        ok = false;
    }
    return ok;
}

static bool
validate_function_consumes(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit,
                            ir_func_t *function, core_dict_t *reported)
{
    bool ok = validate_release_disposition(analysis, unit, function);
    for (uint32_t b = 0; b < function->n_blocks; b++) {
        ir_block_t *block = function->blocks[b];
        for (uint32_t i = 0; i < block->n_instrs; i++) {
            ir_instr_t *in = block->instrs[i];
            if (in->op == IR_OP_CONSUME)
                ok = check_use_after_consume(analysis, unit, function, in, reported) && ok;
            if (in->op != IR_OP_CONSUME || in->n_operands != 2
                || in->operands[1].kind != IR_OPD_VALUE
                || !n00bb_binding_escapes(analysis->escapes, function, in->operands[1].value)) continue;
            core_string_t name = ir_value_source_name(in->operands[1].value);
            core_diagnostics_t *destination = core_translation_unit_diagnostics(unit);
            if (name.u8_bytes)
                n00bb_report(destination, unit, N00B_DIAG_CONSUME_ESCAPED,
                    n00bb_span_location(in->span), N00B_TEXT_CANNOT_BE_CONSUMED_HERE_A, N00BB_ARGS(ARG_TEXT(name)));
            else
                n00bb_report(destination, unit, N00B_DIAG_CONSUME_ESCAPED,
                    n00bb_span_location(in->span), N00B_TEXT_THIS_VALUE_CANNOT_BE_CONSUMED, N00BB_NO_ARGS);
            n00bb_report_help(destination, N00B_TEXT_PASS_A_COPY_INSTEAD_OR, N00BB_NO_ARGS);
            ok = false;
        }
    }
    return ok;
}

bool
validate_consumed_bindings(n00bb_link_analysis_t *analysis)
{
    bool ok = true;
    core_dict_t reported, visited;
    core_dict_init(&reported, nullptr, nullptr);
    core_dict_init(&visited, nullptr, nullptr);
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        n00bb_tu_state_t *state = tu_state(unit);
        if (!state || !state->ir_module || state->interface_module) continue;
        ir_module_t *module = state->ir_module;
        for (size_t f = 0; f < ir_func_count(module); f++) {
            ir_func_t *function = ir_func_at(module, f);
            if (core_dict_add(&visited, function, function))
                ok = validate_function_consumes(analysis, unit, function, &reported) && ok;
        }
    }
    if (analysis->has_wrappers) {
        core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
        n00bb_wrapper_bodies(analysis, &functions);
        for (size_t f = 0; f < functions.len; f++) {
            ir_func_t *function = functions.data[f];
            if (!core_dict_add(&visited, function, function)) continue;
            core_translation_unit_t *unit = n00bb_unit_for_function(analysis, function);
            if (unit) ok = validate_function_consumes(analysis, unit, function, &reported) && ok;
        }
        core_list_free(functions);
    }
    core_dict_free(&visited);
    core_dict_free(&reported);
    return ok;
}

static bool
span_within(ir_span_t inner, ir_span_t outer)
{
    return inner.file == outer.file && inner.file >= 0
        && inner.start_byte >= outer.start_byte
        && inner.end_byte <= outer.end_byte;
}

static bool
initializes_own_storage(const ir_instr_t *call, ir_span_t span)
{
    const ir_func_t *callee = call->n_operands > 1 ? ir_call_function(call)
                                                   : nullptr;
    const ir_value_t *target = callee
            && core_string_eq(callee->name, CORE_STRING_STATIC("__init"))
        ? ir_operand_value(&call->operands[1]) : nullptr;
    for (uint32_t depth = 0; target && target->kind == IR_VAL_INSTR
         && target->def && depth < 8; depth++) {
        const ir_instr_t *def = target->def;
        if (def->op == IR_OP_ALLOC || def->op == IR_OP_ALLOCA || def->op == IR_OP_ALLOC_USING)
            return span_within(def->span, span);
        if ((def->op != IR_OP_NOMINAL_CAST && def->op != IR_OP_COPY)
            || !def->n_operands) return false;
        target = ir_operand_value(&def->operands[0]);
    }
    return false;
}

const ir_instr_t *
assert_side_effect_call(ir_summary_facts_t *facts, n00bb_assert_site_t *site)
{
    ir_func_t *function = site->function;
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *in = function->blocks[b]->instrs[i];
            if ((in->op == IR_OP_CALL || in->op == IR_OP_CALLBACK_INVOKE)
                && span_within(in->span, site->span)
                && !initializes_own_storage(in, site->span)
                && ir_summary_facts_side_effect(facts, in))
                return in;
        }
    return nullptr;
}

void
report_chain(core_diagnostics_t *diagnostics,
             const core_translation_unit_t *unit, n00bb_diag_t id,
             core_diag_location_t at, n00bb_text_t plain,
             n00bb_text_t explained, n00bb_rule_chain_t *chain)
{
    n00bb_report(diagnostics, unit, id, at,
        chain->clauses.len ? explained : plain,
        N00BB_ARGS(ARG_CLAUSES(chain->clauses.data, chain->clauses.len)));
    for (size_t c = 0; c < chain->clauses.len; c++)
        core_free(chain->clauses.data[c].data);
    core_list_free(chain->clauses);
}

static bool
rule_step_seen(n00bb_rule_chain_t *chain, const ir_summary_step_t *step)
{
    size_t clauses = chain->clauses.len;
    size_t count = clauses < 16 ? clauses : 16;
    for (size_t s = 0; s < count; s++) {
        const ir_summary_step_t *seen = &chain->seen[s];
        if (seen->kind == step->kind && seen->callee == step->callee
            && seen->param == step->param
            && core_string_eq(seen->name, step->name)
            && seen->place.kind == step->place.kind
            && seen->place.global == step->place.global
            && seen->place.param == step->place.param) return true;
    }
    if (clauses < 16) chain->seen[clauses] = *step;
    return false;
}

static core_string_t
describe_callee(const ir_func_t *callee)
{
    if (callee)
        return n00bb_text(N00B_TEXT_QUOTED_NAME,
                          N00BB_ARGS(ARG_TEXT(callee->name)));
    return n00bb_text(N00B_TEXT_UNSEEN_CODE, N00BB_NO_ARGS);
}

static core_string_t
describe_summary_place(const ir_splace_t *place)
{
    switch (place->kind) {
    case IR_SPLACE_PARAM:
        return n00bb_text(N00B_TEXT_PLACE_ARGUMENT,
                          N00BB_ARGS(ARG_NUMBER(place->param + 1)));
    case IR_SPLACE_GLOBAL:
    case IR_SPLACE_THREAD:
        if (place->global)
            return n00bb_text(place->kind == IR_SPLACE_THREAD
                    ? N00B_TEXT_PLACE_THREAD_GLOBAL : N00B_TEXT_PLACE_GLOBAL,
                N00BB_ARGS(ARG_TEXT(n00bb_name_leaf(place->global->name))));
        break;
    case IR_SPLACE_HEAP:
        return n00bb_text(N00B_TEXT_PLACE_HEAP, N00BB_NO_ARGS);
    case IR_SPLACE_UNKNOWN:
    case IR_SPLACE_SOURCE:
        break;
    }
    return n00bb_text(N00B_TEXT_PLACE_UNOWNED, N00BB_NO_ARGS);
}

static core_string_t
describe_flag(core_string_t flag)
{
    static const struct {
        uint64_t bit;
        n00bb_text_t text;
    } phrases[] = {
        {IR_SUMMARY_DIVERGES, N00B_TEXT_FLAG_DIVERGES},
        {IR_SUMMARY_CALLS_UNKNOWN, N00B_TEXT_FLAG_CALLS_UNKNOWN},
        {IR_SUMMARY_MAY_FAIL, N00B_TEXT_FLAG_MAY_FAIL},
        {IR_SUMMARY_MAY_TRAP, N00B_TEXT_FLAG_MAY_TRAP},
        {IR_SUMMARY_MAY_BLOCK, N00B_TEXT_FLAG_MAY_BLOCK},
        {IR_SUMMARY_MAY_IO, N00B_TEXT_FLAG_MAY_IO},
        {IR_SUMMARY_MAY_OUTPUT, N00B_TEXT_FLAG_MAY_OUTPUT},
        {IR_SUMMARY_MAY_INPUT, N00B_TEXT_FLAG_MAY_INPUT},
        {IR_SUMMARY_CALLS_FINALIZERS, N00B_TEXT_FLAG_CALLS_FINALIZERS},
        {IR_SUMMARY_STARTS_THREADS, N00B_TEXT_FLAG_STARTS_THREADS},
        {IR_SUMMARY_HINTS, N00B_TEXT_FLAG_HINTS},
        {IR_SUMMARY_SYNCS, N00B_TEXT_FLAG_SYNCS},
    };
    uint64_t bits = 0;
    if (ir_summary_effect_lookup(flag, &bits))
        for (size_t p = 0; p < sizeof(phrases) / sizeof(*phrases); p++)
            if (phrases[p].bit == bits)
                return n00bb_text(phrases[p].text, N00BB_NO_ARGS);
    return n00bb_text(N00B_TEXT_FLAG_OTHER, N00BB_ARGS(ARG_TEXT(flag)));
}

bool
describe_rule_step(void *context, const ir_summary_step_t *step)
{
    n00bb_rule_chain_t *chain = context;
    if (step->kind == IR_SUMMARY_STEP_RULE
        || step->kind == IR_SUMMARY_STEP_DISCARDED
        || rule_step_seen(chain, step)) return true;
    core_string_t detail = {0};
    n00bb_text_t clause = N00B_TEXT_CLAUSE_CALLS;
    switch (step->kind) {
    case IR_SUMMARY_STEP_CALLS:
    case IR_SUMMARY_STEP_CALLS_UNSEEN:
        clause = chain->ignored ? N00B_TEXT_CLAUSE_CHANGES_NOTHING
                                : N00B_TEXT_CLAUSE_CALLS;
        break;
    case IR_SUMMARY_STEP_FLAG:
        clause = N00B_TEXT_CLAUSE_FLAG;
        detail = describe_flag(step->name);
        break;
    case IR_SUMMARY_STEP_ACCESS: {
        bool write = core_string_eq(step->name, CORE_STRING_STATIC("write"));
        clause = write ? N00B_TEXT_CLAUSE_WRITES : N00B_TEXT_CLAUSE_READS;
        detail = describe_summary_place(&step->place);
        if (write && !chain->writer && step->callee
            && (step->place.kind == IR_SPLACE_GLOBAL
                || step->place.kind == IR_SPLACE_THREAD)) {
            chain->writer = step->callee;
            chain->written = step->place.global;
        }
        break;
    }
    case IR_SUMMARY_STEP_ESCAPE:
        clause = N00B_TEXT_CLAUSE_ESCAPES;
        break;
    case IR_SUMMARY_STEP_ADDRESSABLE:
        clause = N00B_TEXT_CLAUSE_ADDRESSABLE;
        break;
    case IR_SUMMARY_STEP_PLACE:
        clause = N00B_TEXT_CLAUSE_PLACE_VISIBLE;
        detail = describe_summary_place(&step->place);
        break;
    case IR_SUMMARY_STEP_RETURNS:
        clause = N00B_TEXT_CLAUSE_RETURNS_ARGUMENT;
        break;
    case IR_SUMMARY_STEP_DEPENDS:
        clause = N00B_TEXT_CLAUSE_DEPENDS;
        break;
    case IR_SUMMARY_STEP_RULE:
    case IR_SUMMARY_STEP_DISCARDED:
        break;
    }
    core_string_t callee = describe_callee(step->callee);
    core_list_push(chain->clauses, n00bb_text(clause,
        N00BB_ARGS(ARG_TEXT(callee), ARG_TEXT(detail),
                   ARG_NUMBER(step->param + 1))));
    core_free(callee.data);
    core_free(detail.data);
    return true;
}

bool
call_diverges_by_rule(void *context, const ir_instr_t *call)
{
    dead_code_context_t *dead = context;
    return dead->facts && ir_summary_facts_call_diverges(dead->facts, call);
}

static bool
finish_value_provenance(ir_ctx_t *context, ir_value_t *value)
{
    return !value || !ir_annot_get(&value->annots, N00BB_SOURCE_LOCAL_KEY)
        || ir_annot_set(context, &value->annots,
            (ir_annot_t){.key = N00BB_SOURCE_LOCAL_KEY, .kind = IR_ANNOT_BOOL, .b = false});
}

bool
n00bb_finish_ownership_provenance(n00bb_link_analysis_t *analysis)
{
    core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
    n00bb_unit_bodies(analysis, &functions);
    bool ok = true;
    for (size_t f = 0; ok && f < functions.len; f++) {
        ir_func_t *function = functions.data[f];
        for (uint32_t p = 0; ok && p < function->n_params; p++)
            ok = finish_value_provenance(analysis->ir_context, function->params[p]);
        for (uint32_t l = 0; ok && l < function->n_locals; l++)
            ok = finish_value_provenance(analysis->ir_context, function->locals[l]->value);
        for (uint32_t b = 0; ok && b < function->n_blocks; b++)
            for (uint32_t i = 0; ok && i < function->blocks[b]->n_instrs; i++)
                ok = finish_value_provenance(analysis->ir_context, function->blocks[b]->instrs[i]->dest);
    }
    core_list_free(functions);
    return ok;
}
