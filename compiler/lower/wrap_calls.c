#include "lower_internal.h"
#include "compiler_wrap.h"
#include "compiler_axioms.h"
#include "ir/pass.h"
#include "ir/analyses.h"
#include "ir/pdg_memory.h"

typedef struct {
    ir_func_t *source;
    th_type *signature;
    ir_func_t *function;
    uint8_t *provenance;
    ir_func_t **callees;
    bool execution_only;
} call_copy_t;
core_list_decl(call_copy_t);

typedef struct {
    ir_func_t *function;
    bool reachable;
    bool execution_only;
} call_reach_t;
core_list_decl(call_reach_t);

typedef struct {
    n00bb_link_analysis_t *analysis;
    ir_func_t *operation;
    ir_func_t *root;
    const n00bb_wrap_declaration_t *wrapper;
    th_type *wrapped;
    th_type *storage_binding;
    th_type *inner;
    ir_summaries_t *summaries;
    bool execution_only;
    bool explicit_scope;
    bool storage;
    bool ordinary_calls;
    bool bootstrap;
    core_list_t(call_copy_t) copies;
    core_list_t(call_reach_t) reach;
} call_context_t;

typedef struct {
    ir_func_t *handler;
    th_type *signature;
    bool stateful;
} call_callback_t;
core_list_decl(call_callback_t);

enum { CALL_EXTERNAL = 1, CALL_OWNED = 2, CALL_UNKNOWN = 4 };

static ir_value_t *
call_source(ir_instr_t *instruction, uint32_t operand)
{
    if (!instruction || operand >= instruction->n_operands) return nullptr;
    ir_operand_t *source = &instruction->operands[operand];
    ir_local_t *local = ir_operand_local(source);
    return local ? ir_local_value(instruction->block->owner, local) : ir_operand_value(source);
}

static bool
call_storage_confined(ir_value_t *address, ir_func_t *function)
{
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *use = function->blocks[b]->instrs[i];
            for (uint32_t o = 0; o < use->n_operands; o++) {
                if (call_source(use, o) != address) continue;
                if (o || (use->op != IR_OP_LOAD && use->op != IR_OP_STORE)) return false;
            }
        }
    return true;
}

static uint8_t call_provenance(ir_value_t *, unsigned);

typedef struct {
    ir_instr_t *load;
    unsigned depth;
    uint8_t result;
} call_stored_t;

static bool
call_stored(void *opaque, const ir_memdef_t *definition)
{
    call_stored_t *state = opaque;
    if (definition->kind == IR_MEMDEF_ENTRY) {
        uint8_t origin = call_provenance(call_source(state->load, 0), state->depth + 1);
        state->result |= origin == CALL_EXTERNAL ? CALL_EXTERNAL : CALL_UNKNOWN;
    } else if (definition->kind == IR_MEMDEF_STORE && definition->instr) {
        ir_value_t *value = call_source(definition->instr, definition->instr->op == IR_OP_COPY ? 0 : 1);
        state->result |= value && th_same_type(value->type, state->load->dest->type)
            ? call_provenance(value, state->depth + 1) : CALL_UNKNOWN;
    } else state->result |= CALL_UNKNOWN;
    return true;
}

static uint8_t
call_memory_provenance(ir_instr_t *load, unsigned depth)
{
    ir_pdg_t *pdg = ir_func_pdg(load->block->owner);
    ir_pdg_memory_t *memory = pdg ? ir_pdg_memory(pdg) : nullptr;
    call_stored_t stored = {.load = load, .depth = depth};
    bool known = memory && ir_pdg_memory_visit_clobbers(memory,
        ir_pdg_memory_access_of(memory, load, IR_ACCESS_LOAD), call_stored, &stored);
    return known && stored.result ? stored.result : CALL_UNKNOWN;
}

static uint8_t
call_field_provenance(ir_instr_t *extract, unsigned depth)
{
    ir_value_t *base = call_source(extract, 0);
    ir_instr_t *read = base ? base->def : nullptr;
    for (unsigned d = 0; read && read->op == IR_OP_COPY && d < 32; d++) {
        if (ir_operand_local(&read->operands[0])) break;
        base = call_source(read, 0);
        read = base ? base->def : nullptr;
    }
    if (!read || (read->op != IR_OP_LOAD && read->op != IR_OP_COPY)) {
        uint8_t origin = call_provenance(base, depth + 1);
        return origin == CALL_EXTERNAL ? CALL_EXTERNAL : CALL_UNKNOWN;
    }
    ir_value_t *address = read->op == IR_OP_LOAD ? call_source(read, 0) : nullptr;
    ir_local_t *local = read->op == IR_OP_COPY ? ir_operand_local(&read->operands[0]) : nullptr;
    if (!address && !local) return CALL_UNKNOWN;
    ir_span_t span = extract->span;
    span.implied = true;
    ir_instr_t *storage = local ? ir_instr_generated(read->block, IR_OP_ADDRESS_OF, span,
        CORE_STRING_STATIC("wrap_provenance"), read->index) : nullptr;
    if (local && (!storage || !ir_instr_set_fresh_dest(storage, "__wrap_provenance_address",
            th_ind(ir_module_types(read->block->owner->owner), 0, local->type))
        || !ir_instr_operand_local(storage, local))) return CALL_UNKNOWN;
    if (storage) address = storage->dest;
    ir_instr_t *field = ir_instr_generated(read->block, IR_OP_FIELD, span,
        CORE_STRING_STATIC("wrap_provenance"), read->index);
    bool ok = field && ir_instr_set_fresh_dest(field, "__wrap_provenance_field",
            th_ind(ir_module_types(read->block->owner->owner), 0, extract->dest->type))
        && ir_instr_operand_value(field, address) && ir_instr_operand_name(field, extract->operands[1].name);
    ir_instr_t *load = ok ? ir_instr_generated(read->block, IR_OP_LOAD, span,
        CORE_STRING_STATIC("wrap_provenance"), read->index) : nullptr;
    ok = load && ir_instr_set_fresh_dest(load, "__wrap_provenance_value", extract->dest->type)
        && ir_instr_operand_value(load, field->dest);
    uint8_t result = ok ? call_memory_provenance(load, depth + 1) : CALL_UNKNOWN;
    if (load) ir_instr_erase(load);
    if (field) ir_instr_erase(field);
    if (storage) ir_instr_erase(storage);
    return result;
}

static uint8_t
call_provenance(ir_value_t *value, unsigned depth)
{
    if (!value || depth > 64) return CALL_UNKNOWN;
    ir_annot_t *known = ir_annot_get(&value->annots, N00BB_WRAP_CALL_PROVENANCE_KEY);
    if (known && known->kind == IR_ANNOT_INT) return known->i.mag;
    if (value->kind == IR_VAL_PARAM || value->kind == IR_VAL_GLOBAL) return CALL_EXTERNAL;
    if (value->kind == IR_VAL_FUNC) return CALL_OWNED;
    if (value->kind == IR_VAL_LOCAL && value->owner && value->local) {
        uint8_t result = 0;
        ir_func_t *function = value->owner;
        for (uint32_t b = 0; b < function->n_blocks; b++)
            for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *assignment = function->blocks[b]->instrs[i];
                if (assignment->op == IR_OP_ADDRESS_OF && call_source(assignment, 0) == value
                    && !call_storage_confined(assignment->dest, function)) return CALL_UNKNOWN;
                if (assignment->op == IR_OP_COPY && assignment->dest_local == value->local
                    && assignment->n_operands)
                    result |= call_provenance(call_source(assignment, 0), depth + 1);
            }
        return result ? result : CALL_UNKNOWN;
    }
    ir_instr_t *def = value->def;
    if (!def) return CALL_UNKNOWN;
    if (def->op == IR_OP_CALLBACK_CREATE) return CALL_OWNED;
    if (def->op == IR_OP_EXTRACT && def->n_operands == 2 && def->operands[1].kind == IR_OPD_NAME)
        return call_field_provenance(def, depth);
    if (def->op == IR_OP_COPY && def->n_operands && ir_operand_local(&def->operands[0])) {
        uint8_t local = call_provenance(call_source(def, 0), depth + 1);
        return local != CALL_UNKNOWN ? local : call_memory_provenance(def, depth);
    }
    if (def->op == IR_OP_COPY || def->op == IR_OP_RETAIN_REF || def->op == IR_OP_CAST
        || def->op == IR_OP_NOMINAL_CAST || def->op == IR_OP_FIELD)
        return def->n_operands ? call_provenance(call_source(def, 0), depth + 1) : CALL_UNKNOWN;
    if (def->op == IR_OP_PHI || def->op == IR_OP_SELECT) {
        uint8_t result = 0;
        for (uint32_t o = def->op == IR_OP_SELECT ? 1 : 0; o < def->n_operands; o++) {
            ir_value_t *source = call_source(def, o);
            if (source) result |= call_provenance(source, depth + 1);
        }
        return result ? result : CALL_UNKNOWN;
    }
    if (def->op == IR_OP_LOAD && def->n_operands) {
        ir_value_t *address = call_source(def, 0);
        ir_instr_t *allocation = address ? address->def : nullptr;
        ir_func_t *function = def->block->owner;
        if (allocation && (allocation->op == IR_OP_ALLOC || allocation->op == IR_OP_ALLOCA)
            && call_storage_confined(address, function)) {
            uint8_t result = 0;
            for (uint32_t b = 0; b < function->n_blocks; b++)
                for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                    ir_instr_t *store = function->blocks[b]->instrs[i];
                    if (store->op == IR_OP_STORE && call_source(store, 0) == address)
                        result |= call_provenance(call_source(store, 1), depth + 1);
                }
            if (result) return result;
        }
        return call_memory_provenance(def, depth);
    }
    if (def->op == IR_OP_CALL) {
        ir_func_t *function = n00bb_direct_call_target(def);
        if (!function || !function->n_blocks || n00bb_axiom_of_function(function)) return CALL_UNKNOWN;
        uint8_t result = 0;
        for (uint32_t b = 0; b < function->n_blocks; b++)
            for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *ret = function->blocks[b]->instrs[i];
                if (ret->op == IR_OP_RETURN && ret->n_operands)
                    result |= call_provenance(call_source(ret, 0), depth + 1);
            }
        return result == CALL_OWNED ? CALL_OWNED : CALL_UNKNOWN;
    }
    return CALL_UNKNOWN;
}

static ir_func_t *
call_reference(ir_value_t *value, unsigned depth)
{
    if (!value || depth > 64) return nullptr;
    if (value->kind == IR_VAL_FUNC) return n00bb_cached_body(value->owner);
    ir_annot_t *known = ir_annot_get(&value->annots, N00BB_WRAP_CALL_CALLEE_KEY);
    if (known && known->kind == IR_ANNOT_VALUE && known->v) return known->v->owner;
    if (value->kind == IR_VAL_LOCAL && value->owner && value->local) {
        ir_func_t *result = nullptr;
        ir_func_t *function = value->owner;
        for (uint32_t b = 0; b < function->n_blocks; b++)
            for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *assignment = function->blocks[b]->instrs[i];
                if (assignment->op != IR_OP_COPY || assignment->dest_local != value->local) continue;
                ir_func_t *candidate = call_reference(call_source(assignment, 0), depth + 1);
                if (!candidate || (result && result != candidate)) return nullptr;
                result = candidate;
            }
        return result;
    }
    ir_instr_t *def = value->def;
    if (!def) return nullptr;
    if (def->op == IR_OP_COPY || def->op == IR_OP_RETAIN_REF || def->op == IR_OP_CAST
        || def->op == IR_OP_NOMINAL_CAST) return call_reference(call_source(def, 0), depth + 1);
    if (def->op == IR_OP_LOAD) {
        ir_value_t *address = call_source(def, 0);
        ir_instr_t *allocation = address ? address->def : nullptr;
        if (!allocation || (allocation->op != IR_OP_ALLOCA && allocation->op != IR_OP_ALLOC)) return nullptr;
        ir_func_t *function = def->block->owner;
        if (!call_storage_confined(address, function)) return nullptr;
        ir_func_t *result = nullptr;
        for (uint32_t b = 0; b < function->n_blocks; b++)
            for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *store = function->blocks[b]->instrs[i];
                if (store->op != IR_OP_STORE || call_source(store, 0) != address) continue;
                ir_func_t *candidate = call_reference(call_source(store, 1), depth + 1);
                if (!candidate || (result && result != candidate)) return nullptr;
                result = candidate;
            }
        return result;
    }
    return nullptr;
}

static bool call_coverage_error(call_context_t *, ir_instr_t *, const char *);

static bool
call_callbacks(call_context_t *state, th_type *type,
               core_list_t(call_callback_t) *targets, bool *opaque)
{
    core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
    n00bb_unit_bodies(state->analysis, &functions);
    bool ok = true;
    *opaque = false;
    for (size_t f = 0; f < functions.len; f++) {
        ir_func_t *function = functions.data[f];
        for (uint32_t b = 0; b < function->n_blocks; b++)
            for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *creation = function->blocks[b]->instrs[i];
                if (creation->op != IR_OP_CALLBACK_CREATE || !creation->dest
                    || !th_same_type(type, creation->dest->type)) continue;
                th_type *signature = nullptr;
                th_type *setup = nullptr;
                bool contract = ir_instr_callback_contract(creation, nullptr, &signature, &setup);
                uint32_t handler_slot = setup ? 1 : 0;
                ir_value_t *handler = creation->n_operands > handler_slot
                    ? ir_operand_value(&creation->operands[handler_slot]) : nullptr;
                for (unsigned d = 0; handler && handler->def && d < 32; d++) {
                    ir_instr_t *def = handler->def;
                    if ((def->op != IR_OP_RETAIN_REF && def->op != IR_OP_COPY) || !def->n_operands) break;
                    handler = ir_operand_value(&def->operands[0]);
                }
                if (!handler || handler->kind != IR_VAL_FUNC
                    || !contract) {
                    *opaque = true;
                    continue;
                }
                bool found = false;
                for (size_t t = 0; t < targets->len; t++)
                    if (targets->data[t].handler == handler->owner
                        && th_same_type(targets->data[t].signature, signature)) found = true;
                if (!found) core_list_push(*targets, ((call_callback_t){handler->owner, signature, setup != nullptr}));
            }
    }
    core_list_free(functions);
    return ok;
}

static ir_func_t *
call_origin(n00bb_link_analysis_t *analysis, ir_func_t *function)
{
    for (size_t depth = 0; function && depth < 128; depth++) {
        bool specialized = false;
        for (size_t s = 0; s < analysis->specializations.len; s++) {
            n00bb_specialization_t *item = &analysis->specializations.data[s];
            ir_func_t *generic = n00bb_cached_body(item->generic);
            if (n00bb_cached_body(item->instance) != function || generic == function) continue;
            function = generic;
            specialized = true;
            break;
        }
        if (specialized) continue;
        ir_annot_t *origin = ir_annot_get(&function->annots, N00BB_WRAP_CALL_ORIGIN_KEY);
        if (!origin) origin = ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
        if (!origin || origin->kind != IR_ANNOT_VALUE || !origin->v) break;
        function = origin->v->owner;
    }
    return function;
}

static bool
call_overridden(call_context_t *state, ir_instr_t *call)
{
    if (state->explicit_scope) return false;
    ir_annot_t *scope = ir_annot_get(&call->annots, N00BB_WRAP_SCOPES_KEY);
    th_type *contexts = scope && scope->kind == IR_ANNOT_TYPE ? scope->t
        : scope && scope->kind == IR_ANNOT_VALUE && scope->v ? scope->v->type : nullptr;
    contexts = contexts ? th_resolve(contexts) : nullptr;
    if (!contexts || th_kind_of(contexts) != TH_RECORD) return false;
    for (size_t c = 0; c < th_record_len(contexts); c++) {
        th_type *layer = th_record_member(contexts, c)->type;
        bool same = false;
        for (size_t depth = 0; layer && depth < 64; depth++) {
            const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(
                n00bb_nominal_symbol(state->analysis, layer, nullptr));
            if (!wrapper) break;
            same |= wrapper->symbol == state->wrapper->symbol;
            const th_arg *inner = th_named_arg(th_resolve(layer), 0);
            layer = inner ? inner->type : nullptr;
        }
        if (same && layer && th_env_implements(ir_ctx_types(state->analysis->ir_context), layer,
                CORE_STRING_STATIC("sys.internal.wrapping.Detour_Scope"))) return true;
    }
    return false;
}

static bool
call_clause_available(call_context_t *state, const n00bb_wrap_clause_t *clause)
{
    return clause->attachment == N00BB_WRAP_CALL
        && clause->storage == N00BB_STORAGE_NONE
        && (!state->execution_only
            || core_string_eq(clause->scope, CORE_STRING_STATIC("execution")));
}

static bool
call_clause_in_body(call_context_t *state, const n00bb_wrap_clause_t *clause,
                    ir_func_t *caller)
{
    return call_clause_available(state, clause)
        && (!core_string_eq(clause->scope, CORE_STRING_STATIC("body"))
            || call_origin(state->analysis, caller) == state->root);
}

static bool
call_handler_excluded(call_context_t *state, ir_func_t *function)
{
    ir_annot_t *handler = ir_annot_get(&function->annots, N00BB_WRAP_HANDLER_TYPE_KEY);
    if (!handler || state->explicit_scope) return false;
    th_type *type = state->wrapped;
    bool parent = false;
    while (type && n00bb_wrap_declaration(n00bb_nominal_symbol(state->analysis, type, nullptr))) {
        if (th_same_type(th_resolve(type), th_resolve(handler->t))) return !parent;
        const th_arg *inner = th_named_arg(th_resolve(type), 0);
        type = inner ? inner->type : nullptr;
        parent = true;
    }
    return true;
}

static bool
call_selected(call_context_t *state, ir_func_t *caller, ir_instr_t *call,
               ir_func_t *target, const n00bb_wrap_clause_t **selected)
{
    *selected = nullptr;
    if (ir_annot_get(&call->annots, N00BB_WRAP_CHAIN_KEY)
        || call_handler_excluded(state, caller)
        || ir_annot_get(&target->annots, N00BB_WRAP_HANDLER_TYPE_KEY)) return true;
    for (size_t c = 0; c < state->wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &state->wrapper->clauses[c];
        if (!call_clause_in_body(state, clause, caller)) continue;
        bool matches = false;
        if (!n00bb_call_clause_matches(state->analysis, state->wrapper, clause,
                call_origin(state->analysis, target), ir_annot_get(&target->annots, N00BB_WRAP_CALL_SIGNATURE_KEY)
                    ? ir_annot_get(&target->annots, N00BB_WRAP_CALL_SIGNATURE_KEY)->t : ir_instr_call_signature(call), state->inner,
                state->summaries, call, &matches)) return false;
        if (!matches) continue;
        if (*selected) {
            core_translation_unit_t *unit = unit_for_symbol(state->analysis->grammar,
                &state->analysis->units, state->wrapper->symbol);
            return n00bb_wrap_error(unit, clause->node, false,
                CORE_STRING_STATIC("multiple wrapper clauses match this call; clause order does not choose one"));
        }
        *selected = clause;
    }
    return true;
}

static bool
call_potential(call_context_t *state, ir_func_t *caller, ir_instr_t *call,
               ir_func_t *target, bool *answer)
{
    *answer = false;
    if (ir_annot_get(&call->annots, N00BB_WRAP_CHAIN_KEY)
        || call_handler_excluded(state, caller)
        || ir_annot_get(&target->annots, N00BB_WRAP_HANDLER_TYPE_KEY)) return true;
    core_translation_unit_t *unit = unit_for_symbol(state->analysis->grammar,
        &state->analysis->units, state->wrapper->symbol);
    for (size_t c = 0; c < state->wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &state->wrapper->clauses[c];
        if (!call_clause_in_body(state, clause, caller)) continue;
        bool named = !clause->target;
        if (clause->target && !n00bb_wrapper_named_target(state->analysis, unit,
                child_nt(state->analysis->grammar, clause->target, CORE_STRING_STATIC("dotted-name")),
                call_origin(state->analysis, target), &named)) return false;
        *answer |= named;
    }
    return true;
}

static bool
call_reachable(call_context_t *state, ir_func_t *function, bool *answer)
{
    function = function ? n00bb_cached_body(function) : nullptr;
    *answer = false;
    if (!state->ordinary_calls) return true;
    if (!function || !function->n_blocks || n00bb_axiom_of_function(function)) return true;
    for (size_t i = 0; i < state->reach.len; i++)
        if (state->reach.data[i].function == function
            && state->reach.data[i].execution_only == state->execution_only) {
            *answer = state->reach.data[i].reachable;
            return true;
        }
    bool helpers = false;
    for (size_t c = 0; c < state->wrapper->clause_count; c++)
        helpers |= state->wrapper->clauses[c].attachment == N00BB_WRAP_CALL
            && !core_string_eq(state->wrapper->clauses[c].scope, CORE_STRING_STATIC("body"));
    core_list_t(n00bb_ir_func_ptr_t) pending = core_list_new(n00bb_ir_func_ptr_t);
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    core_list_push(pending, function);
    bool ok = true;
    for (size_t f = 0; ok && !*answer && f < pending.len; f++) {
        ir_func_t *current = n00bb_cached_body(pending.data[f]);
        if (!current || !current->n_blocks || n00bb_axiom_of_function(current)
            || !core_dict_add(&seen, current, current)) continue;
        bool handler = call_handler_excluded(state, current);
        bool prefix = ir_annot_get(&current->annots, N00BB_WRAP_HANDLER_TYPE_KEY) || ir_annot_get(&current->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
        for (uint32_t b = 0; ok && !*answer && b < current->n_blocks; b++)
            for (uint32_t i = 0; ok && !*answer && i < current->blocks[b]->n_instrs; i++) {
                ir_instr_t *call = current->blocks[b]->instrs[i];
                if (call_overridden(state, call)) continue;
                if (call->op == IR_OP_CALLBACK_INVOKE && helpers && !handler) {
                    core_list_t(call_callback_t) targets = core_list_new(call_callback_t);
                    ir_value_t *value = call->n_operands ? ir_operand_value(&call->operands[0]) : nullptr;
                    bool opaque = false;
                    ok = value && call_callbacks(state, value->type, &targets, &opaque);
                    bool execution = false;
                    for (size_t c = 0; c < state->wrapper->clause_count; c++)
                        execution |= state->wrapper->clauses[c].attachment == N00BB_WRAP_CALL
                            && core_string_eq(state->wrapper->clauses[c].scope, CORE_STRING_STATIC("execution"));
                    if (execution && (opaque || !targets.len)) *answer = true;
                    for (size_t t = 0; t < targets.len; t++) core_list_push(pending, targets.data[t].handler);
                    core_list_free(targets);
                    continue;
                }
                if (call->op != IR_OP_CALL) continue;
                bool chain = ir_annot_get(&call->annots, N00BB_WRAP_CHAIN_KEY) != nullptr;
                if (handler && !chain) continue;
                ir_func_t *target = n00bb_direct_call_target(call);
                if (!target) target = call_reference(call_source(call, 0), 0);
                if (!target) { if (helpers) *answer = true; continue; }
                if (!chain && ir_annot_get(&target->annots, N00BB_WRAP_OPERATION_TYPE_KEY)
                    && !ir_annot_get(&target->annots, N00BB_WRAP_CALL_TARGET_KEY)) continue;
                ok = call_potential(state, current, call, target, answer);
                if (ok && !*answer && (helpers || prefix)) core_list_push(pending, target);
            }
    }
    core_dict_free(&seen);
    core_list_free(pending);
    if (ok) core_list_push(state->reach, ((call_reach_t){.function = function, .reachable = *answer, .execution_only = state->execution_only}));
    return ok;
}

static th_type *
call_signature(th_ctx *types, th_type *signature, th_type *context)
{
    signature = th_resolve(signature);
    core_list_t(th_param) parameters = core_list_new(th_param);
    for (size_t p = 0; p < th_func_nparams(signature); p++) core_list_push(parameters, *th_func_param(signature, p));
    core_list_push(parameters, ((th_param){.mode = TH_IN, .type = context}));
    th_type *result = th_func_with_error(types, th_func_ret(signature), th_func_error(signature),
        parameters.data, parameters.len, nullptr, nullptr, 0);
    core_list_free(parameters);
    return result;
}

static bool
call_return(ir_lower_context_t *context, ir_value_t *result, th_type *signature)
{
    ir_span_t span = context->function->span;
    th_type *error = th_func_error(th_resolve(signature));
    bool ok = result != nullptr;
    if (ok && error && !th_is_nil(th_resolve(error))) {
        n00bb_lower_context_t *lower = context->user;
        ir_block_t *success = n00bb_branch_block(context, lower, "detour_success");
        ir_block_t *failure = n00bb_branch_block(context, lower, "detour_failure");
        ok = success && failure && n00bb_branch_on_outcome(context, result, success, failure, span);
        context->block = failure;
        ir_value_t *payload = ok ? n00bb_emit_outcome_payload(context, result,
            CORE_STRING_STATIC("error"), error, span) : nullptr;
        ir_instr_t *fail = payload ? ir_instr_add(context->block, IR_OP_FAIL) : nullptr;
        ok = fail && ir_instr_operand_value(fail, payload);
        context->block = success;
        result = ok ? n00bb_emit_outcome_payload(context, result,
            CORE_STRING_STATIC("ok"), th_func_ret(th_resolve(signature)), span) : nullptr;
    }
    ir_instr_t *ret = ok && result ? ir_instr_add(context->block, IR_OP_RETURN) : nullptr;
    return ret && ir_instr_operand_value(ret, result);
}

static ir_func_t *call_copy(call_context_t *state, ir_func_t *source, th_type *signature, ir_instr_t *site, ir_value_t *context);
static bool call_rewrite_callback(call_context_t *, ir_func_t *, ir_instr_t *, ir_value_t *);

static bool
call_storage_target(call_context_t *state, ir_instr_t *call, ir_func_t *target)
{
    target = n00bb_cached_body(target);
    if (!state->storage || !target || !target->n_blocks || n00bb_axiom_of_function(target)) return false;
    ir_summary_t *summary = state->summaries ? ir_summary_for(state->summaries, target) : nullptr;
    uint64_t relevant = IR_SUMMARY_MAY_ALLOCATE | IR_SUMMARY_CALLS_UNKNOWN
        | IR_SUMMARY_CALLS_FINALIZERS | IR_SUMMARY_FINALIZES_PARAMS | IR_SEFFECT_WRITES_NONLOCAL;
    if (summary && !(ir_summary_effect_bits(summary) & relevant)) {
        bool carries_storage = false;
        for (uint32_t p = 0; p < target->n_params; p++)
            carries_storage |= (n00bb_parameter_role(target, summary, p)
                & (N00BB_ROLE_WRITES | N00BB_ROLE_LENDS)) != 0;
        if (!carries_storage) return false;
    }
    (void)call;
    return state->bootstrap || !core_string_eq(n00bb_function_root(target->name), CORE_STRING_STATIC("__init"));
}

static bool
call_rewrite(call_context_t *state, ir_func_t *function, ir_value_t *context, ir_instr_t *only)
{
    bool handler = call_handler_excluded(state, function);
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *call = function->blocks[b]->instrs[i];
            if (only && call != only) continue;
            if (n00bb_storage_protocol_instruction(call)) continue;
            if (call_overridden(state, call)) continue;
            if (call->op == IR_OP_CALLBACK_INVOKE) {
                if (state->ordinary_calls && (!handler || only) && !call_rewrite_callback(state, function, call, context)) return false;
                continue;
            }
            if (call->op != IR_OP_CALL) continue;
            bool chain = ir_annot_get(&call->annots, N00BB_WRAP_CHAIN_KEY) != nullptr;
            if (handler && !chain && !only) continue;
            ir_func_t *target = n00bb_direct_call_target(call);
            if (!target) target = call_reference(call_source(call, 0), 0);
            if (!target) {
                bool implementation = false;
                bool execution = false;
                for (size_t c = 0; c < state->wrapper->clause_count; c++) {
                    const n00bb_wrap_clause_t *clause = &state->wrapper->clauses[c];
                    if (clause->attachment != N00BB_WRAP_CALL || clause->storage != N00BB_STORAGE_NONE) continue;
                    implementation |= !core_string_eq(clause->scope, CORE_STRING_STATIC("body"));
                    execution |= core_string_eq(clause->scope, CORE_STRING_STATIC("execution"));
                }
                if (!implementation || (!execution && call_provenance(call_source(call, 0), 0) == CALL_EXTERNAL)) continue;
                return call_coverage_error(state, call,
                    "opaque indirect call coverage cannot be proved; scoped detours need an enumerable synchronous target");
            }
            ir_annot_t *wrapped = ir_annot_get(&target->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
            if (wrapped && !chain && !ir_annot_get(&target->annots, N00BB_WRAP_CALL_TARGET_KEY)) continue;
            const n00bb_wrap_clause_t *selected = nullptr;
            if (!call_selected(state, function, call, target, &selected)) return false;
            bool reachable = call_storage_target(state, call, target);
            if (!selected && !reachable && !call_reachable(state, target, &reachable)) return false;
            if (!selected && !reachable) continue;
            th_type *signature = ir_instr_call_signature(call);
            if (!signature || !th_is_closed(ir_ctx_types(state->analysis->ir_context), signature)) return false;
            ir_func_t *previous = ir_annot_get(&target->annots, N00BB_WRAP_CALL_TARGET_KEY) ? target : nullptr;
            ir_annot_t *raw = chain || (selected && previous)
                ? ir_annot_get(&target->annots, N00BB_WRAP_ENTRY_BODY_KEY) : nullptr;
            if (raw && raw->kind == IR_ANNOT_VALUE && raw->v) target = raw->v->owner;
            ir_func_t *continuation = call_copy(state, target, signature, call, context);
            if (!continuation) return false;
            ir_func_t *replacement = continuation;
            if (selected) {
                core_buffer_t name = {0};
                core_buffer_printf(&name, "$wrap_call_%.*s_%zu", (int)state->operation->name.u8_bytes,
                    state->operation->name.data, ir_func_count(state->operation->owner));
                ir_annot_t *public = ir_annot_get(&target->annots, N00BB_WRAP_CALL_SIGNATURE_KEY);
                th_type *public_signature = public ? public->t : signature;
                ir_func_t *semantic = call_origin(state->analysis, target);
                th_type *type = call_signature(ir_ctx_types(state->analysis->ir_context), signature, state->wrapped);
                replacement = ir_func_add(state->operation->owner, core_buffer_string(&name), type, IR_LINK_INTERNAL);
                core_buffer_release(&name);
                if (!replacement) return false;
                replacement->span = call->span;
                replacement->span.implied = true;
                if (!n00bb_wrapper_parameters(replacement, signature, "$arg_")) return false;
                for (uint32_t p = 0; p < th_func_nparams(signature); p++)
                    if (ir_func_parameter_is_optional(target, p)
                        && !ir_func_set_parameter_optional(replacement, p, true)) return false;
                if (!ir_param_add(replacement, CORE_STRING_STATIC("_$wrap_context"), state->wrapped)
                    || !ir_func_set_callable_contract(replacement, type)
                    || !ir_annot_set(state->analysis->ir_context, &replacement->annots,
                        (ir_annot_t){.key = N00BB_WRAP_OPERATION_TYPE_KEY, .kind = IR_ANNOT_TYPE, .t = state->wrapped})
                    || !ir_annot_set(state->analysis->ir_context, &replacement->annots,
                        (ir_annot_t){.key = N00BB_WRAP_OPERATION_TARGET_KEY, .kind = IR_ANNOT_VALUE,
                            .v = ir_func_address(semantic->owner, semantic)})
                    || !ir_annot_set(state->analysis->ir_context, &replacement->annots,
                        (ir_annot_t){.key = N00BB_WRAP_CALL_TARGET_KEY, .kind = IR_ANNOT_VALUE,
                            .v = ir_func_address(semantic->owner, semantic)})
                    || !ir_annot_set(state->analysis->ir_context, &replacement->annots,
                        (ir_annot_t){.key = N00BB_WRAP_CALL_SIGNATURE_KEY, .kind = IR_ANNOT_TYPE, .t = public_signature})
                    || !ir_annot_set(state->analysis->ir_context, &replacement->annots,
                        (ir_annot_t){.key = N00BB_WRAP_PARTICIPANT_KEY, .kind = IR_ANNOT_INT,
                            .i = {.mag = th_func_nparams(signature)}})
                    || (previous && !ir_annot_set(state->analysis->ir_context, &replacement->annots,
                        (ir_annot_t){.key = N00BB_WRAP_BOUND_TARGET_KEY, .kind = IR_ANNOT_VALUE,
                            .v = ir_func_address(previous->owner, previous)}))
                    || !n00bb_emit_call_interceptor(state->analysis, replacement, state->wrapper, selected, continuation)) return false;
            }
            call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE,
                .value = ir_func_address(replacement->owner, replacement)};
            if (!ir_instr_operand_value(call, context) || !ir_instr_set_call_signature(call, replacement->type)) return false;
            if (!selected && state->storage && !state->ordinary_calls && !state->execution_only
                && !state->explicit_scope) {
                ir_func_t *requirement = n00bb_wrap_shadow_requirement(state->analysis, replacement);
                ir_annot_t *trait = requirement ? ir_annot_get(&requirement->annots, N00BB_WRAP_SHADOW_TRAIT_KEY) : nullptr;
                core_string_t name = {0};
                ir_func_t *bound = trait && th_trait_name(trait->t, &name)
                    ? n00bb_wrap_shadow_implementation(state->analysis, call_source(call, 1)->type,
                        name, CORE_STRING_STATIC("invoke")) : nullptr;
                if (!bound || bound != replacement) return false;
                call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE,
                    .value = ir_func_address(bound->owner, bound)};
            }
            ir_annots_t retained = {0};
            for (uint32_t a = 0; a < ir_annot_count(&call->annots); a++) {
                ir_annot_t *annotation = ir_annot_at(&call->annots, a);
                if (!core_string_eq(annotation->key, N00BB_WRAP_CHAIN_KEY)
                    && !ir_annot_set(state->analysis->ir_context, &retained, *annotation)) return false;
            }
            call->annots = retained;
            ir_instr_uses_changed(call);
            if (state->bootstrap && core_string_eq(n00bb_function_root(target->name), CORE_STRING_STATIC("__init"))
                && !n00bb_storage_initialize_call(state->analysis, call, context, signature)) return false;
            i = call->index;
        }
    return true;
}

static ir_func_t *
call_copy(call_context_t *state, ir_func_t *source, th_type *signature, ir_instr_t *site, ir_value_t *caller_context)
{
    (void)caller_context;
    size_t nparams = th_func_nparams(th_resolve(signature));
    uint8_t *provenance = core_alloc_array(uint8_t, nparams ? nparams : 1);
    ir_func_t **callees = core_alloc_array(ir_func_t *, nparams ? nparams : 1);
    if (!provenance || !callees) { core_free(provenance); core_free(callees); return nullptr; }
    bool shareable = state->storage && !state->ordinary_calls
        && !state->execution_only && !state->explicit_scope;
    for (size_t p = 0; p < nparams; p++) {
        ir_value_t *value = site ? call_source(site, p + 1) : nullptr;
        ir_class_t kind = value ? ir_machine_of(state->operation->owner, value->type).class : IR_CLASS_VOID;
        bool scalar = kind == IR_CLASS_SINT || kind == IR_CLASS_UINT || kind == IR_CLASS_FLOAT || kind == IR_CLASS_VOID;
        provenance[p] = value && !scalar ? call_provenance(value, 0) : CALL_EXTERNAL;
        callees[p] = call_reference(value, 0);
        if (!value) shareable = false;
    }
    source = n00bb_cached_body(source);
    for (size_t i = 0; i < state->copies.len; i++)
        if (state->copies.data[i].source == source
            && state->copies.data[i].execution_only == state->execution_only && th_same_type(state->copies.data[i].signature, signature)
            && !memcmp(state->copies.data[i].provenance, provenance, nparams)
            && !memcmp(state->copies.data[i].callees, callees, nparams * sizeof(*callees))) {
            core_free(callees);
            core_free(provenance);
            return state->copies.data[i].function;
        }
    core_translation_unit_t *unit = shareable ? n00bb_wrapper_root_unit(state->analysis) : nullptr;
    ir_module_t *owner = unit ? unit_module(tu_state(unit)) : state->operation->owner;
    th_ctx *types = ir_module_types(owner);
    th_type *shared_signature = shareable ? call_signature(types, signature, state->wrapped) : nullptr;
    core_buffer_t name = {0};
    if (shareable) {
        core_buffer_printf(&name, "$storage_helper_%016llx_%016llx_%016llx",
            (unsigned long long)ir_func_identity(source),
            (unsigned long long)th_hash(types, shared_signature),
            (unsigned long long)th_hash(types, state->storage_binding));
        for (size_t p = 0; p < nparams; p++)
            core_buffer_printf(&name, "_%u_%016llx", provenance[p],
                (unsigned long long)(callees[p] ? ir_func_identity(callees[p]) : 0));
        ir_func_t *existing = ir_func_find(owner, core_buffer_string(&name));
        if (existing) {
            core_buffer_release(&name);
            core_free(provenance);
            core_free(callees);
            ir_annot_t *binding = ir_annot_get(&existing->annots, N00BB_WRAP_STORAGE_BINDING_KEY);
            ir_annot_t *origin = ir_annot_get(&existing->annots, N00BB_WRAP_CALL_ORIGIN_KEY);
            return binding && binding->kind == IR_ANNOT_TYPE
                && th_same_type(binding->t, state->storage_binding)
                && origin && origin->kind == IR_ANNOT_VALUE && origin->v
                && ir_func_identity(origin->v->owner) == ir_func_identity(source)
                && th_same_type(existing->type, shared_signature) ? existing : nullptr;
        }
    } else core_buffer_printf(&name, "$wrap_context_%.*s_%zu", (int)state->operation->name.u8_bytes,
        state->operation->name.data, ir_func_count(owner));
    ir_func_t *copy = nullptr;
    bool body = source->n_blocks && !n00bb_axiom_of_function(source);
    if (body) {
        copy = n00bb_wrapper_clone(source, owner, core_buffer_string(&name), signature);
    } else {
        copy = ir_func_add(owner, core_buffer_string(&name), signature, IR_LINK_INTERNAL);
        if (!n00bb_wrapper_parameters(copy, signature, "$arg_")) copy = nullptr;
    }
    core_buffer_release(&name);
    if (!copy) { core_free(provenance); core_free(callees); return nullptr; }
    ir_annots_t retained = {0};
    for (uint32_t a = 0; a < ir_annot_count(&copy->annots); a++) {
        ir_annot_t *annotation = ir_annot_at(&copy->annots, a);
        if (n00bb_wrapper_clone_annotation(annotation->key)
            || core_string_eq(annotation->key, CORE_STRING_STATIC("n00bb.abi.native"))) continue;
        if (!ir_annot_set(state->analysis->ir_context, &retained, *annotation)) {
            core_free(provenance); core_free(callees); return nullptr;
        }
    }
    copy->annots = retained;
    core_translation_unit_t *definition = n00bb_unit_for_function(state->analysis, source);
    if (definition && !ir_annot_set(state->analysis->ir_context, &copy->annots,
        (ir_annot_t){.key = N00BB_WRAP_DEFINITION_KEY, .kind = IR_ANNOT_STR, .s = definition->module.identifier})) {
        core_free(provenance); core_free(callees); return nullptr;
    }
    for (uint32_t b = 0; b < copy->n_blocks; b++)
        for (uint32_t i = 0; i < copy->blocks[b]->n_instrs; i++) {
            ir_instr_t *instruction = copy->blocks[b]->instrs[i];
            for (uint32_t o = 0; o < instruction->n_operands; o++) {
                ir_value_t *value = ir_operand_value(&instruction->operands[o]);
                if (!value || value->kind != IR_VAL_FUNC) continue;
                ir_func_t *target = value->owner == copy ? source : value->owner;
                ir_annot_t *native = ir_annot_get(&target->annots, CORE_STRING_STATIC("n00bb.abi.native"));
                bool requirement = instruction->op == IR_OP_TRAIT_METHOD && o == 3;
                if ((native || requirement) && target->owner != owner) {
                    ir_func_t *local = ir_func_find(owner, target->name);
                    if (!local) local = ir_func_add(owner, target->name,
                        th_type_clone(types, target->type), IR_LINK_EXTERN);
                    if (!local || (native && !ir_annot_set(state->analysis->ir_context, &local->annots, *native))
                        || (requirement && !ir_func_set_callable_contract(local,
                            th_type_clone(types, ir_func_callable_contract(target))))) {
                        core_free(provenance); core_free(callees); return nullptr;
                    }
                    target = local;
                } else if (value->owner != copy) continue;
                ir_value_t *replacement = th_kind_of(th_resolve(value->type)) == TH_INDIRECTION
                    ? ir_func_reference(target->owner, target) : ir_func_address(target->owner, target);
                if (!replacement) { core_free(provenance); core_free(callees); return nullptr; }
                replacement->type = ir_type_intern(owner, value->type);
                instruction->operands[o] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = replacement};
                ir_instr_use_added(instruction, o);
            }
        }
    copy->type = ir_type_intern(owner, shared_signature ? shared_signature
        : call_signature(types, signature, state->wrapped));
    if (!ir_func_set_callable_contract(copy, copy->type)
        || !ir_param_add(copy, CORE_STRING_STATIC("_$wrap_context"), state->wrapped)
        || !ir_annot_set(state->analysis->ir_context, &copy->annots,
            (ir_annot_t){.key = N00BB_WRAP_CALL_ORIGIN_KEY, .kind = IR_ANNOT_VALUE,
                .v = ir_func_address(source->owner, source)})) {
        core_free(provenance); core_free(callees); return nullptr;
    }
    copy->linkage = IR_LINK_INTERNAL;
    copy->span.implied = true;
    copy->span.file = source->span.file < 0 ? source->span.file
        : ir_file_add(owner, ir_file_path(source->owner, source->span.file));
    for (uint32_t b = 0; body && b < copy->n_blocks; b++)
        for (uint32_t i = 0; i < copy->blocks[b]->n_instrs; i++) {
            ir_span_t *span = &copy->blocks[b]->instrs[i]->span;
            if (span->file >= 0) span->file = ir_file_add(owner, ir_file_path(source->owner, span->file));
        }
    for (size_t p = 0; p < nparams; p++)
        if (!ir_annot_set(state->analysis->ir_context, &copy->params[p]->annots,
                (ir_annot_t){.key = N00BB_WRAP_CALL_PROVENANCE_KEY, .kind = IR_ANNOT_INT,
                    .i = {.mag = provenance[p]}})) { core_free(provenance); core_free(callees); return nullptr; }
    for (size_t p = 0; p < nparams; p++)
        if (callees[p] && !ir_annot_set(state->analysis->ir_context, &copy->params[p]->annots,
                (ir_annot_t){.key = N00BB_WRAP_CALL_CALLEE_KEY, .kind = IR_ANNOT_VALUE,
                    .v = ir_func_address(callees[p]->owner, callees[p])})) {
            core_free(provenance); core_free(callees); return nullptr;
        }
    core_list_push(state->copies, ((call_copy_t){source, signature, copy, provenance, callees, state->execution_only}));
    ir_value_t *context = copy->params[copy->n_params - 1];
    if (state->storage_binding && (!ir_annot_set(state->analysis->ir_context, &context->annots,
            (ir_annot_t){.key = N00BB_WRAP_STORAGE_BINDING_KEY, .kind = IR_ANNOT_TYPE, .t = state->storage_binding})
        || !ir_annot_set(state->analysis->ir_context, &copy->annots,
            (ir_annot_t){.key = N00BB_WRAP_STORAGE_BINDING_KEY, .kind = IR_ANNOT_TYPE, .t = state->storage_binding}))) return nullptr;
    if (state->bootstrap && !ir_annot_set(state->analysis->ir_context, &copy->annots,
            (ir_annot_t){.key = N00BB_WRAP_STORAGE_CONTEXT_KEY, .kind = IR_ANNOT_VALUE, .v = context})) return nullptr;
    if (body) {
        if (!call_rewrite(state, copy, context, nullptr)
            || (state->storage && !n00bb_storage_method_body(state->analysis, copy, context)))
            return nullptr;
    } else {
        core_translation_unit_t *unit = n00bb_unit_for_function(state->analysis, state->operation);
        n00bb_lower_context_t *lower = n00bb_solved_lower_new(state->analysis, state->analysis->grammar, unit);
        ir_lower_context_t builder = {.module = owner, .function = copy,
            .block = ir_block_add(copy, CORE_STRING_STATIC("entry")), .user = lower, .reachable = true};
        ir_instr_t *call = builder.block ? ir_lower_emit_instruction(&builder, IR_OP_CALL, copy->span) : nullptr;
        bool ok = call && ir_lower_set_temp_dest(&builder, call, CORE_STRING_STATIC("__detoured_"),
            ir_call_outcome_type(owner, signature)) && ir_instr_operand_value(call, ir_func_address(source->owner, source))
            && ir_instr_set_call_signature(call, signature);
        for (uint32_t p = 0; ok && p + 1 < copy->n_params; p++) ok = ir_instr_operand_value(call, copy->params[p]);
        ok = ok && call_return(&builder, call->dest, signature);
        core_free(lower);
        if (!ok) return nullptr;
    }
    return copy;
}

static bool
call_coverage_error(call_context_t *state, ir_instr_t *site, const char *message)
{
    core_translation_unit_t *unit = n00bb_unit_for_function(state->analysis, state->operation);
    n00bb_report(core_translation_unit_diagnostics(unit), unit, N00B_DIAG_WRAPPER_UNSUPPORTED,
        n00bb_span_location(site->span), N00B_TEXT_WRAPPER_DETAIL,
        N00BB_ARGS(ARG_TEXT(core_string_from_cstr(message))));
    return false;
}

static bool
call_rewrite_callback(call_context_t *state, ir_func_t *caller, ir_instr_t *site, ir_value_t *context)
{
    bool helpers = false;
    bool execution = false;
    for (size_t c = 0; c < state->wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &state->wrapper->clauses[c];
        if (!call_clause_available(state, clause)) continue;
        helpers |= !core_string_eq(clause->scope, CORE_STRING_STATIC("body"));
        execution |= core_string_eq(clause->scope, CORE_STRING_STATIC("execution"));
    }
    if (!helpers) return true;
    ir_value_t *callback = site->n_operands ? ir_operand_value(&site->operands[0]) : nullptr;
    uint8_t provenance = call_provenance(callback, 0);
    if (!execution && provenance == CALL_EXTERNAL) return true;
    if (!execution && provenance != CALL_OWNED)
        return call_coverage_error(state, site, "callable provenance is mixed or unknown; choose execution scope or make the callback boundary explicit");
    core_list_t(call_callback_t) targets = core_list_new(call_callback_t);
    bool opaque = false;
    bool ok = callback && call_callbacks(state, callback->type, &targets, &opaque);
    if (!ok || opaque || !targets.len) {
        core_list_free(targets);
        return call_coverage_error(state, site, "opaque callback coverage cannot be proved; scoped detours need enumerable synchronous handler targets");
    }
    th_type *public = th_resolve(ir_instr_call_signature(site));
    th_ctx *types = ir_module_types(state->operation->owner);
    core_list_t(th_param) params = core_list_new(th_param);
    core_list_push(params, ((th_param){.mode = TH_IN, .type = callback->type}));
    for (size_t p = 0; p < th_func_nparams(public); p++) core_list_push(params, *th_func_param(public, p));
    core_list_push(params, ((th_param){.mode = TH_IN, .type = state->wrapped}));
    th_type *signature = th_func_with_error(types, th_func_ret(public), th_func_error(public),
        params.data, params.len, nullptr, nullptr, 0);
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_callback_%zu", ir_func_count(state->operation->owner));
    ir_func_t *dispatch = signature ? ir_func_add(state->operation->owner, core_buffer_string(&name), signature, IR_LINK_INTERNAL) : nullptr;
    core_buffer_release(&name);
    ok = n00bb_wrapper_parameters(dispatch, signature, "$arg_");
    core_list_free(params);
    core_translation_unit_t *unit = n00bb_unit_for_function(state->analysis, state->operation);
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(state->analysis, state->analysis->grammar, unit);
    ir_lower_context_t builder = {.module = state->operation->owner, .function = dispatch,
        .block = dispatch ? ir_block_add(dispatch, CORE_STRING_STATIC("entry")) : nullptr,
        .user = lower, .reachable = true};
    if (dispatch) dispatch->span = site->span;
    ir_instr_t *index = builder.block ? ir_lower_emit_instruction(&builder, IR_OP_EXTRACT_INDEX, site->span) : nullptr;
    ok = ok && index && ir_func_set_callable_contract(dispatch, signature)
        && ir_lower_set_temp_dest(&builder, index, CORE_STRING_STATIC("__callback_index_"), th_name(types, CORE_STRING_STATIC("u32")))
        && ir_instr_operand_value(index, dispatch->params[0]) && ir_instr_operand_int(index, 0);
    for (size_t t = 0; ok && t < targets.len; t++) {
        call_callback_t target = targets.data[t];
        if (!th_is_closed(types, target.signature)) {
            ok = call_coverage_error(state, site, "callback handler contract must be concrete for scoped interception");
            break;
        }
        bool execution_only = state->execution_only;
        state->execution_only |= provenance != CALL_OWNED;
        ir_func_t *copy = call_copy(state, target.handler, target.signature, nullptr, context);
        state->execution_only = execution_only;
        ir_instr_t *candidate = copy ? ir_lower_emit_instruction(&builder, IR_OP_FUNCTION_INDEX, site->span) : nullptr;
        ok = candidate && ir_lower_set_temp_dest(&builder, candidate, CORE_STRING_STATIC("__callback_target_"),
                th_name(types, CORE_STRING_STATIC("u32")))
            && ir_instr_operand_value(candidate, ir_func_address(target.handler->owner, target.handler));
        ir_value_t *same = ok ? n00bb_emit_binary_ir(&builder, IR_OP_EQ,
            th_name(types, CORE_STRING_STATIC("bool")), index->dest, candidate->dest, site->span) : nullptr;
        ir_block_t *selected = same ? ir_block_add(dispatch, CORE_STRING_STATIC("callback_selected")) : nullptr;
        ir_block_t *next = selected ? ir_block_add(dispatch, CORE_STRING_STATIC("callback_other")) : nullptr;
        ok = next && n00bb_emit_branch(&builder, same, selected, next, site->span);
        builder.block = selected;
        ir_value_t *environment = nullptr;
        if (ok && target.stateful) {
            ir_instr_t *extract = ir_lower_emit_instruction(&builder, IR_OP_EXTRACT_INDEX, site->span);
            ir_instr_t *cast = nullptr;
            th_type *bytes = th_ind(types, 0, th_name(types, CORE_STRING_STATIC("byte")));
            ok = extract && ir_lower_set_temp_dest(&builder, extract, CORE_STRING_STATIC("__callback_environment_"), bytes)
                && ir_instr_operand_value(extract, dispatch->params[0]) && ir_instr_operand_int(extract, 2);
            if (ok) cast = ir_lower_emit_instruction(&builder, IR_OP_NOMINAL_CAST, site->span);
            ok = cast && ir_lower_set_temp_dest(&builder, cast, CORE_STRING_STATIC("__callback_state_"), copy->params[0]->type)
                && ir_instr_operand_value(cast, extract->dest);
            if (ok) environment = cast->dest;
        }
        ir_instr_t *invoke = ok ? ir_lower_emit_instruction(&builder, IR_OP_CALL, site->span) : nullptr;
        ok = invoke && ir_lower_set_temp_dest(&builder, invoke, CORE_STRING_STATIC("__callback_result_"),
                ir_call_outcome_type(builder.module, copy->type))
            && ir_instr_operand_value(invoke, ir_func_address(copy->owner, copy))
            && ir_instr_set_call_signature(invoke, copy->type);
        if (ok && environment) ok = ir_instr_operand_value(invoke, environment);
        for (uint32_t p = 1; ok && p + 1 < dispatch->n_params; p++) ok = ir_instr_operand_value(invoke, dispatch->params[p]);
        ok = ok && ir_instr_operand_value(invoke, dispatch->params[dispatch->n_params - 1])
            && call_return(&builder, invoke->dest, public);
        builder.block = next;
    }
    ir_instr_t *trap = ok ? ir_instr_add(builder.block, IR_OP_TRAP) : nullptr;
    ok = trap && n00bb_describe_failure(lower, trap, N00BB_FAILURE_PANIC,
        CORE_STRING_STATIC("callback target violates the scoped detour coverage contract"), (core_string_t){0});
    core_free(lower);
    core_list_free(targets);
    if (!ok) return false;
    size_t n = site->n_operands;
    ir_operand_t *arguments = core_alloc_array(ir_operand_t, n);
    if (!arguments) return false;
    memcpy(arguments, site->operands, n * sizeof(*arguments));
    site->op = IR_OP_CALL;
    site->n_operands = 0;
    ok = ir_instr_operand_value(site, ir_func_address(dispatch->owner, dispatch));
    for (size_t o = 0; ok && o < n; o++) {
        ir_value_t *value = ir_operand_value(&arguments[o]);
        ok = value && ir_instr_operand_value(site, value);
    }
    core_free(arguments);
    ok = ok && ir_instr_operand_value(site, context) && ir_instr_set_call_signature(site, signature);
    ir_instr_uses_changed(site);
    (void)caller;
    return ok;
}

static bool
uses_marked_sinks(const n00bb_wrap_declaration_t *wrapper)
{
    for (size_t c = 0; c < wrapper->clause_count; c++)
        if (n00bb_wrap_mentions(wrapper->clauses[c].predicate, CORE_STRING_STATIC("marked_sink"))) return true;
    return false;
}

static bool
prepare_marked_sinks(n00bb_link_analysis_t *analysis, const n00bb_wrap_declaration_t *wrapper,
                     ir_summaries_t *summaries)
{
    return !uses_marked_sinks(wrapper) || n00bb_prepare_marked_sinks(analysis, summaries);
}

bool
n00bb_weave_internal_calls(n00bb_link_analysis_t *analysis, ir_func_t *operation,
                          const n00bb_wrap_declaration_t *wrapper, ir_summaries_t *summaries)
{
    if (ir_annot_get(&operation->annots, N00BB_WRAP_CALL_TARGET_KEY)
        || ir_annot_bool(&operation->annots, N00BB_WRAP_CALLS_WOVEN_KEY)) return true;
    bool calls = false, storage = false;
    for (size_t c = 0; c < wrapper->clause_count; c++) {
        calls |= wrapper->clauses[c].attachment == N00BB_WRAP_CALL
            && wrapper->clauses[c].storage == N00BB_STORAGE_NONE;
        storage |= wrapper->clauses[c].storage != N00BB_STORAGE_NONE
            && !n00bb_wrap_constructor(&wrapper->clauses[c]);
    }
    bool ordinary_calls = calls;
    calls |= storage;
    if (!calls) return true;
    if (!prepare_marked_sinks(analysis, wrapper, summaries)) return false;
    ir_annot_t *wrapped = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
    const th_arg *inner = wrapped ? th_named_arg(th_resolve(wrapped->t), 0) : nullptr;
    uint32_t participant = n00bb_wrapper_participant(operation);
    if (!inner || participant >= operation->n_params) return false;
    ir_value_t *context = storage && !ordinary_calls
        ? n00bb_storage_method_context(analysis, operation, operation->params[participant])
        : operation->params[participant];
    if (!context) return false;
    call_context_t state = {.analysis = analysis, .operation = operation, .root = call_origin(analysis, operation),
        .wrapper = wrapper, .wrapped = context->type, .storage_binding = n00bb_storage_binding(context),
        .inner = inner->type, .summaries = summaries,
        .storage = storage, .ordinary_calls = ordinary_calls, .copies = core_list_new(call_copy_t),
        .reach = core_list_new(call_reach_t)};
    bool profile = n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE);
    double started = profile ? n00bb_profile_seconds() : 0;
    core_string_t module = ir_module_name(operation->owner);
    if (profile) fprintf(stderr, "PROFILE wrapper-copy-begin %.*s %.*s.%.*s\n",
        (int)wrapper->symbol->name.u8_bytes, wrapper->symbol->name.data,
        (int)module.u8_bytes, module.data, (int)operation->name.u8_bytes, operation->name.data);
    bool ok = call_rewrite(&state, operation, context, nullptr);
    if (profile) fprintf(stderr, "PROFILE wrapper-copy-end %.3f copies=%zu %.*s %.*s.%.*s\n",
        n00bb_profile_seconds() - started, state.copies.len,
        (int)wrapper->symbol->name.u8_bytes, wrapper->symbol->name.data,
        (int)module.u8_bytes, module.data, (int)operation->name.u8_bytes, operation->name.data);
    for (size_t c = 0; c < state.copies.len; c++) {
        core_free(state.copies.data[c].provenance);
        core_free(state.copies.data[c].callees);
    }
    core_list_free(state.copies);
    core_list_free(state.reach);
    return ok && ir_annot_set_bool(analysis->ir_context, &operation->annots, N00BB_WRAP_CALLS_WOVEN_KEY, true);
}

bool
n00bb_weave_storage_constructor(n00bb_link_analysis_t *analysis, ir_instr_t *call, ir_value_t *policy)
{
    th_type *binding = n00bb_storage_binding(policy);
    th_type *witness = binding ? th_record_lookup(th_resolve(binding), CORE_STRING_STATIC("wrapper")) : nullptr;
    th_type *wrapped = witness ? th_ind_referent(th_option_item(witness)) : nullptr;
    const n00bb_wrap_declaration_t *wrapper = wrapped
        ? n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, wrapped, nullptr)) : nullptr;
    ir_func_t *target = n00bb_direct_call_target(call);
    th_type *signature = ir_instr_call_signature(call);
    if (!wrapper || !target || !signature) return false;
    bool detours = false;
    for (th_type *layer = binding; layer && th_kind_of(th_resolve(layer)) == TH_RECORD;
            layer = th_record_lookup(th_resolve(layer), CORE_STRING_STATIC("outer"))) {
        const n00bb_wrap_declaration_t *policy_wrapper = n00bb_storage_wrapper(analysis, layer);
        for (size_t c = 0; policy_wrapper && c < policy_wrapper->clause_count; c++)
            detours |= !n00bb_wrap_constructor(&policy_wrapper->clauses[c])
                && (policy_wrapper->clauses[c].storage != N00BB_STORAGE_NONE
                    || policy_wrapper->clauses[c].attachment == N00BB_WRAP_CALL);
    }
    if (!detours) return true;
    call_context_t state = {.analysis = analysis, .operation = call->block->owner,
        .root = call_origin(analysis, target), .wrapper = wrapper, .wrapped = policy->type, .storage_binding = binding,
        .storage = true, .bootstrap = true, .copies = core_list_new(call_copy_t),
        .reach = core_list_new(call_reach_t)};
    ir_func_t *copy = call_copy(&state, target, signature, call, policy);
    bool ok = copy && ir_instr_operand_value(call, policy) && ir_instr_set_call_signature(call, copy->type);
    if (ok) {
        call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = ir_func_address(copy->owner, copy)};
        ir_instr_uses_changed(call);
    }
    for (size_t c = 0; c < state.copies.len; c++) {
        core_free(state.copies.data[c].provenance);
        core_free(state.copies.data[c].callees);
    }
    core_list_free(state.copies);
    core_list_free(state.reach);
    return ok;
}

bool
n00bb_note_scoped_call(ir_lower_context_t *context, ir_instr_t *instruction)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_link_analysis_t *analysis = tu_state(lower->unit)->link_analysis;
    if (!analysis->has_wrappers || !lower->withs.len
        || (instruction->op != IR_OP_CALL && instruction->op != IR_OP_DISPATCH
            && instruction->op != IR_OP_CALLBACK_INVOKE && instruction->op != IR_OP_TRAIT_METHOD)
        || ir_annot_get(&instruction->annots, N00BB_WRAP_SCOPES_KEY)) return true;
    core_list_t(th_member) members = core_list_new(th_member);
    core_list_t(n00bb_ir_value_ptr_t) contexts = core_list_new(n00bb_ir_value_ptr_t);
    for (size_t w = 0; w < lower->withs.len; w++) {
        n00bb_with_frame_t *frame = &lower->withs.data[w];
        ir_span_t body = lower_span_for_tree(context, frame->body);
        if (instruction->span.start_byte < body.start_byte || instruction->span.start_byte >= body.end_byte) continue;
        for (size_t i = 0; i < frame->items.len; i++) {
            ir_value_t *value = frame->items.data[i].wrapper_context;
            if (!value) continue;
            th_type *type = th_resolve(value->type);
            if (th_kind_of(type) != TH_VAR
                && !n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, type, nullptr))) continue;
            core_buffer_t name = {0};
            core_buffer_printf(&name, "context_%020zu", members.len);
            core_list_push(members, ((th_member){.name = ir_strdup(lower->ir_context, core_buffer_string(&name)), .type = value->type}));
            core_list_push(contexts, value);
            core_buffer_release(&name);
        }
    }
    bool ok = true;
    if (members.len) {
        th_type *type = th_record(ir_module_types(context->module), members.data, members.len);
        ir_instr_t *pack = type ? ir_instr_insert(instruction->block, IR_OP_AGGREGATE, instruction->index) : nullptr;
        ok = pack && ir_lower_set_temp_dest(context, pack, CORE_STRING_STATIC("__wrap_scopes_"), type);
        if (pack) pack->span = instruction->span;
        for (size_t m = 0; ok && m < th_record_len(type); m++) {
            const th_member *field = th_record_member(type, m);
            for (size_t i = 0; ok && i < members.len; i++)
                if (core_string_eq(field->name, members.data[i].name)) ok = ir_instr_operand_value(pack, contexts.data[i]);
        }
        ok = ok && ir_annot_set(lower->ir_context, &instruction->annots,
            (ir_annot_t){.key = N00BB_WRAP_SCOPES_KEY, .kind = IR_ANNOT_VALUE, .v = pack->dest})
            && ir_annot_set_bool(lower->ir_context, &context->function->annots, N00BB_WRAP_SCOPES_KEY, true);
    }
    core_list_free(members);
    core_list_free(contexts);
    return ok;
}

static bool
call_scope_layers(n00bb_link_analysis_t *analysis, ir_func_t *function,
                  ir_instr_t *site, ir_value_t *value,
                  core_list_t(n00bb_ir_value_ptr_t) *layers)
{
    core_translation_unit_t *unit = n00bb_unit_for_function(analysis, function);
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_block_t *scratch = ir_block_add(function, CORE_STRING_STATIC("detour_contexts"));
    ir_lower_context_t builder = {.module = function->owner, .function = function,
        .block = scratch, .user = lower, .reachable = true};
    ir_span_t span = site->span;
    span.implied = true;
    bool ok = scratch != nullptr;
    for (size_t depth = 0; ok && value && depth < 64; depth++) {
        th_type *type = th_resolve(value->type);
        if (!n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, type, nullptr))) break;
        core_list_push(*layers, value);
        const th_arg *inner = th_named_arg(type, 0);
        if (!inner || !n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, inner->type, nullptr))) break;
        ir_value_t *place = n00bb_field_storage(&builder, value, CORE_STRING_STATIC("__wrap_inner"), inner->type, span);
        value = place ? n00bb_emit_indirect_read(&builder, place, inner->type, span) : nullptr;
        ok = value != nullptr;
    }
    while (ok && scratch->n_instrs) ok = ir_instr_move(scratch->instrs[0], site->block, site->index);
    ok = ok && ir_block_erase(scratch);
    core_free(lower);
    return ok;
}

bool
n00bb_weave_scoped_calls(n00bb_link_analysis_t *analysis, ir_summaries_t *previous)
{
    core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
    n00bb_unit_bodies(analysis, &functions);
    bool ok = true;
    ir_summaries_t *summaries = nullptr;
    for (size_t f = 0; ok && f < functions.len; f++) {
        ir_func_t *function = functions.data[f];
        if (!ir_annot_bool(&function->annots, N00BB_WRAP_SCOPES_KEY)) continue;
        for (uint32_t b = 0; ok && b < function->n_blocks; b++)
            for (uint32_t i = 0; ok && i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *call = function->blocks[b]->instrs[i];
                ir_annot_t *scopes = ir_annot_get(&call->annots, N00BB_WRAP_SCOPES_KEY);
                if (!scopes || scopes->kind != IR_ANNOT_VALUE || !scopes->v
                    || (call->op != IR_OP_CALL && call->op != IR_OP_CALLBACK_INVOKE)) continue;
                ir_value_t *pack = scopes->v;
                ir_instr_t *aggregate = pack->def;
                if (!aggregate || aggregate->op != IR_OP_AGGREGATE) { ok = false; break; }
                ir_annots_t retained = {0};
                for (uint32_t a = 0; ok && a < ir_annot_count(&call->annots); a++) {
                    ir_annot_t *annotation = ir_annot_at(&call->annots, a);
                    if (!core_string_eq(annotation->key, N00BB_WRAP_SCOPES_KEY))
                        ok = ir_annot_set(analysis->ir_context, &retained, *annotation);
                }
                call->annots = retained;
                ok = ok && ir_annot_set(analysis->ir_context, &call->annots,
                    (ir_annot_t){.key = N00BB_WRAP_SCOPES_KEY, .kind = IR_ANNOT_TYPE, .t = pack->type});
                core_dict_t seen;
                core_dict_init(&seen, nullptr, nullptr);
                for (uint32_t p = aggregate->n_operands; ok && p > 0; p--) {
                    ir_value_t *value = ir_operand_value(&aggregate->operands[p - 1]);
                    th_type *base = value ? th_resolve(value->type) : nullptr;
                    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, base, nullptr));
                    const th_arg *inner = wrapper ? th_named_arg(base, 0) : nullptr;
                    th_type *carrier = inner ? inner->type : nullptr;
                    while (carrier && n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, carrier, nullptr))) {
                        const th_arg *next = th_named_arg(th_resolve(carrier), 0);
                        carrier = next ? next->type : nullptr;
                    }
                    if (!wrapper || !carrier || !th_env_implements(ir_ctx_types(analysis->ir_context), carrier,
                            CORE_STRING_STATIC("sys.internal.wrapping.Detour_Scope"))) continue;
                    core_list_t(n00bb_ir_value_ptr_t) layers = core_list_new(n00bb_ir_value_ptr_t);
                    ok = call_scope_layers(analysis, function, call, value, &layers);
                    for (size_t l = layers.len; ok && l > 0; l--) {
                        value = layers.data[l - 1];
                        base = th_resolve(value->type);
                        wrapper = n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, base, nullptr));
                        inner = th_named_arg(base, 0);
                        if (core_dict_contains(&seen, wrapper->symbol)) continue;
                        bool marks = uses_marked_sinks(wrapper);
                        if (!summaries || (marks && !ir_summary_of(summaries, function))) {
                            ir_summaries_t *next = n00bb_wrapper_stage_summaries(analysis,
                                summaries ? summaries : previous, marks ? function : nullptr);
                            ir_summaries_free(summaries);
                            summaries = next;
                        }
                        call_context_t state = {.analysis = analysis, .operation = function, .root = call_origin(analysis, function),
                            .wrapper = wrapper, .wrapped = base, .inner = inner->type, .summaries = summaries, .explicit_scope = true, .ordinary_calls = true,
                            .copies = core_list_new(call_copy_t), .reach = core_list_new(call_reach_t)};
                        bool profile = n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE);
                        double started = profile ? n00bb_profile_seconds() : 0;
                        if (profile) fprintf(stderr, "PROFILE scoped-copy-begin %.*s %.*s:%u\n",
                            (int)wrapper->symbol->name.u8_bytes, wrapper->symbol->name.data,
                            (int)function->name.u8_bytes, function->name.data, call->span.start_line);
                        ok = summaries && prepare_marked_sinks(analysis, wrapper, summaries)
                            && call_rewrite(&state, function, value, call);
                        if (profile) fprintf(stderr, "PROFILE scoped-copy-end %.3f copies=%zu %.*s %.*s\n",
                            n00bb_profile_seconds() - started, state.copies.len,
                            (int)wrapper->symbol->name.u8_bytes, wrapper->symbol->name.data,
                            (int)function->name.u8_bytes, function->name.data);
                        for (size_t c = 0; c < state.copies.len; c++) {
                            core_free(state.copies.data[c].provenance);
                            core_free(state.copies.data[c].callees);
                        }
                        core_list_free(state.copies);
                        core_list_free(state.reach);
                    }
                    for (size_t l = 0; l < layers.len; l++) {
                        const n00bb_wrap_declaration_t *layer = n00bb_wrap_declaration(
                            n00bb_nominal_symbol(analysis, layers.data[l]->type, nullptr));
                        if (layer) core_dict_add(&seen, layer->symbol, layer->symbol);
                    }
                    core_list_free(layers);
                }
                core_dict_free(&seen);
                if (ok && !ir_value_has_uses(function, pack)) {
                    bool before = aggregate->block == call->block && aggregate->index < i;
                    ok = ir_instr_erase(aggregate);
                    if (before) i--;
                }
            }
    }
    ir_summaries_free(summaries);
    core_list_free(functions);
    return ok;
}
