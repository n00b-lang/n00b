#include "static_eval.h"
#include "static_eval_internal.h"
#include "compiler_embed_internal.h"
#include "static_support.h"

#include "cached_body.h"
#include "compiler_cache.h"
#include "compiler_lower.h"
#include "compiler_lower_emit.h"
#include "lower/lower_internal.h"
#include "diagnostics.h"
#include "config.h"
#include "ir/operands.h"
#include "ir/layout.h"
#include "lib/arena.h"
#include "lib/dict.h"
#include "lib/os.h"

#include <math.h>

#define STATIC_EVAL_STEP_LIMIT UINT64_C(100000000)
#define STATIC_EVAL_CALL_LIMIT 4096

typedef struct {
    n00bb_link_analysis_t *analysis;
    core_translation_unit_t *unit;
    core_arena_t arena;
    core_dict_t globals;
    core_dict_t producers;
    core_dict_t init_types;
    core_dict_t evaluating;
    core_dict_t evaluated;
    core_dict_t reported_runtime_reads;
    core_dict_t method_functions;
    ir_global_t *hash_secret;
    bool hash_secret_ready;
    ir_func_t *request_function;
    uint32_t request_call_depth;
    uint64_t steps;
    uint32_t calls;
    ir_func_t *stack[64];
    uint32_t depth;
    bool deferred;
    bool request_nested;
    const char *failure_detail;
    ir_span_t request_span;
    bool failed;
} eval_context_t;

typedef struct {
    eval_context_t *context;
    ir_func_t *function;
    core_dict_t values;
    core_dict_t addresses;
} eval_frame_t;

typedef struct {
    const ir_instr_t *instruction;
    th_type *receiver;
} eval_method_lookup_t;

static core_hash_value_t eval_method_lookup_hash(void *raw)
{
    const eval_method_lookup_t *key = raw;
    uintptr_t parts[] = {(uintptr_t)key->instruction, (uintptr_t)key->receiver};
    return core_xxh3_64bits_raw(parts, sizeof(parts));
}

static bool eval_method_lookup_equal(const void *left, const void *right)
{
    const eval_method_lookup_t *a = left, *b = right;
    return a->instruction == b->instruction && a->receiver == b->receiver;
}

static eval_value_t *eval_call(eval_context_t *context, ir_func_t *function,
    eval_value_t **arguments, size_t count);
static bool eval_request(eval_context_t *context, ir_func_t *function);
static bool eval_sequence_count(eval_context_t *context, eval_value_t *value,
    size_t *count);
static eval_value_t *eval_sequence_item(eval_context_t *context,
    eval_value_t *value, size_t index);

static void *
eval_alloc(eval_context_t *context, size_t bytes)
{
    return core_arena_alloc(&context->arena, bytes);
}

static eval_value_t *
eval_new(eval_context_t *context, eval_kind_t kind)
{
    eval_value_t *value = eval_alloc(context, sizeof(*value));
    if (value) value->kind = kind;
    return value;
}

static eval_value_t *
eval_init_value(eval_context_t *context, ir_global_init_value_t *init)
{
    eval_value_t *value = eval_new(context, EVAL_INIT);
    if (value) {
        value->init = init;
        value->value_type = core_dict_get(&context->init_types, init, nullptr);
    }
    return value;
}

static eval_value_t *
eval_simple(eval_context_t *context, ir_global_init_kind_t kind)
{
    ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
    if (!init) return nullptr;
    init->kind = kind;
    return eval_init_value(context, init);
}

static eval_value_t *
eval_nil(eval_context_t *context)
{
    return eval_simple(context, IR_GLOBAL_INIT_NIL);
}

static bool
eval_fail(eval_context_t *context, const ir_instr_t *instruction,
          const char *detail)
{
    if (context->failed || context->deferred) return false;
    context->failed = true;
    core_string_t op = instruction
        ? ir_op_spelling(instruction->op) : CORE_STRING_STATIC("request");
    core_string_t function = instruction && instruction->block
        && instruction->block->owner
        ? instruction->block->owner->name : CORE_STRING_STATIC("static request");
    ir_func_t *callee = instruction && instruction->op == IR_OP_CALL
        ? ir_call_function(instruction) : nullptr;
    if (callee) function = callee->name;
    ir_module_t *owner_module = callee && callee->owner ? callee->owner
        : instruction && instruction->block && instruction->block->owner
            ? instruction->block->owner->owner : nullptr;
    core_string_t owner = owner_module
        ? ir_module_name(owner_module) : CORE_STRING_STATIC("static");
    core_diag_location_t location = instruction
        ? n00bb_span_location(instruction->span)
        : n00bb_span_location(context->request_span);
    core_translation_unit_t *site = owner_module
        ? n00bb_unit_named(context->analysis, ir_module_name(owner_module))
        : nullptr;
    if (!site) site = context->unit;
    core_buffer_t message = {0};
    core_buffer_printf(&message, "%s in %.*s.%.*s (%.*s)", detail,
        (int)owner.u8_bytes, owner.data,
        (int)function.u8_bytes, function.data,
        (int)op.u8_bytes, op.data);
    n00bb_report(core_translation_unit_diagnostics(site), site,
        N00B_DIAG_STATIC_EVALUATION_FAILED, location,
        N00B_TEXT_STATIC_EVALUATION_DETAIL,
        N00BB_ARGS(ARG_TEXT(core_buffer_string(&message))));
    bool same_location = instruction
        && instruction->span.start_line == context->request_span.start_line
        && instruction->span.start_col == context->request_span.start_col;
    if (context->unit && !same_location && context->request_span.start_line)
        n00bb_report_secondary(core_translation_unit_diagnostics(context->unit),
            context->unit, n00bb_span_location(context->request_span),
            N00B_TEXT_STATIC_EVALUATION_REQUEST, N00BB_NO_ARGS);
    core_buffer_release(&message);
    return false;
}

static ir_global_init_value_t *
eval_integer_init(eval_context_t *context, ir_global_init_kind_t kind,
                  ir_lit_t integer)
{
    ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
    if (!init) return nullptr;
    init->kind = kind;
    init->integer = integer;
    return init;
}

static eval_value_t *
eval_literal(eval_context_t *context, ir_global_init_kind_t kind,
             ir_lit_t integer)
{
    return eval_init_value(context,
        eval_integer_init(context, kind, integer));
}

static ir_uint_t
eval_raw(ir_lit_t literal)
{
    return literal.neg ? (ir_uint_t)0 - literal.mag : literal.mag;
}

static ir_uint_t
eval_mask(ir_machine_t machine)
{
    return !machine.width || machine.width >= 128
        ? ~(ir_uint_t)0 : (((ir_uint_t)1 << machine.width) - 1);
}

static eval_value_t *
eval_integer(eval_context_t *context, ir_module_t *module, th_type *type,
             ir_uint_t raw)
{
    ir_machine_t machine = ir_machine_of(module, type);
    if (machine.class == IR_CLASS_BOOL) {
        ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
        if (!init) return nullptr;
        init->kind = IR_GLOBAL_INIT_BOOL;
        init->boolean = (raw & 1) != 0;
        return eval_init_value(context, init);
    }
    raw &= eval_mask(machine);
    if (machine.class == IR_CLASS_SINT && machine.width
        && machine.width < 128
        && (raw & ((ir_uint_t)1 << (machine.width - 1))))
        raw |= ~eval_mask(machine);
    ir_int_t signed_value = (ir_int_t)raw;
    ir_lit_t literal = {.neg = machine.class == IR_CLASS_SINT
        && signed_value < 0};
    literal.mag = literal.neg
        ? (ir_uint_t)(-(signed_value + 1)) + 1 : raw;
    return eval_literal(context, IR_GLOBAL_INIT_INT, literal);
}

static eval_value_t *
eval_zero(eval_context_t *context, th_type *type)
{
    eval_value_t *value = eval_new(context, EVAL_ZERO);
    if (value) value->type = type;
    return value;
}

static bool
eval_integer_operand(eval_value_t *value, ir_lit_t *out)
{
    if (value && value->kind == EVAL_ZERO) {
        *out = ir_lit_of(0);
        return true;
    }
    if (value && value->kind == EVAL_ADDRESS) {
        *out = ir_lit_of(value->address);
        return true;
    }
    if (!value || value->kind != EVAL_INIT || !value->init) return false;
    if (value->init->kind == IR_GLOBAL_INIT_INT) {
        *out = value->init->integer;
        return true;
    }
    if (value->init->kind == IR_GLOBAL_INIT_BOOL) {
        *out = ir_lit_of(value->init->boolean ? 1 : 0);
        return true;
    }
    return false;
}

static bool
eval_boolean(eval_value_t *value, bool *out)
{
    ir_lit_t integer;
    if (!eval_integer_operand(value, &integer)) return false;
    *out = eval_raw(integer) != 0;
    return true;
}

static eval_value_t *
eval_bool(eval_context_t *context, ir_module_t *module, bool value)
{
    (void)module;
    ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
    if (!init) return nullptr;
    init->kind = IR_GLOBAL_INIT_BOOL;
    init->boolean = value;
    return eval_init_value(context, init);
}

static eval_value_t *
eval_typed_external_content(eval_context_t *context,
    core_translation_unit_t *owner, n00bb_tu_state_t *state,
    n00bb_embed_input_t *input)
{
    if (!state->embed_graph)
        (void)n00bb_embed_graph_source(owner, context->analysis, nullptr);
    n00bb_embed_graph_t *graph = state->embed_graph;
    if (!graph || !graph->valid || !input->expected) return nullptr;
    size_t root_index = 0;
    if (!graph->source.root || !graph->source.root(graph->source.context,
            input->identifier, &root_index) || root_index >= graph->nodes.len)
        return nullptr;
    size_t backing_index = SIZE_MAX;
    for (size_t i = 0; i < graph->edges.len; i++) {
        n00bb_embed_edge_t *edge = &graph->edges.data[i];
        if (edge->source == root_index && edge->source_offset == 8) {
            backing_index = edge->target;
            break;
        }
    }
    if (backing_index == SIZE_MAX) {
        n00bb_embed_node_t *root = &graph->nodes.data[root_index];
        if (root->size < 16) return nullptr;
        uint32_t target_offset = (uint32_t)read64(root->bytes + 8);
        for (size_t i = 0; i < graph->nodes.len; i++) {
            n00bb_embed_node_t *candidate = &graph->nodes.data[i];
            if (candidate->parsed == root->parsed
                && candidate->wire_offset == target_offset) {
                backing_index = i;
                break;
            }
        }
    }
    if (backing_index >= graph->nodes.len) return nullptr;
    n00bb_embed_node_t *backing = &graph->nodes.data[backing_index];
    if (!(backing->flags & N00B_ABI_BAKED_NODE_ARRAY_BACKING)
        || !backing->bytes || backing->size < 32) return nullptr;
    uint64_t count = read64(backing->bytes);
    uint32_t rank = read32(backing->bytes + 8);
    uint32_t flat = read32(backing->bytes + 12);
    if (rank != 1 || flat != 1 || count > 10000000) return nullptr;
    th_type *expected = th_resolve(input->expected);
    const th_arg *argument = th_named_arg(expected, 0);
    th_type *element = th_kind_of(expected) == TH_SEQUENCE
        ? th_seq_elem(expected) : argument && argument->kind == TH_ARG_TYPE
            ? argument->type : nullptr;
    if (!element) return nullptr;
    const ir_final_layout_t *layout = ir_layout_final_visible(
        state->ir_module, element, ir_module_target(state->ir_module));
    ir_machine_t machine = ir_machine_of(state->ir_module, element);
    if (!layout || !layout->alignment_bytes
        || (machine.class != IR_CLASS_SINT && machine.class != IR_CLASS_UINT
            && machine.class != IR_CLASS_BOOL && machine.class != IR_CLASS_FLOAT)
        || machine.width > 64 || !machine.width) return nullptr;
    size_t bytes = (size_t)((layout->intrinsic_bits + 7) / 8);
    size_t stride = (bytes + layout->alignment_bytes - 1)
        / layout->alignment_bytes * layout->alignment_bytes;
    uint64_t data_mask = layout->alignment_bytes > 8
        ? layout->alignment_bytes - 1 : 7;
    size_t descriptor = 24 + (size_t)rank * 8;
    size_t data_offset = (descriptor + data_mask) & ~data_mask;
    if (!stride || data_offset > backing->size
        || count > (backing->size - data_offset) / stride) return nullptr;
    ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
    ir_global_init_value_t *items = count
        ? eval_alloc(context, (size_t)count * sizeof(*items)) : nullptr;
    if (!init || (count && !items)) return nullptr;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *at = backing->bytes + data_offset + i * stride;
        uint64_t raw = 0;
        for (size_t b = 0; b < bytes; b++) raw |= (uint64_t)at[b] << (8 * b);
        if (machine.class == IR_CLASS_FLOAT && machine.width == 64) {
            double floating;
            memcpy(&floating, &raw, sizeof floating);
            items[i].kind = IR_GLOBAL_INIT_FLOAT;
            items[i].floating = floating;
        } else if (machine.class == IR_CLASS_FLOAT) {
            uint32_t bits = (uint32_t)raw;
            float floating;
            memcpy(&floating, &bits, sizeof floating);
            items[i].kind = IR_GLOBAL_INIT_FLOAT;
            items[i].floating = floating;
        } else if (machine.class == IR_CLASS_BOOL) {
            items[i].kind = IR_GLOBAL_INIT_BOOL;
            items[i].boolean = raw != 0;
        } else {
            if (machine.class == IR_CLASS_SINT && machine.width < 64
                && (raw & (UINT64_C(1) << (machine.width - 1))))
                raw |= UINT64_MAX << machine.width;
            ir_int_t signed_value = (ir_int_t)raw;
            items[i].kind = IR_GLOBAL_INIT_INT;
            items[i].integer.neg = machine.class == IR_CLASS_SINT
                && signed_value < 0;
            items[i].integer.mag = items[i].integer.neg
                ? (ir_uint_t)(-(signed_value + 1)) + 1 : raw;
        }
    }
    init->kind = IR_GLOBAL_INIT_SEQUENCE;
    init->aggregate.items = items;
    init->aggregate.count = (size_t)count;
    return eval_init_value(context, init);
}

static bool
eval_restore_cached_embed(eval_context_t *context, ir_global_t *global)
{
    if (!global || !global->has_static_initializer
        || !global->static_initializer
        || global->static_initializer->kind != IR_GLOBAL_INIT_PHASE_RESULT)
        return false;
    core_string_t identifier = global->static_initializer->phase_result.identifier;
    int64_t found = core_string_find(identifier,
        CORE_STRING_STATIC(":__n00bb_embed_"));
    if (found < 0) return false;
    core_string_t suffix = core_string_slice(identifier,
        (size_t)found + sizeof(":__n00bb_embed_") - 1,
        identifier.u8_bytes - (size_t)found - sizeof(":__n00bb_embed_") + 1);
    bool raw;
    if (core_string_starts_with(suffix, CORE_STRING_STATIC("raw_"))) raw = true;
    else if (core_string_starts_with(suffix, CORE_STRING_STATIC("typed_")))
        raw = false;
    else return false;
    size_t split = suffix.u8_bytes;
    while (split && suffix.data[split - 1] != '_') split--;
    if (!split || split >= suffix.u8_bytes) return false;
    for (size_t i = split; i < suffix.u8_bytes; i++)
        if (suffix.data[i] < '0' || suffix.data[i] > '9') return false;
    uint64_t ordinal = core_string_strtoull(core_string_slice(suffix, split,
        suffix.u8_bytes - split), 10);
    core_translation_unit_t *unit = n00bb_unit_named(context->analysis,
        ir_module_name(global->owner));
    n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
    core_string_t path = state
        ? n00bb_cache_embed_path(context->analysis->cache,
            ir_module_name(global->owner), (size_t)ordinal)
        : (core_string_t){0};
    char *bytes = nullptr;
    size_t size = 0;
    if (!path.data || ordinal > SIZE_MAX
        || !core_os_read_file(path, &bytes, &size)) return false;
    n00bb_embed_input_t input = {
        .path = core_string_dup(path),
        .identifier = core_string_dup(identifier),
        .bytes = (uint8_t *)bytes, .size = size, .raw = raw,
        .expected = global->type, .global = global,
    };
    if (!input.path.data || !input.identifier.data
        || !core_list_try_push(state->embed_inputs, input)) {
        core_free(input.path.data);
        core_free(input.identifier.data);
        core_free(input.bytes);
        return false;
    }
    n00bb_embed_graph_release(state);
    return true;
}

static eval_value_t *
eval_external_content(eval_context_t *context, ir_global_t *global)
{
    for (size_t u = 0; global && u < context->analysis->units.len; u++) {
        n00bb_tu_state_t *state = tu_state(context->analysis->units.data[u]);
        for (size_t i = 0; state && i < state->embed_inputs.len; i++) {
            n00bb_embed_input_t *input = &state->embed_inputs.data[i];
            if (!input->global || ir_global_identity(input->global) != global)
                continue;
            if (!input->raw)
                return eval_typed_external_content(context,
                    context->analysis->units.data[u], state, input);
            ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
            ir_global_init_value_t *items = input->size
                ? eval_alloc(context, input->size * sizeof(*items)) : nullptr;
            if (!init || (input->size && !items)) return nullptr;
            init->kind = IR_GLOBAL_INIT_SEQUENCE;
            init->aggregate.items = items;
            init->aggregate.count = input->size;
            for (size_t b = 0; b < input->size; b++) {
                items[b].kind = IR_GLOBAL_INIT_INT;
                items[b].integer = ir_lit_of(input->bytes[b]);
            }
            return eval_init_value(context, init);
        }
    }
    if (eval_restore_cached_embed(context, global))
        return eval_external_content(context, global);
    return nullptr;
}

static parse_sym_entry_t *
eval_global_symbol(eval_context_t *context, ir_global_t *global)
{
    for (size_t u = 0; u < context->analysis->units.len; u++) {
        n00bb_tu_state_t *state = tu_state(context->analysis->units.data[u]);
        parse_symtab_t *symbols = state && state->annotations
            ? state->annotations->symtab : nullptr;
        for (parse_scope_t *scope = symbols ? symbols->all_scopes : nullptr;
             scope; scope = scope->all_next)
            for (parse_sym_entry_t *symbol = scope->first_in_scope;
                 symbol; symbol = symbol->next_in_scope) {
                if (symbol->kind != PARSE_SYM_VARIABLE) continue;
                ir_global_t *candidate = link_ir_global_for_symbol(
                    context->analysis, symbol);
                if (candidate && ir_global_identity(candidate) == global)
                    return symbol;
            }
    }
    return nullptr;
}

static void
eval_report_runtime_read(eval_context_t *context, ir_global_t *global)
{
    if (core_dict_contains(&context->reported_runtime_reads, global)) return;
    parse_sym_entry_t *symbol = eval_global_symbol(context, global);
    if (!symbol || symbol->mutability == PARSE_SYM_CONST) return;
    core_dict_put(&context->reported_runtime_reads, global, global);
    core_translation_unit_t *target = n00bb_unit_named(context->analysis,
        ir_module_name(global->owner));
    n00bb_report(core_translation_unit_diagnostics(context->unit), context->unit,
        N00B_DIAG_CONST_READS_RUNTIME_VAR,
        n00bb_span_location(context->request_span),
        N00B_TEXT_CONST_READS_RUNTIME_VAR,
        N00BB_ARGS(ARG_TEXT(symbol->name)));
    n00bb_report_secondary(core_translation_unit_diagnostics(context->unit),
        target, link_source_location(symbol->decl_node),
        N00B_TEXT_IS_DECLARED_HERE, N00BB_ARGS(ARG_TEXT(symbol->name)));
    n00bb_report_help(core_translation_unit_diagnostics(context->unit),
        N00B_TEXT_SET_IT_BEFORE_THE_CONST, N00BB_ARGS(ARG_TEXT(symbol->name)));
}

static eval_value_t *
eval_literal_global_view(eval_context_t *context, ir_global_t *global)
{
    parse_sym_entry_t *symbol = eval_global_symbol(context, global);
    parse_tree_t *declaration = symbol ? symbol->decl_node : nullptr;
    parse_grammar_t *grammar = context->analysis->grammar;
    parse_tree_t *initializer = declaration
        ? child_nt(grammar, declaration, CORE_STRING_STATIC("expression"))
        : nullptr;
    core_translation_unit_t *owner = n00bb_unit_named(context->analysis,
        ir_module_name(global->owner));
    n00bb_tu_state_t *state = owner ? tu_state(owner) : nullptr;
    if (symbol->mutability == PARSE_SYM_MUTABLE) {
        if (owner != context->unit) return nullptr;
        core_diag_location_t declared = link_source_location(declaration);
        core_diag_location_t read = n00bb_span_location(context->request_span);
        if (declared.line > read.line
            || (declared.line == read.line && declared.column >= read.column))
            return nullptr;
    }
    n00bb_static_value_t static_value = {0};
    ir_global_init_value_t converted = {0};
    if (!initializer || !state
        || !n00bb_trivial_static_value(grammar, state, initializer, &static_value)
        || !n00bb_static_value_to_ir_initializer(&static_value, global->type,
            state, &converted, 0)) return nullptr;
    ir_global_init_value_t *copy = eval_alloc(context, sizeof(*copy));
    if (!copy) return nullptr;
    *copy = converted;
    return eval_init_value(context, copy);
}

static eval_value_t *
eval_global_reference(eval_context_t *context, ir_global_t *global, bool demand)
{
    global = ir_global_identity(global);
    eval_cell_t *cell = global
        ? core_dict_get(&context->globals, global, nullptr) : nullptr;
    if (!cell && global) {
        cell = eval_alloc(context, sizeof(*cell));
        if (cell) {
            cell->global = global;
            cell->value = global->has_static_initializer
                ? global->static_initializer : nullptr;
            core_dict_put(&context->globals, global, cell);
            if (cell->value && cell->value->kind == IR_GLOBAL_INIT_PHASE_RESULT)
                cell->content = eval_external_content(context, global);
        }
        ir_func_t *producer = global
            ? core_dict_get(&context->producers, global, nullptr) : nullptr;
        if (demand && cell && !cell->value && producer
            && !eval_request(context, producer)) return nullptr;
        if (demand && cell && !cell->value && !cell->content && !producer)
            cell->content = eval_literal_global_view(context, global);
        if (demand && cell && !cell->value && !cell->content && !producer) {
            eval_report_runtime_read(context, global);
            context->deferred = true;
        }
    }
    eval_value_t *value = eval_new(context, EVAL_CELL);
    if (value) value->cell = cell;
    return cell && value ? value : nullptr;
}

static eval_value_t *
eval_global(eval_context_t *context, ir_global_t *global)
{
    return eval_global_reference(context, global, true);
}

static eval_value_t *
eval_read(eval_frame_t *frame, const ir_value_t *key);

static size_t
eval_projection(ir_global_init_value_t *init, core_string_t member,
                 size_t index, bool by_index)
{
    if (!init) return SIZE_MAX;
    if (by_index)
        return init->kind == IR_GLOBAL_INIT_SEQUENCE
            && index < init->aggregate.count ? index : SIZE_MAX;
    if (init->kind != IR_GLOBAL_INIT_RECORD
        && init->kind != IR_GLOBAL_INIT_TUPLE
        && init->kind != IR_GLOBAL_INIT_VARIANT) return SIZE_MAX;
    for (size_t i = 0; i < init->aggregate.count; i++)
        if (core_string_eq(init->aggregate.items[i].member, member)) return i;
    return SIZE_MAX;
}

static eval_value_t *
eval_dereference(eval_frame_t *frame, eval_value_t *value)
{
    if (!value || value->kind != EVAL_CELL || !value->cell) return nullptr;
    if (!value->cell->global && !value->cell->parent
        && !value->cell->initialized) return nullptr;
    if (value->cell->content && value->cell->content->kind == EVAL_MISSING)
        return nullptr;
    if (value->cell->parent) {
        eval_value_t parent = {.kind = EVAL_CELL, .cell = value->cell->parent};
        eval_value_t *base = eval_dereference(frame, &parent);
        if (!base) return nullptr;
        if (base->kind == EVAL_COMPOSITE && base->composite) {
            eval_composite_t *composite = base->composite;
            if (value->cell->by_index
                && composite->kind == IR_GLOBAL_INIT_SEQUENCE
                && value->cell->index < composite->count)
                return composite->items[value->cell->index];
            for (size_t i = 0; composite->members && i < composite->count; i++)
                if (core_string_eq(composite->members[i], value->cell->member))
                    return composite->items[i];
            return nullptr;
        }
        if (base->kind != EVAL_INIT || !base->init) return nullptr;
        size_t index = eval_projection(base->init, value->cell->member,
            value->cell->index, value->cell->by_index);
        return index == SIZE_MAX ? nullptr : eval_init_value(frame->context,
            (ir_global_init_value_t *)&base->init->aggregate.items[index]);
    }
    if (value->cell->content) {
        if (value->cell->global && !value->cell->content->value_type)
            value->cell->content->value_type = value->cell->global->type;
        return value->cell->content;
    }
    if (!value->cell->value) return nullptr;
    eval_value_t *result = eval_init_value(frame->context, value->cell->value);
    if (result && value->cell->global)
        result->value_type = value->cell->global->type;
    return result;
}

static eval_value_t *
eval_cell_contents(eval_context_t *context, eval_cell_t *cell)
{
    eval_frame_t frame = {.context = context};
    eval_value_t value = {.kind = EVAL_CELL, .cell = cell};
    return eval_dereference(&frame, &value);
}

static eval_value_t *
eval_read(eval_frame_t *frame, const ir_value_t *key)
{
    if (!key) return nullptr;
    if (key->kind == IR_VAL_GLOBAL)
        return eval_dereference(frame, eval_global(frame->context,
                                                   key->global));
    if (key->kind == IR_VAL_FUNC) {
        eval_value_t *value = eval_new(frame->context, EVAL_FUNCTION);
        if (value) value->function = key->owner;
        return value;
    }
    eval_value_t *alias = core_dict_get(&frame->addresses, (void *)key, nullptr);
    if (alias) return eval_dereference(frame, alias);
    eval_value_t *value = core_dict_get(&frame->values, (void *)key, nullptr);
    return value;
}

static eval_value_t *
eval_address(eval_frame_t *frame, const ir_value_t *key)
{
    if (!key) return nullptr;
    if (key->kind == IR_VAL_GLOBAL)
        return eval_global(frame->context, key->global);
    eval_value_t *alias = core_dict_get(&frame->addresses, (void *)key, nullptr);
    if (alias) return alias;
    return core_dict_get(&frame->values, (void *)key, nullptr);
}

static bool
eval_bind(eval_frame_t *frame, const ir_value_t *key, eval_value_t *value)
{
    if (!key || !value) return false;
    eval_value_t *alias = core_dict_get(&frame->addresses, (void *)key, nullptr);
    if (alias && alias != value && alias->kind == EVAL_CELL && alias->cell) {
        alias->cell->content = value;
        alias->cell->value = value->kind == EVAL_INIT ? value->init : nullptr;
        alias->cell->initialized = value->kind != EVAL_MISSING;
    }
    core_dict_put(&frame->values, (void *)key, value);
    return true;
}

static bool
eval_bind_dest(eval_frame_t *frame, const ir_instr_t *instruction,
               eval_value_t *value)
{
    const ir_value_t *dest = instruction->dest;
    if (!dest && instruction->dest_local) dest = instruction->dest_local->value;
    if (dest && value && !value->value_type) value->value_type = dest->type;
    if (dest && value && value->kind == EVAL_INIT && value->init
        && value->value_type)
        core_dict_put(&frame->context->init_types, value->init,
                      value->value_type);
    return eval_bind(frame, dest, value);
}

static bool
eval_store(eval_frame_t *frame, eval_value_t *address, eval_value_t *value)
{
    if (!address || address->kind != EVAL_CELL || !address->cell
        || !value) return false;
    if (address->cell->parent) {
        eval_value_t parent = {.kind = EVAL_CELL, .cell = address->cell->parent};
        eval_value_t *base = nullptr;
        if (!parent.cell->parent && !parent.cell->global
            && !parent.cell->initialized && parent.cell->content
            && parent.cell->content->kind != EVAL_MISSING)
            base = parent.cell->content;
        else base = eval_dereference(frame, &parent);
        if (!base || value->kind == EVAL_MISSING) return false;
        if (base->kind == EVAL_INIT && base->init
            && base->init->aggregate.items
            && (base->init->kind == IR_GLOBAL_INIT_RECORD
                || base->init->kind == IR_GLOBAL_INIT_TUPLE
                || base->init->kind == IR_GLOBAL_INIT_VARIANT
                || base->init->kind == IR_GLOBAL_INIT_SEQUENCE)) {
            size_t count = base->init->aggregate.count;
            eval_composite_t *composite = eval_alloc(frame->context,
                                                      sizeof(*composite));
            eval_value_t **items = count
                ? eval_alloc(frame->context, count * sizeof(*items)) : nullptr;
            core_string_t *members = count
                ? eval_alloc(frame->context, count * sizeof(*members)) : nullptr;
            eval_value_t *replacement = eval_new(frame->context,
                                                  EVAL_COMPOSITE);
            if (!composite || !replacement || (count && (!items || !members)))
                return false;
            composite->kind = base->init->kind;
            composite->items = items;
            composite->members = members;
            composite->count = count;
            replacement->composite = composite;
            for (size_t i = 0; i < count; i++) {
                items[i] = eval_init_value(frame->context,
                    (ir_global_init_value_t *)&base->init->aggregate.items[i]);
                members[i] = base->init->aggregate.items[i].member;
                if (!items[i]) return false;
            }
            if (parent.cell->parent) {
                if (!eval_store(frame, &parent, replacement)) return false;
            } else {
                parent.cell->content = replacement;
                parent.cell->value = nullptr;
            }
            base = replacement;
        }
        if (base->kind != EVAL_COMPOSITE || !base->composite) return false;
        eval_composite_t *composite = base->composite;
        eval_cell_t *root = address->cell;
        while (root->parent) root = root->parent;
        if (address->cell->by_index
            && composite->kind == IR_GLOBAL_INIT_SEQUENCE
            && address->cell->index < composite->count) {
            composite->items[address->cell->index] = value;
            root->initialized = true;
            return true;
        }
        for (size_t i = 0; composite->members && i < composite->count; i++)
            if (core_string_eq(composite->members[i], address->cell->member)) {
                composite->items[i] = value;
                root->initialized = true;
                return true;
            }
        if (composite->sparse && address->cell->member.data) {
            size_t count = composite->count + 1;
            eval_value_t **items = eval_alloc(frame->context,
                                               count * sizeof(*items));
            core_string_t *members = eval_alloc(frame->context,
                                                 count * sizeof(*members));
            if (!items || !members) return false;
            for (size_t i = 0; i < composite->count; i++) {
                items[i] = composite->items[i];
                members[i] = composite->members[i];
            }
            items[composite->count] = value;
            members[composite->count] = address->cell->member;
            composite->items = items;
            composite->members = members;
            composite->count = count;
            root->initialized = true;
            return true;
        }
        return false;
    }
    if (address->cell->global && value->kind == EVAL_MISSING) return false;
    address->cell->content = value;
    address->cell->value = value->kind == EVAL_INIT ? value->init : nullptr;
    address->cell->initialized = true;
    return true;
}

static th_type *
eval_definition(ir_module_t *module, th_type *type)
{
    type = th_resolve(type);
    th_type *definition = module ? ir_type_definition(module, type) : nullptr;
    if (!definition && module)
        definition = th_type_definition(ir_module_types(module), type);
    return definition ? th_resolve(definition) : type;
}

static eval_value_t *
eval_zero_value(eval_context_t *context, ir_module_t *module, th_type *type)
{
    type = th_resolve(type);
    th_type *option = th_option_item(type);
    if (option || th_is_nil(type)) return eval_simple(context, IR_GLOBAL_INIT_NIL);
    th_type *definition = eval_definition(module, type);
    if (definition && th_kind_of(definition) == TH_RECORD) {
        size_t count = th_record_len(definition);
        eval_composite_t *composite = eval_alloc(context, sizeof(*composite));
        eval_value_t **items = count
            ? eval_alloc(context, count * sizeof(*items)) : nullptr;
        core_string_t *members = count
            ? eval_alloc(context, count * sizeof(*members)) : nullptr;
        eval_value_t *result = eval_new(context, EVAL_COMPOSITE);
        if (!composite || !result || (count && (!items || !members))) return nullptr;
        for (size_t i = 0; i < count; i++) {
            const th_member *member = th_record_member(definition, i);
            if (!member) return nullptr;
            members[i] = member->name;
            items[i] = eval_zero_value(context, module, member->type);
            if (!items[i]) return nullptr;
        }
        composite->kind = IR_GLOBAL_INIT_RECORD;
        composite->type = type;
        composite->items = items;
        composite->members = members;
        composite->count = count;
        result->composite = composite;
        return result;
    }
    if (th_kind_of(type) == TH_SEQUENCE) {
        uint64_t count = 0;
        (void)th_seq_extent(type, &count);
        if (count > 1000000) return nullptr;
        eval_composite_t *composite = eval_alloc(context, sizeof(*composite));
        eval_value_t **items = count
            ? eval_alloc(context, count * sizeof(*items)) : nullptr;
        eval_value_t *result = eval_new(context, EVAL_COMPOSITE);
        th_type *element = th_seq_elem(type);
        if (!composite || !result || (count && !items)) return nullptr;
        for (size_t i = 0; i < count; i++) {
            items[i] = eval_zero_value(context, module, element);
            if (!items[i]) return nullptr;
        }
        composite->kind = IR_GLOBAL_INIT_SEQUENCE;
        composite->type = type;
        composite->items = items;
        composite->count = count;
        result->composite = composite;
        return result;
    }
    bool variant = false;
    (void)th_named_info(type, nullptr, &variant, nullptr);
    const ir_final_layout_t *layout = !variant
        ? ir_layout_final_visible(module, type, ir_module_target(module))
        : nullptr;
    if (layout && layout->n_members) {
        size_t count = layout->n_members;
        eval_composite_t *composite = eval_alloc(context, sizeof(*composite));
        eval_value_t **items = eval_alloc(context, count * sizeof(*items));
        core_string_t *members = eval_alloc(context, count * sizeof(*members));
        eval_value_t *result = eval_new(context, EVAL_COMPOSITE);
        if (!composite || !items || !members || !result) return nullptr;
        for (size_t i = 0; i < count; i++) {
            members[i] = layout->members[i].name;
            items[i] = eval_zero_value(context, module, layout->members[i].type);
            if (!items[i]) return nullptr;
        }
        composite->kind = IR_GLOBAL_INIT_RECORD;
        composite->type = type;
        composite->items = items;
        composite->members = members;
        composite->count = count;
        result->composite = composite;
        return result;
    }
    return eval_zero(context, type);
}

static bool
eval_reference_type(ir_module_t *module, th_type *type)
{
    type = th_resolve(type);
    return type && (th_kind_of(type) == TH_INDIRECTION
        || n00bb_object_type(ir_module_types(module), type)
        || th_kind_of(eval_definition(module, type)) == TH_INDIRECTION);
}

static eval_value_t *
eval_aggregate(eval_context_t *context, eval_frame_t *frame,
               const ir_instr_t *instruction)
{
    size_t count = instruction->n_operands;
    ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
    ir_global_init_value_t *items = count
        ? eval_alloc(context, count * sizeof(*items)) : nullptr;
    eval_value_t **values = count
        ? eval_alloc(context, count * sizeof(*values)) : nullptr;
    if (!init || (count && (!items || !values)) || !instruction->dest)
        return nullptr;
    th_type *type = th_resolve(instruction->dest->type);
    ir_module_t *module = instruction->block->owner->owner;
    th_type *definition = eval_definition(module, type);
    th_builtin_kind_t builtin = th_builtin_kind_of(type);
    bool sequence = th_kind_of(type) == TH_SEQUENCE
        || builtin == TH_BUILTIN_ARRAY || builtin == TH_BUILTIN_LIST
        || builtin == TH_BUILTIN_CONTAINER_LIST;
    init->kind = sequence ? IR_GLOBAL_INIT_SEQUENCE
        : builtin == TH_BUILTIN_TUPLE ? IR_GLOBAL_INIT_TUPLE
        : IR_GLOBAL_INIT_RECORD;
    init->aggregate.items = items;
    init->aggregate.count = count;
    bool composite = false;
    core_string_t *members = count && init->kind == IR_GLOBAL_INIT_RECORD
        ? eval_alloc(context, count * sizeof(*members)) : nullptr;
    for (size_t i = 0; i < count; i++) {
        const ir_value_t *operand = ir_operand_value(&instruction->operands[i]);
        eval_value_t *item = eval_read(frame, operand);
        if (item && item->kind == EVAL_CELL
            && !eval_reference_type(module, operand->type))
            item = eval_dereference(frame, item);
        if (!item) return nullptr;
        values[i] = item;
        if (item->kind == EVAL_INIT && item->init) {
            items[i] = *item->init;
            if (item->value_type)
                core_dict_put(&context->init_types, &items[i], item->value_type);
        } else composite = true;
        if (init->kind == IR_GLOBAL_INIT_RECORD) {
            const th_member *member = definition
                && th_kind_of(definition) == TH_RECORD
                ? th_record_member(definition, i) : nullptr;
            if (!member || !members) return nullptr;
            items[i].member = member->name;
            members[i] = member->name;
        }
    }
    if (!composite) return eval_init_value(context, init);
    eval_composite_t *value = eval_alloc(context, sizeof(*value));
    eval_value_t *result = eval_new(context, EVAL_COMPOSITE);
    if (!value || !result) return nullptr;
    value->kind = init->kind;
    value->type = type;
    value->items = values;
    value->members = members;
    value->count = count;
    result->composite = value;
    return result;
}

static eval_value_t *
eval_float(eval_context_t *context, double floating)
{
    ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
    if (!init) return nullptr;
    init->kind = IR_GLOBAL_INIT_FLOAT;
    init->floating = floating;
    return eval_init_value(context, init);
}

static bool
eval_numeric(eval_value_t *value, double *out, bool *floating)
{
    if (value && value->kind == EVAL_ZERO) {
        *out = 0;
        *floating = false;
        return true;
    }
    if (!value || value->kind != EVAL_INIT || !value->init) return false;
    if (value->init->kind == IR_GLOBAL_INIT_FLOAT) {
        *out = value->init->floating;
        *floating = true;
        return true;
    }
    ir_lit_t integer;
    if (!eval_integer_operand(value, &integer)) return false;
    *out = integer.neg ? -(double)integer.mag : (double)integer.mag;
    *floating = false;
    return true;
}

static ir_uint_t
eval_signed_limit(ir_machine_t machine, bool negative)
{
    if (!machine.width) return 0;
    if (negative) return (ir_uint_t)1 << (machine.width - 1);
    return machine.width == 128
        ? ((ir_uint_t)1 << 127) - 1
        : ((ir_uint_t)1 << (machine.width - 1)) - 1;
}

static bool
eval_literal_fits(ir_machine_t machine, ir_lit_t value)
{
    if (!machine.width) return true;
    if (machine.class == IR_CLASS_SINT)
        return value.mag <= eval_signed_limit(machine, value.neg);
    return !value.neg && value.mag <= eval_mask(machine);
}

static bool
eval_add_overflow(ir_machine_t machine, ir_lit_t left, ir_lit_t right,
                  bool subtract)
{
    if (!machine.width || !right.mag) return false;
    if (machine.class != IR_CLASS_SINT) {
        if (subtract) return left.mag < right.mag;
        ir_uint_t limit = eval_mask(machine);
        return left.mag > limit || right.mag > limit - left.mag;
    }
    ir_lit_t effective = right;
    if (subtract) effective.neg = !effective.neg;
    if (!left.mag) return !eval_literal_fits(machine, effective);
    if (left.neg != effective.neg) return false;
    ir_uint_t limit = eval_signed_limit(machine, left.neg);
    return left.mag > limit || effective.mag > limit - left.mag;
}

static bool
eval_multiply_overflow(ir_machine_t machine, ir_lit_t left, ir_lit_t right)
{
    if (!machine.width || !left.mag || !right.mag) return false;
    bool negative = machine.class == IR_CLASS_SINT && left.neg != right.neg;
    ir_uint_t limit = machine.class == IR_CLASS_SINT
        ? eval_signed_limit(machine, negative) : eval_mask(machine);
    return left.mag > limit || right.mag > limit / left.mag;
}

static bool
eval_negate_overflow(ir_machine_t machine, ir_lit_t value)
{
    if (!machine.width || !value.mag) return false;
    if (machine.class != IR_CLASS_SINT) return true;
    return value.neg
        && value.mag > eval_signed_limit(machine, false);
}

static eval_value_t *
eval_bit_count(eval_context_t *context, eval_frame_t *frame,
             const ir_instr_t *instruction)
{
    eval_value_t *value = eval_read(frame,
        ir_operand_value(&instruction->operands[0]));
    ir_lit_t literal;
    if (!eval_integer_operand(value, &literal)) return nullptr;
    ir_machine_t machine = ir_machine_of(instruction->block->owner->owner,
        instruction->operands[0].value->type);
    ir_uint_t bits = eval_raw(literal) & eval_mask(machine);
    uint32_t count = 0;
    if (instruction->op == IR_OP_POPCOUNT) {
        while (bits) {
            bits &= bits - 1;
            count++;
        }
    } else if (instruction->op == IR_OP_CTZ) {
        count = machine.width;
        for (uint32_t i = 0; i < machine.width; i++)
            if ((bits & ((ir_uint_t)1 << i)) != 0) {
                count = i;
                break;
            }
    } else {
        count = machine.width;
        for (uint32_t i = machine.width; i > 0; i--)
            if ((bits & ((ir_uint_t)1 << (i - 1))) != 0) {
                count = machine.width - i;
                break;
            }
    }
    return eval_integer(context, instruction->block->owner->owner,
                        instruction->dest->type, count);
}

static eval_value_t *
eval_binary(eval_context_t *context, eval_frame_t *frame,
            const ir_instr_t *instruction)
{
    eval_value_t *left_value = eval_read(frame,
        ir_operand_value(&instruction->operands[0]));
    eval_value_t *right_value = instruction->n_operands > 1
        ? eval_read(frame, ir_operand_value(&instruction->operands[1]))
        : nullptr;
    double left_number = 0, right_number = 0;
    if (left_value && right_value && left_value->kind == EVAL_TYPE
        && right_value->kind == EVAL_TYPE
        && (instruction->op == IR_OP_EQ || instruction->op == IR_OP_NE)) {
        uint64_t left = th_hash(ir_module_types(instruction->block->owner->owner),
                                left_value->type);
        uint64_t right = th_hash(ir_module_types(instruction->block->owner->owner),
                                 right_value->type);
        return eval_bool(context, instruction->block->owner->owner,
            instruction->op == IR_OP_EQ ? left == right : left != right);
    }
    bool left_float = false, right_float = false;
    bool left_numeric = eval_numeric(left_value, &left_number, &left_float);
    bool right_numeric = instruction->n_operands <= 1
        || eval_numeric(right_value, &right_number, &right_float);
    if (left_numeric && right_numeric && (left_float || right_float)) {
        bool comparison = true, result = false;
        switch (instruction->op) {
        case IR_OP_EQ: result = left_number == right_number; break;
        case IR_OP_NE: result = left_number != right_number; break;
        case IR_OP_LT: result = left_number < right_number; break;
        case IR_OP_LE: result = left_number <= right_number; break;
        case IR_OP_GT: result = left_number > right_number; break;
        case IR_OP_GE: result = left_number >= right_number; break;
        default: comparison = false;
        }
        if (comparison) return eval_bool(context,
            instruction->block->owner->owner, result);
        switch (instruction->op) {
        case IR_OP_ADD: left_number += right_number; break;
        case IR_OP_SUB: left_number -= right_number; break;
        case IR_OP_MUL: left_number *= right_number; break;
        case IR_OP_DIV: left_number /= right_number; break;
        case IR_OP_NEG: left_number = -left_number; break;
        default: return nullptr;
        }
        return eval_float(context, left_number);
    }
    ir_lit_t left_lit = {0}, right_lit = {0};
    if (!eval_integer_operand(left_value, &left_lit)
        || (instruction->n_operands > 1
            && !eval_integer_operand(right_value, &right_lit))) return nullptr;
    ir_machine_t machine = ir_machine_of(instruction->block->owner->owner,
        instruction->operands[0].value->type);
    if (ir_instr_has_mod(instruction, CORE_STRING_STATIC("trap"))) {
        bool overflow = instruction->op == IR_OP_ADD
            ? eval_add_overflow(machine, left_lit, right_lit, false)
            : instruction->op == IR_OP_SUB
                ? eval_add_overflow(machine, left_lit, right_lit, true)
                : instruction->op == IR_OP_MUL
                    ? eval_multiply_overflow(machine, left_lit, right_lit)
                    : instruction->op == IR_OP_NEG
                        && eval_negate_overflow(machine, left_lit);
        if (overflow) {
            context->failure_detail = "integer overflow during static evaluation";
            return nullptr;
        }
    }
    ir_uint_t left = eval_raw(left_lit), right = eval_raw(right_lit);
    bool is_signed = machine.class == IR_CLASS_SINT;
    ir_int_t signed_left = (ir_int_t)left, signed_right = (ir_int_t)right;
    ir_uint_t result = 0;
    bool comparison = false, boolean = false;
    switch (instruction->op) {
    case IR_OP_ADD: result = left + right; break;
    case IR_OP_SUB: result = left - right; break;
    case IR_OP_MUL: result = left * right; break;
    case IR_OP_DIV: case IR_OP_REM:
        if (!right) {
            context->failure_detail = "division by zero during static evaluation";
            return nullptr;
        }
        ir_int_t minimum = machine.width == 128
            ? (ir_int_t)((ir_uint_t)1 << 127)
            : -((ir_int_t)1 << (machine.width - 1));
        if (is_signed && signed_left == minimum && signed_right == -1) {
            if (ir_instr_has_mod(instruction, CORE_STRING_STATIC("trap"))) {
                context->failure_detail = "integer overflow during static evaluation";
                return nullptr;
            }
            result = instruction->op == IR_OP_DIV ? left : 0;
            break;
        }
        result = instruction->op == IR_OP_DIV
            ? (is_signed ? (ir_uint_t)(signed_left / signed_right)
                         : left / right)
            : (is_signed ? (ir_uint_t)(signed_left % signed_right)
                         : left % right);
        break;
    case IR_OP_AND: case IR_OP_BITSET_UNION:
        result = instruction->op == IR_OP_AND ? left & right : left | right;
        break;
    case IR_OP_OR: result = left | right; break;
    case IR_OP_XOR: result = left ^ right; break;
    case IR_OP_BITSET_DIFFERENCE: result = left & ~right; break;
    case IR_OP_BITSET_INTERSECTION: result = left & right; break;
    case IR_OP_BITSET_XOR: result = left ^ right; break;
    case IR_OP_NOT: case IR_OP_BITSET_COMPLEMENT: result = ~left; break;
    case IR_OP_NEG: result = (ir_uint_t)0 - left; break;
    case IR_OP_SHL:
        if (right >= machine.width) {
            context->failure_detail = "invalid shift during static evaluation";
            return nullptr;
        }
        result = left << (uint32_t)right;
        break;
    case IR_OP_SHR:
        if (right >= machine.width) {
            context->failure_detail = "invalid shift during static evaluation";
            return nullptr;
        }
        result = is_signed
            ? (ir_uint_t)(signed_left >> (uint32_t)right)
            : left >> (uint32_t)right;
        break;
    case IR_OP_EQ: case IR_OP_NE:
        boolean = instruction->op == IR_OP_EQ ? left == right : left != right;
        comparison = true;
        break;
    case IR_OP_LT: case IR_OP_LE: case IR_OP_GT: case IR_OP_GE:
        if (is_signed) {
            boolean = instruction->op == IR_OP_LT ? signed_left < signed_right
                : instruction->op == IR_OP_LE ? signed_left <= signed_right
                : instruction->op == IR_OP_GT ? signed_left > signed_right
                                              : signed_left >= signed_right;
        } else {
            boolean = instruction->op == IR_OP_LT ? left < right
                : instruction->op == IR_OP_LE ? left <= right
                : instruction->op == IR_OP_GT ? left > right : left >= right;
        }
        comparison = true;
        break;
    default: return nullptr;
    }
    return comparison ? eval_bool(context, instruction->block->owner->owner, boolean)
        : eval_integer(context, instruction->block->owner->owner,
                       instruction->dest->type, result);
}

static eval_value_t *
eval_primitive_comparison(eval_context_t *context, eval_frame_t *frame,
    const ir_instr_t *call, eval_value_t **arguments, size_t count)
{
    if (count != 2 || !call->dest) return nullptr;
    int relation = 0;
    bool unordered = false;
    double left_number = 0, right_number = 0;
    bool left_float = false, right_float = false;
    bool left_numeric = eval_numeric(arguments[0], &left_number, &left_float);
    bool right_numeric = eval_numeric(arguments[1], &right_number, &right_float);
    if (left_numeric && right_numeric && (left_float || right_float)) {
        unordered = isnan(left_number) || isnan(right_number);
        if (!unordered)
            relation = left_number < right_number ? -1
                : left_number > right_number ? 1 : 0;
    } else {
        ir_lit_t left = {0}, right = {0};
        if (!eval_integer_operand(arguments[0], &left)
            || !eval_integer_operand(arguments[1], &right)) return nullptr;
        if (left.neg != right.neg) relation = left.neg ? -1 : 1;
        else if (left.mag == right.mag) relation = 0;
        else if (left.neg) relation = left.mag > right.mag ? -1 : 1;
        else relation = left.mag < right.mag ? -1 : 1;
    }
    n00bb_comparison_t comparison = {0};
    parse_sym_entry_t *const *members = n00bb_comparison_members(
        frame->context->analysis, &comparison, call->dest->type);
    size_t selected = unordered ? 3 : relation < 0 ? 0 : relation > 0 ? 2 : 1;
    parse_sym_entry_t *member = members ? members[selected] : nullptr;
    n00bb_enum_value_t *ordinal = member && member->has_static_value
        ? member->static_value : nullptr;
    if (!member || !ordinal) return nullptr;
    ir_int_t value = (ir_int_t)ordinal->magnitude;
    return eval_integer(context, call->block->owner->owner, member->type,
                        ordinal->negative ? -value : value);
}

static bool
eval_named(ir_func_t *function, core_string_t module, core_string_t name)
{
    return function && function->owner
        && core_string_eq(ir_module_name(function->owner), module)
        && core_string_eq(function->name, name);
}

static bool
eval_text(eval_value_t *value, core_string_t *out)
{
    if (value && value->kind == EVAL_ZERO) {
        *out = CORE_STRING_STATIC("");
        return true;
    }
    if (!value || value->kind != EVAL_INIT || !value->init
        || value->init->kind != IR_GLOBAL_INIT_STRING) return false;
    *out = value->init->string;
    return true;
}

static eval_value_t *
eval_string(eval_context_t *context, core_string_t text)
{
    ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
    char *bytes = eval_alloc(context, text.u8_bytes ? text.u8_bytes : 1);
    if (!init || !bytes) return nullptr;
    if (text.u8_bytes) memcpy(bytes, text.data, text.u8_bytes);
    init->kind = IR_GLOBAL_INIT_STRING;
    init->string = core_string_borrow(bytes, text.u8_bytes);
    return eval_init_value(context, init);
}

static uint8_t
eval_encoding(core_string_t text)
{
    for (size_t i = 0; i < text.u8_bytes; i++)
        if ((uint8_t)text.data[i] >= 0x80) return 2;
    return 1;
}

static eval_value_t *
eval_function_integer(eval_context_t *context, ir_func_t *function,
                      ir_uint_t raw)
{
    return eval_integer(context, function->owner,
        th_resolve(th_func_ret(function->type)), raw);
}

static eval_value_t *
eval_sequence_string(eval_context_t *context, eval_value_t *value,
                     size_t at, size_t count)
{
    size_t length = 0;
    if (!eval_sequence_count(context, value, &length) || at > length
        || count > length - at) return nullptr;
    char *bytes = eval_alloc(context, count ? count : 1);
    if (!bytes) return nullptr;
    for (size_t i = 0; i < count; i++) {
        eval_value_t *item = eval_sequence_item(context, value, at + i);
        ir_lit_t byte;
        if (!eval_integer_operand(item, &byte)) return nullptr;
        bytes[i] = (char)eval_raw(byte);
    }
    return eval_string(context, core_string_borrow(bytes, count));
}

static eval_value_t *
eval_string_intrinsic(eval_context_t *context, ir_func_t *function,
                      eval_value_t **arguments, size_t count)
{
    if (!function->owner
        || !core_string_eq(ir_module_name(function->owner),
                           CORE_STRING_STATIC("builtin.string.core"))) return nullptr;
    core_string_t name = function->name;
    if (core_string_eq(name, CORE_STRING_STATIC("__string_make_rich"))
        && count == 1) {
        eval_value_t *value = eval_new(context, EVAL_RICH);
        if (!value) return nullptr;
        value->rich.body = arguments[0];
        value->rich.type = arguments[0] && arguments[0]->kind == EVAL_CELL
            ? arguments[0]->cell->type : nullptr;
        return value;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("__string_rich_body"))
        && count == 1 && arguments[0] && arguments[0]->kind == EVAL_RICH)
        return arguments[0]->rich.body;
    core_string_t left = {0}, right = {0};
    eval_value_t *first = count ? arguments[0] : nullptr;
    eval_value_t *second = count > 1 ? arguments[1] : nullptr;
    if (first && first->kind == EVAL_CELL)
        first = eval_cell_contents(context, first->cell);
    if (second && second->kind == EVAL_CELL)
        second = eval_cell_contents(context, second->cell);
    if (first) (void)eval_text(first, &left);
    if (second) (void)eval_text(second, &right);
    if ((eval_named(function, CORE_STRING_STATIC("builtin.string.core"),
                    CORE_STRING_STATIC("__string_tag"))
        || core_string_eq(name, CORE_STRING_STATIC("tag"))) && left.data)
        return eval_function_integer(context, function, left.u8_bytes <= 14 ? 0 : 1);
    if ((core_string_eq(name, CORE_STRING_STATIC("__string_encoding_bits"))
        || core_string_eq(name, CORE_STRING_STATIC("encoding"))
        || core_string_eq(name, CORE_STRING_STATIC("encoding_of"))) && left.data)
        return eval_function_integer(context, function, eval_encoding(left));
    if ((core_string_eq(name, CORE_STRING_STATIC("__string_byte_len"))
        || core_string_eq(name, CORE_STRING_STATIC("byte_len"))) && left.data)
        return eval_function_integer(context, function, left.u8_bytes);
    if (core_string_eq(name, CORE_STRING_STATIC("len")) && left.data) {
        uint64_t chars = 0;
        for (size_t i = 0; i < left.u8_bytes; i++)
            chars += ((uint8_t)left.data[i] & 0xc0) != 0x80;
        return eval_function_integer(context, function, chars);
    }
    if ((core_string_eq(name, CORE_STRING_STATIC("__string_byte"))
        || core_string_eq(name, CORE_STRING_STATIC("byte_at")))
        && count == 2 && left.data) {
        ir_lit_t at;
        if (!eval_integer_operand(arguments[1], &at)
            || eval_raw(at) >= left.u8_bytes) return nullptr;
        return eval_function_integer(context, function,
            (uint8_t)left.data[(size_t)eval_raw(at)]);
    }
    if (core_string_eq(name, CORE_STRING_STATIC("byte_slice"))
        && count == 3 && left.data) {
        ir_lit_t first_lit, last_lit;
        if (!eval_integer_operand(arguments[1], &first_lit)
            || !eval_integer_operand(arguments[2], &last_lit)) return nullptr;
        ir_int_t length = (ir_int_t)left.u8_bytes;
        ir_int_t first = (ir_int_t)eval_raw(first_lit);
        ir_int_t last = (ir_int_t)eval_raw(last_lit);
        if (first < 0) first += length;
        if (last < 0) last += length + 1;
        else if (last > length) last = length;
        if (first < 0 || last < 0 || first >= length || first >= last)
            return eval_string(context, CORE_STRING_STATIC(""));
        return eval_string(context, core_string_borrow(left.data + first,
            (size_t)(last - first)));
    }
    if (core_string_eq(name, CORE_STRING_STATIC("byte_index"))
        && count == 2 && left.data) {
        ir_lit_t at_lit;
        if (!eval_integer_operand(arguments[1], &at_lit)) return nullptr;
        ir_int_t at = (ir_int_t)eval_raw(at_lit);
        if (at < 0) at += (ir_int_t)left.u8_bytes;
        if (at < 0 || at >= (ir_int_t)left.u8_bytes) return nullptr;
        return eval_function_integer(context, function, (uint8_t)left.data[at]);
    }
    if (core_string_eq(name, CORE_STRING_STATIC("find_bytes"))
        && count >= 2 && left.data && right.data) {
        size_t start = 0, end = left.u8_bytes;
        ir_lit_t bound;
        if (count > 2 && arguments[2] && eval_integer_operand(arguments[2], &bound))
            start = (size_t)eval_raw(bound);
        if (count > 3 && arguments[3] && eval_integer_operand(arguments[3], &bound))
            end = (size_t)eval_raw(bound);
        if (start > left.u8_bytes || end > left.u8_bytes || start > end
            || right.u8_bytes > end - start)
            return eval_simple(context, IR_GLOBAL_INIT_NIL);
        bool found = right.u8_bytes == 0;
        size_t at = start;
        for (; !found && at + right.u8_bytes <= end; at++) {
            if (memcmp(left.data + at, right.data, right.u8_bytes) == 0) {
                found = true;
                break;
            }
        }
        if (!found) return eval_simple(context, IR_GLOBAL_INIT_NIL);
        return eval_function_integer(context, function, at);
    }
    if ((core_string_eq(name, CORE_STRING_STATIC("__string_make"))
        || core_string_eq(name, CORE_STRING_STATIC("from_raw"))) && count >= 2) {
        ir_lit_t at_lit = ir_lit_of(0), count_lit;
        bool make = core_string_eq(name, CORE_STRING_STATIC("__string_make"));
        if (make) {
            if (count < 3 || !eval_integer_operand(arguments[1], &at_lit)
                || !eval_integer_operand(arguments[2], &count_lit)) return nullptr;
        } else if (!eval_integer_operand(arguments[1], &count_lit)
            || (count > 2 && arguments[2]->kind != EVAL_MISSING
                && !eval_integer_operand(arguments[2], &at_lit))) return nullptr;
        ir_int_t signed_count = (ir_int_t)eval_raw(count_lit);
        if (signed_count < 0) return nullptr;
        return eval_sequence_string(context, arguments[0],
            (size_t)eval_raw(at_lit), (size_t)signed_count);
    }
    if (core_string_eq(name, CORE_STRING_STATIC("join"))
        && count == 2 && right.data) {
        size_t items = 0;
        if (!eval_sequence_count(context, arguments[0], &items)) return nullptr;
        core_buffer_t joined = {0};
        for (size_t i = 0; i < items; i++) {
            if (i) core_buffer_append(&joined, right.data, right.u8_bytes);
            eval_value_t *item = eval_sequence_item(context, arguments[0], i);
            core_string_t text;
            if (!eval_text(item, &text)) {
                core_buffer_release(&joined);
                return nullptr;
            }
            core_buffer_append(&joined, text.data, text.u8_bytes);
        }
        eval_value_t *result = eval_string(context, core_buffer_string(&joined));
        core_buffer_release(&joined);
        return result;
    }
    if ((core_string_eq(name, CORE_STRING_STATIC("__byte_array"))
        || core_string_eq(name, CORE_STRING_STATIC("__text_byte_array")))
        && count == 1 && left.data) {
        ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
        ir_global_init_value_t *items = left.u8_bytes
            ? eval_alloc(context, left.u8_bytes * sizeof(*items)) : nullptr;
        if (!init || (left.u8_bytes && !items)) return nullptr;
        init->kind = IR_GLOBAL_INIT_SEQUENCE;
        init->aggregate.items = items;
        init->aggregate.count = left.u8_bytes;
        for (size_t i = 0; i < left.u8_bytes; i++) {
            items[i].kind = IR_GLOBAL_INIT_INT;
            items[i].integer = ir_lit_of((uint8_t)left.data[i]);
        }
        return eval_init_value(context, init);
    }
    if (core_string_eq(name, CORE_STRING_STATIC("__add"))
        && count == 2 && left.data && right.data) {
        core_buffer_t joined = {0};
        core_buffer_append(&joined, left.data, left.u8_bytes);
        core_buffer_append(&joined, right.data, right.u8_bytes);
        eval_value_t *result = eval_string(context,
            core_buffer_string(&joined));
        core_buffer_release(&joined);
        return result;
    }
    if (core_string_eq(name, CORE_STRING_STATIC("__equal"))
        && count == 2 && left.data && right.data)
        return eval_bool(context, function->owner, core_string_eq(left, right));
    if (core_string_eq(name, CORE_STRING_STATIC("text"))
        || core_string_eq(name, CORE_STRING_STATIC("empty_string")))
        return count ? eval_string(context, left) : eval_string(context,
            CORE_STRING_STATIC(""));
    if (core_string_eq(name, CORE_STRING_STATIC("decode_escapes"))
        && count == 1 && left.data) {
        core_buffer_t decoded = {0};
        bool valid = true;
        for (size_t i = 0; valid && i < left.u8_bytes;) {
            uint8_t c = (uint8_t)left.data[i++];
            if (c != '\\') {
                core_buffer_append(&decoded, (const char *)&c, 1);
                continue;
            }
            if (i == left.u8_bytes) return nullptr;
            uint8_t e = (uint8_t)left.data[i++];
            uint32_t cp = 0;
            switch (e) {
            case 'a': cp = 7; break; case 'b': cp = 8; break;
            case 'f': cp = 12; break; case 'n': cp = 10; break;
            case 'r': cp = 13; break; case 't': cp = 9; break;
            case 'v': cp = 11; break; case '0': cp = 0; break;
            case '\\': case '"': case '\'': cp = e; break;
            default: {
                size_t digits = e == 'x' ? 2 : e == 'u' ? 4 : e == 'U' ? 8 : 0;
                if (!digits || digits > left.u8_bytes - i) return nullptr;
                for (size_t k = 0; k < digits; k++) {
                    uint8_t digit = (uint8_t)left.data[i++];
                    uint32_t value = digit >= '0' && digit <= '9' ? digit - '0'
                        : digit >= 'a' && digit <= 'f' ? digit - 'a' + 10
                        : digit >= 'A' && digit <= 'F' ? digit - 'A' + 10
                        : UINT32_MAX;
                    if (value == UINT32_MAX) return nullptr;
                    cp = (cp << 4) | value;
                }
                if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
                    return nullptr;
            }
            }
            if (cp <= 0x7f) {
                uint8_t byte = (uint8_t)cp;
                core_buffer_append(&decoded, (const char *)&byte, 1);
            } else if (cp <= 0x7ff) {
                uint8_t bytes[] = {0xc0 | (cp >> 6), 0x80 | (cp & 63)};
                core_buffer_append(&decoded, (const char *)bytes, 2);
            } else if (cp <= 0xffff) {
                uint8_t bytes[] = {0xe0 | (cp >> 12),
                    0x80 | ((cp >> 6) & 63), 0x80 | (cp & 63)};
                core_buffer_append(&decoded, (const char *)bytes, 3);
            } else {
                uint8_t bytes[] = {0xf0 | (cp >> 18),
                    0x80 | ((cp >> 12) & 63), 0x80 | ((cp >> 6) & 63),
                    0x80 | (cp & 63)};
                core_buffer_append(&decoded, (const char *)bytes, 4);
            }
        }
        eval_value_t *result = valid
            ? eval_string(context, core_buffer_string(&decoded)) : nullptr;
        core_buffer_release(&decoded);
        return result;
    }
    return nullptr;
}

static bool
eval_is_failure(const eval_value_t *value)
{
    if (!value) return false;
    if (value->kind == EVAL_INIT && value->init
        && value->init->kind == IR_GLOBAL_INIT_VARIANT
        && value->init->aggregate.count == 1)
        return core_string_eq(value->init->aggregate.items[0].member,
            CORE_STRING_STATIC("error"));
    if (value->kind == EVAL_COMPOSITE && value->composite
        && value->composite->kind == IR_GLOBAL_INIT_VARIANT
        && value->composite->count == 1)
        return core_string_eq(value->composite->members[0],
            CORE_STRING_STATIC("error"));
    return false;
}

static eval_value_t *
eval_variant(eval_context_t *context, core_string_t member, eval_value_t *payload)
{
    if (!payload) return nullptr;
    if (payload->kind != EVAL_INIT || !payload->init) {
        eval_composite_t *composite = eval_alloc(context, sizeof(*composite));
        eval_value_t **items = eval_alloc(context, sizeof(*items));
        core_string_t *members = eval_alloc(context, sizeof(*members));
        eval_value_t *result = eval_new(context, EVAL_COMPOSITE);
        if (!composite || !items || !members || !result) return nullptr;
        composite->kind = IR_GLOBAL_INIT_VARIANT;
        composite->items = items;
        composite->members = members;
        composite->count = 1;
        items[0] = payload;
        members[0] = member;
        result->composite = composite;
        return result;
    }
    ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
    ir_global_init_value_t *item = eval_alloc(context, sizeof(*item));
    if (!init || !item) return nullptr;
    *item = *payload->init;
    item->member = member;
    init->kind = IR_GLOBAL_INIT_VARIANT;
    init->aggregate.items = item;
    init->aggregate.count = 1;
    return eval_init_value(context, init);
}

static bool
eval_sequence_count(eval_context_t *context, eval_value_t *value, size_t *count)
{
    if (value && value->kind == EVAL_CELL && value->cell)
        value = eval_cell_contents(context, value->cell);
    if (value && value->kind == EVAL_MEMORY) {
        *count = value->memory.bytes.u8_bytes - value->memory.offset;
        return true;
    }
    if (value && value->kind == EVAL_INIT && value->init
        && value->init->kind == IR_GLOBAL_INIT_SEQUENCE) {
        *count = value->init->aggregate.count;
        return true;
    }
    if (value && value->kind == EVAL_COMPOSITE && value->composite
        && value->composite->kind == IR_GLOBAL_INIT_SEQUENCE) {
        *count = value->composite->count;
        return true;
    }
    return false;
}

static eval_value_t *
eval_scalar_byte(eval_context_t *context, eval_cell_t *cell, size_t index)
{
    if (!cell || !cell->by_index || !cell->parent) return nullptr;
    eval_value_t *base = eval_cell_contents(context, cell->parent);
    if (!base) return nullptr;
    th_type *type = cell->parent->type ? cell->parent->type : base->value_type;
    uint64_t width = 0;
    bool is_signed = false;
    ir_uint_t raw = 0;
    if (base->kind == EVAL_ZERO) {
        if (!n00bb_integer_representation(type, &width, &is_signed)) return nullptr;
    } else if (base->kind == EVAL_INIT && base->init) {
        if (base->init->kind == IR_GLOBAL_INIT_INT) {
            if (!n00bb_integer_representation(type, &width, &is_signed))
                return nullptr;
            raw = eval_raw(base->init->integer);
        } else if (base->init->kind == IR_GLOBAL_INIT_FLOAT) {
            uint64_t bits = 0;
            double floating = base->init->floating;
            memcpy(&bits, &floating, sizeof bits);
            width = 64;
            raw = bits;
        } else if (base->init->kind == IR_GLOBAL_INIT_BOOL) {
            width = 8;
            raw = base->init->boolean;
        } else return nullptr;
    } else return nullptr;
    if (index >= (width + 7) / 8) return nullptr;
    return eval_literal(context, IR_GLOBAL_INIT_INT,
                        ir_lit_of((uint8_t)(raw >> (index * 8))));
}

static eval_value_t *
eval_sequence_item(eval_context_t *context, eval_value_t *value, size_t index)
{
    if (value && value->kind == EVAL_CELL && value->cell) {
        eval_value_t *byte = eval_scalar_byte(context, value->cell, index);
        if (byte) return byte;
        value = eval_cell_contents(context, value->cell);
    }
    if (value && value->kind == EVAL_MEMORY
        && index < value->memory.bytes.u8_bytes - value->memory.offset)
        return eval_literal(context, IR_GLOBAL_INIT_INT,
            ir_lit_of((uint8_t)value->memory.bytes.data[
                value->memory.offset + index]));
    if (value && value->kind == EVAL_INIT && value->init
        && value->init->kind == IR_GLOBAL_INIT_SEQUENCE
        && index < value->init->aggregate.count)
        return eval_init_value(context,
            (ir_global_init_value_t *)&value->init->aggregate.items[index]);
    if (value && value->kind == EVAL_COMPOSITE && value->composite
        && value->composite->kind == IR_GLOBAL_INIT_SEQUENCE
        && index < value->composite->count) {
        eval_value_t *item = value->composite->items[index];
        if (item && item->kind == EVAL_CELL)
            item = eval_cell_contents(context, item->cell);
        return item;
    }
    return nullptr;
}

static bool
eval_name_is(core_string_t name, core_string_t base)
{
    return core_string_eq(name, base)
        || (name.u8_bytes > base.u8_bytes
            && core_string_starts_with(name, base)
            && name.data[base.u8_bytes] == '#');
}

static bool
eval_equal_values(eval_value_t *left, eval_value_t *right)
{
    if (left == right) return true;
    if (!left || !right || left->kind != right->kind) return false;
    if (left->kind == EVAL_ZERO) return true;
    if (left->kind != EVAL_INIT || !left->init || !right->init
        || left->init->kind != right->init->kind) return false;
    switch (left->init->kind) {
    case IR_GLOBAL_INIT_BOOL: return left->init->boolean == right->init->boolean;
    case IR_GLOBAL_INIT_INT:
        return eval_raw(left->init->integer) == eval_raw(right->init->integer);
    case IR_GLOBAL_INIT_FLOAT:
        return left->init->floating == right->init->floating;
    case IR_GLOBAL_INIT_STRING:
        return core_string_eq(left->init->string, right->init->string);
    case IR_GLOBAL_INIT_NIL: return true;
    case IR_GLOBAL_INIT_SEQUENCE: case IR_GLOBAL_INIT_TUPLE:
    case IR_GLOBAL_INIT_RECORD: case IR_GLOBAL_INIT_VARIANT:
        if (left->init->aggregate.count != right->init->aggregate.count)
            return false;
        for (size_t i = 0; i < left->init->aggregate.count; i++) {
            eval_value_t a = {.kind = EVAL_INIT,
                .init = (ir_global_init_value_t *)&left->init->aggregate.items[i]};
            eval_value_t b = {.kind = EVAL_INIT,
                .init = (ir_global_init_value_t *)&right->init->aggregate.items[i]};
            if (!eval_equal_values(&a, &b)) return false;
        }
        return true;
    default: return false;
    }
}

static eval_value_t *
eval_memory_value(eval_context_t *context, core_string_t bytes)
{
    eval_value_t *value = eval_new(context, EVAL_MEMORY);
    if (value) value->memory.bytes = bytes;
    return value;
}

static bool
eval_secret(eval_context_t *context, size_t at, size_t width,
            uint64_t *result)
{
    ir_global_t *global = context->hash_secret;
    if (!context->hash_secret_ready) {
        context->hash_secret_ready = true;
        for (size_t u = 0; u < context->analysis->units.len; u++) {
            ir_module_t *module = tu_state(
                context->analysis->units.data[u])->ir_module;
            if (!module || !core_string_eq(ir_module_name(module),
                    CORE_STRING_STATIC("builtin.hashing"))) continue;
            global = ir_global_find(module,
                CORE_STRING_STATIC("builtin.hashing.secret"));
            if (!global)
                global = ir_global_find(module, CORE_STRING_STATIC("secret"));
            context->hash_secret = global;
            break;
        }
    }
    eval_value_t *address = eval_global_reference(context, global, true);
    if (!address || !address->cell) return false;
    eval_value_t *value = address->cell->content;
    ir_global_init_value_t *init = value && value->kind == EVAL_INIT
        ? value->init : address->cell->value;
    if (!init || init->kind != IR_GLOBAL_INIT_SEQUENCE
        || at > init->aggregate.count
        || width > init->aggregate.count - at) return false;
    uint64_t word = 0;
    for (size_t i = 0; i < width; i++) {
        const ir_global_init_value_t *item = &init->aggregate.items[at + i];
        if (item->kind != IR_GLOBAL_INIT_INT) return false;
        word |= (uint64_t)(uint8_t)eval_raw(item->integer) << (8 * i);
    }
    *result = word;
    return true;
}

static eval_value_t *
eval_hash_intrinsic(eval_context_t *context, ir_func_t *function,
                    eval_value_t **arguments, size_t count)
{
    if (!function->owner) return nullptr;
    core_string_t owner = ir_module_name(function->owner);
    core_string_t name = function->name;
    if (core_string_eq(owner, CORE_STRING_STATIC("builtin.string.core"))
        && core_string_eq(name, CORE_STRING_STATIC("__text_bytes"))
        && count == 1) {
        eval_value_t *source = arguments[0];
        if (source && source->kind == EVAL_CELL) source = source->cell->content;
        core_string_t text;
        if (!eval_text(source, &text)) return nullptr;
        return eval_memory_value(context, text);
    }
    if (!core_string_eq(owner, CORE_STRING_STATIC("builtin.hashing")))
        return nullptr;
    bool secret32 = core_string_eq(name, CORE_STRING_STATIC("key32"));
    bool secret64 = core_string_eq(name, CORE_STRING_STATIC("key64"));
    if ((secret32 || secret64) && count == 1) {
        ir_lit_t at;
        uint64_t word;
        if (!eval_integer_operand(arguments[0], &at)
            || !eval_secret(context, (size_t)eval_raw(at),
                secret32 ? 4 : 8, &word)) return nullptr;
        return eval_function_integer(context, function, word);
    }
    size_t width = core_string_eq(name, CORE_STRING_STATIC("in8")) ? 1
        : core_string_eq(name, CORE_STRING_STATIC("in32")) ? 4
        : core_string_eq(name, CORE_STRING_STATIC("in64")) ? 8 : 0;
    if (width && count == 2 && arguments[0]
        && arguments[0]->kind == EVAL_MEMORY) {
        ir_lit_t at;
        if (!eval_integer_operand(arguments[1], &at)) return nullptr;
        size_t offset = arguments[0]->memory.offset + (size_t)eval_raw(at);
        core_string_t bytes = arguments[0]->memory.bytes;
        if (offset > bytes.u8_bytes || width > bytes.u8_bytes - offset)
            return nullptr;
        uint64_t word = 0;
        for (size_t i = 0; i < width; i++)
            word |= (uint64_t)(uint8_t)bytes.data[offset + i] << (8 * i);
        return eval_function_integer(context, function, word);
    }
    return nullptr;
}

static eval_value_t *
eval_abi_intrinsic(eval_context_t *context, ir_func_t *function,
                   eval_value_t **arguments, size_t count)
{
    size_t width = 0;
    if (core_string_eq(function->name, CORE_STRING_STATIC("n00bb_load_le_u32"))
        || core_string_eq(function->name, CORE_STRING_STATIC("__load_le_u32")))
        width = 4;
    else if (core_string_eq(function->name,
                 CORE_STRING_STATIC("n00bb_load_le_u64"))
        || core_string_eq(function->name, CORE_STRING_STATIC("__load_le_u64")))
        width = 8;
    if (width && count == 1) {
        uint64_t word = 0;
        for (size_t i = 0; i < width; i++) {
            eval_value_t *source = arguments[0];
            size_t index = i;
            if (source && source->kind == EVAL_CELL && source->cell
                && source->cell->by_index && source->cell->parent) {
                index += source->cell->index;
                source = eval_cell_contents(context, source->cell->parent);
            }
            eval_value_t *item = eval_sequence_item(context, source, index);
            ir_lit_t byte;
            if (!eval_integer_operand(item, &byte)) return nullptr;
            word |= (uint64_t)(uint8_t)eval_raw(byte) << (8 * i);
        }
        return eval_function_integer(context, function, word);
    }
    if (count != 1
        || (!core_string_eq(function->name,
                CORE_STRING_STATIC("n00b_builtin_abi_ref_address"))
            && !core_string_eq(function->name,
                CORE_STRING_STATIC("__abi_ref_address")))) return nullptr;
    eval_value_t *result = eval_new(context, EVAL_ADDRESS);
    if (!result) return nullptr;
    eval_value_t *value = arguments[0];
    if (value && value->kind == EVAL_MEMORY) {
        result->address = (ir_uint_t)(uintptr_t)value->memory.bytes.data
            + value->memory.offset;
        return result;
    }
    if (!value || value->kind != EVAL_CELL || !value->cell) return nullptr;
    eval_cell_t *root = value->cell;
    ir_uint_t offset = 0;
    for (eval_cell_t *cell = root; cell; cell = cell->parent)
        if (cell->by_index) offset += cell->index;
    while (root->parent) root = root->parent;
    result->address = (ir_uint_t)(uintptr_t)root + offset;
    return result;
}

static eval_value_t *
eval_intrinsic(eval_context_t *context, ir_func_t *function,
               eval_value_t **arguments, size_t count)
{
    eval_value_t *known = eval_abi_intrinsic(context, function,
                                             arguments, count);
    if (known) return known;
    known = eval_hash_intrinsic(context, function, arguments, count);
    if (known) return known;
    known = eval_string_intrinsic(context, function, arguments, count);
    if (known) return known;
    ir_annot_t *native = ir_annot_get(&function->annots,
        CORE_STRING_STATIC("n00bb.abi.native"));
    if (native && native->kind == IR_ANNOT_STR) {
        if (function->owner
            && core_string_eq(ir_module_name(function->owner),
                CORE_STRING_STATIC("builtin.panic"))) {
            core_string_t text = {0};
            eval_value_t *message = count ? arguments[0] : nullptr;
            if (message && message->kind == EVAL_CELL)
                message = eval_cell_contents(context, message->cell);
            if (message && eval_text(message, &text) && text.data) {
                char *copy = eval_alloc(context, text.u8_bytes + 1);
                if (copy) {
                    memcpy(copy, text.data, text.u8_bytes);
                    copy[text.u8_bytes] = 0;
                    context->failure_detail = copy;
                }
            }
            if (!context->failure_detail)
                context->failure_detail =
                    "static evaluation reached a panic or bounds trap";
            return nullptr;
        }
        context->failure_detail =
            "static evaluation cannot perform external effects or resolve a host address";
        return nullptr;
    }
    return nullptr;
}

static eval_value_t *
eval_atomic(eval_context_t *context, eval_frame_t *frame,
          const ir_instr_t *instruction)
{
    eval_value_t *address = eval_address(frame,
        ir_operand_value(&instruction->operands[0]));
    eval_value_t *current = eval_dereference(frame, address);
    if (!current) return nullptr;
    if (instruction->op == IR_OP_ATOMIC_CAS) {
        eval_value_t *expected = eval_read(frame,
            ir_operand_value(&instruction->operands[1]));
        eval_value_t *desired = eval_read(frame,
            ir_operand_value(&instruction->operands[2]));
        if (expected && expected->kind == EVAL_CELL)
            expected = eval_dereference(frame, expected);
        if (desired && desired->kind == EVAL_CELL)
            desired = eval_dereference(frame, desired);
        bool exchanged = expected && desired
            && eval_equal_values(current, expected);
        if (exchanged && !eval_store(frame, address, desired)) return nullptr;
        return eval_bool(context, instruction->block->owner->owner, exchanged);
    }
    eval_value_t *operand = eval_read(frame,
        ir_operand_value(&instruction->operands[2]));
    if (operand && operand->kind == EVAL_CELL)
        operand = eval_dereference(frame, operand);
    if (!operand) return nullptr;
    core_string_t operation = instruction->operands[1].name;
    if (current->kind == EVAL_INIT && current->init
        && current->init->kind == IR_GLOBAL_INIT_BOOL
        && operand->kind == EVAL_INIT && operand->init
        && operand->init->kind == IR_GLOBAL_INIT_BOOL
        && core_string_eq(operation, CORE_STRING_STATIC("xchg"))) {
        if (!eval_store(frame, address, operand)) return nullptr;
        return current;
    }
    ir_lit_t left = {0}, right = {0};
    if (!eval_integer_operand(current, &left)
        || !eval_integer_operand(operand, &right)) return nullptr;
    ir_uint_t a = eval_raw(left), b = eval_raw(right), updated = 0;
    if (core_string_eq(operation, CORE_STRING_STATIC("xchg"))) updated = b;
    else if (core_string_eq(operation, CORE_STRING_STATIC("add")))
        updated = a + b;
    else if (core_string_eq(operation, CORE_STRING_STATIC("sub")))
        updated = a - b;
    else if (core_string_eq(operation, CORE_STRING_STATIC("or")))
        updated = a | b;
    else if (core_string_eq(operation, CORE_STRING_STATIC("and")))
        updated = a & b;
    else return nullptr;
    eval_value_t *replacement = eval_integer(context,
        instruction->block->owner->owner, instruction->dest->type, updated);
    if (!replacement || !eval_store(frame, address, replacement))
        return nullptr;
    return current;
}

static eval_value_t *
eval_member_value(eval_frame_t *frame, eval_value_t *value,
                  core_string_t member)
{
    if (value && value->kind == EVAL_CELL)
        value = eval_dereference(frame, value);
    if (value && value->kind == EVAL_INIT && value->init) {
        size_t index = eval_projection(value->init, member, 0, false);
        return index == SIZE_MAX ? nullptr : eval_init_value(frame->context,
            (ir_global_init_value_t *)&value->init->aggregate.items[index]);
    }
    if (value && value->kind == EVAL_COMPOSITE && value->composite)
        for (size_t i = 0; value->composite->members
                && i < value->composite->count; i++)
            if (core_string_eq(value->composite->members[i], member))
                return value->composite->items[i];
    return nullptr;
}

static eval_value_t *
eval_buffer_as_string(eval_context_t *context, eval_frame_t *frame,
                      const ir_instr_t *instruction)
{
    eval_value_t *buffer = eval_read(frame,
        ir_operand_value(&instruction->operands[0]));
    if (buffer && buffer->kind == EVAL_CELL)
        buffer = eval_dereference(frame, buffer);
    eval_value_t *store = eval_member_value(frame, buffer,
        CORE_STRING_STATIC("store"));
    eval_value_t *storage = eval_member_value(frame, store,
        CORE_STRING_STATIC("storage"));
    if (storage && storage->kind == EVAL_CELL)
        storage = eval_dereference(frame, storage);
    eval_value_t *length = eval_member_value(frame, buffer,
        CORE_STRING_STATIC("byte_len"));
    ir_lit_t count_literal;
    size_t stored = 0;
    if (!eval_sequence_count(context, storage, &stored)
        || !eval_integer_operand(length, &count_literal)) return nullptr;
    size_t count = eval_raw(count_literal) < stored
        ? (size_t)eval_raw(count_literal) : stored;
    char *bytes = eval_alloc(context, count ? count : 1);
    if (!bytes) return nullptr;
    for (size_t i = 0; i < count; i++) {
        eval_value_t *item = eval_sequence_item(context, storage, i);
        ir_lit_t byte;
        if (!eval_integer_operand(item, &byte)) return nullptr;
        bytes[i] = (char)eval_raw(byte);
    }
    return eval_string(context, core_string_borrow(bytes, count));
}

static eval_value_t *
eval_pointer_offset(eval_context_t *context, eval_frame_t *frame,
                    const ir_instr_t *instruction)
{
    eval_value_t *base = eval_read(frame,
        ir_operand_value(&instruction->operands[0]));
    eval_value_t *amount = eval_read(frame,
        ir_operand_value(&instruction->operands[1]));
    ir_lit_t literal;
    if (!eval_integer_operand(amount, &literal)) return nullptr;
    ir_int_t delta = (ir_int_t)eval_raw(literal);
    if (base && base->kind == EVAL_MEMORY) {
        eval_value_t *result = eval_new(context, EVAL_MEMORY);
        ir_int_t at = (ir_int_t)base->memory.offset + delta;
        if (!result || at < 0 || (uint64_t)at > base->memory.bytes.u8_bytes)
            return nullptr;
        result->memory = base->memory;
        result->memory.offset = (size_t)at;
        return result;
    }
    if (!base || base->kind != EVAL_CELL || !base->cell) return nullptr;
    eval_cell_t *cell = eval_alloc(context, sizeof(*cell));
    eval_value_t *result = eval_new(context, EVAL_CELL);
    if (!cell || !result) return nullptr;
    if (base->cell->parent && base->cell->by_index) {
        *cell = *base->cell;
        ir_int_t at = (ir_int_t)cell->index + delta;
        if (at < 0) return nullptr;
        cell->index = (size_t)at;
    } else {
        if (delta < 0) return nullptr;
        cell->parent = base->cell;
        cell->by_index = true;
        cell->index = (size_t)delta;
    }
    cell->type = instruction->dest ? instruction->dest->type : cell->type;
    result->cell = cell;
    return result;
}

static eval_value_t *
eval_instruction(eval_context_t *context, eval_frame_t *frame,
                 const ir_instr_t *instruction, bool *advance)
{
    *advance = true;
    switch (instruction->op) {
    case IR_OP_CONST: {
        if (instruction->const_bytes) {
            ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
            if (!init) return nullptr;
            init->kind = IR_GLOBAL_INIT_STRING;
            init->string = core_string_borrow(
                (const char *)instruction->const_bytes,
                instruction->const_byte_len);
            return eval_init_value(context, init);
        }
        if (!instruction->n_operands
            || instruction->operands[0].kind != IR_OPD_CONST) return nullptr;
        if (instruction->operands[0].lit.is_float) {
            ir_global_init_value_t *init = eval_alloc(context, sizeof(*init));
            if (!init) return nullptr;
            init->kind = IR_GLOBAL_INIT_FLOAT;
            init->floating = instruction->operands[0].lit.f;
            return eval_init_value(context, init);
        }
        return eval_integer(context, instruction->block->owner->owner,
            instruction->dest->type, eval_raw(instruction->operands[0].lit.i));
    }
    case IR_OP_ENUM_CONST: case IR_OP_BITSET_CONST:
        return eval_literal(context, IR_GLOBAL_INIT_INT,
                            instruction->operands[1].lit.i);
    case IR_OP_ENUM_VALUE: case IR_OP_ENUM_FROM_VALUE:
    case IR_OP_BITSET_VALUE: case IR_OP_BITSET_FROM_VALUE:
    case IR_OP_COPY: case IR_OP_CONSUME: case IR_OP_RETAIN_REF:
    case IR_OP_NOMINAL_CAST:
    case IR_OP_OPTION_SOME: case IR_OP_ATOMIC_WRAP:
        return eval_read(frame, ir_operand_value(&instruction->operands[0]));
    case IR_OP_NIL: case IR_OP_OPTION_NONE: case IR_OP_UNDEF:
        return eval_nil(context);
    case IR_OP_AGGREGATE:
        return eval_aggregate(context, frame, instruction);
    case IR_OP_ARRAY_NEW: case IR_OP_ARRAY_NEW_USING: {
        uint32_t at = instruction->op == IR_OP_ARRAY_NEW ? 0
            : instruction->n_operands - 1;
        eval_value_t *length = eval_read(frame,
            ir_operand_value(&instruction->operands[at]));
        ir_lit_t count_literal;
        if (!eval_integer_operand(length, &count_literal)
            || eval_raw(count_literal) > 1000000) return nullptr;
        size_t count = (size_t)eval_raw(count_literal);
        th_type *type = th_resolve(instruction->dest->type);
        th_type *element = th_kind_of(type) == TH_SEQUENCE ? th_seq_elem(type)
            : th_builtin_item(ir_module_types(instruction->block->owner->owner),
                              type, TH_BUILTIN_ARRAY, 0);
        eval_composite_t *composite = eval_alloc(context, sizeof(*composite));
        eval_value_t **items = count
            ? eval_alloc(context, count * sizeof(*items)) : nullptr;
        eval_value_t *result = eval_new(context, EVAL_COMPOSITE);
        if (!element || !composite || !result || (count && !items)) return nullptr;
        for (size_t i = 0; i < count; i++) {
            items[i] = eval_zero(context, element);
            if (!items[i]) return nullptr;
        }
        composite->kind = IR_GLOBAL_INIT_SEQUENCE;
        composite->type = type;
        composite->items = items;
        composite->count = count;
        result->composite = composite;
        return result;
    }
    case IR_OP_ALLOCA: case IR_OP_ALLOC: case IR_OP_ALLOC_USING: {
        eval_cell_t *cell = eval_alloc(context, sizeof(*cell));
        eval_value_t *value = eval_new(context, EVAL_CELL);
        if (!cell || !value) return nullptr;
        cell->type = instruction->operands[0].kind == IR_OPD_TYPE
            ? instruction->operands[0].type : nullptr;
        cell->content = eval_zero_value(context,
            instruction->block->owner->owner, cell->type);
        cell->initialized = instruction->op != IR_OP_ALLOCA
            && !ir_annot_bool(&instruction->annots,
                CORE_STRING_STATIC("ir.allocation_local"));
        if (!cell->initialized) {
            cell->content = eval_new(context, EVAL_MISSING);
            if (!cell->content) return nullptr;
        }
        cell->value = cell->content && cell->content->kind == EVAL_INIT
            ? cell->content->init : nullptr;
        if (!cell->content) return nullptr;
        value->cell = cell;
        return value;
    }
    case IR_OP_LOAD: {
        eval_value_t *address = eval_address(frame,
            ir_operand_value(&instruction->operands[0]));
        return eval_dereference(frame, address);
    }
    case IR_OP_BUFFER_AS_STRING: {
        return eval_buffer_as_string(context, frame, instruction);
    }
    case IR_OP_BUFFER_SLICE_END: case IR_OP_FINALIZE: case IR_OP_DEALLOC:
        return eval_nil(context);
    case IR_OP_ATOMIC_RMW: case IR_OP_ATOMIC_CAS:
        return eval_atomic(context, frame, instruction);
    case IR_OP_TYPE_INDEX: {
        eval_value_t *value = eval_new(context, EVAL_TYPE);
        if (!value) return nullptr;
        value->type = instruction->operands[0].type;
        return value;
    }
    case IR_OP_TYPE_OF: {
        eval_value_t *source = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        eval_value_t *value = eval_new(context, EVAL_TYPE);
        if (!value || !source) return nullptr;
        value->type = source->kind == EVAL_BOXED ? source->boxed.type
            : ir_operand_value(&instruction->operands[0])->type;
        return value;
    }
    case IR_OP_TRAIT_METHOD: {
        ir_value_t *receiver_value = ir_operand_value(&instruction->operands[2]);
        eval_value_t *receiver = eval_read(frame, receiver_value);
        if (receiver && receiver->kind == EVAL_CELL)
            receiver = eval_dereference(frame, receiver);
        th_type *type = receiver && receiver->kind == EVAL_BOXED
            ? receiver->boxed.type : receiver && receiver->value_type
                ? receiver->value_type : receiver_value ? receiver_value->type : nullptr;
        eval_method_lookup_t lookup = {.instruction = instruction,
                                       .receiver = type};
        uintptr_t cached = (uintptr_t)core_dict_get(
            &frame->context->method_functions, &lookup, nullptr);
        ir_func_t *method = cached == (uintptr_t)UINTPTR_MAX ? nullptr
            : (ir_func_t *)cached;
        if (!cached) {
            method = n00bb_static_trait_method(frame->context->analysis,
                type, instruction->operands[0].name,
                instruction->operands[1].name);
            eval_method_lookup_t *key = eval_alloc(context, sizeof(*key));
            if (!key) return nullptr;
            *key = lookup;
            core_dict_put(&frame->context->method_functions, key,
                method ? method : (ir_func_t *)(uintptr_t)UINTPTR_MAX);
        }
        eval_value_t *value = eval_new(context, EVAL_FUNCTION);
        if (!method && core_string_eq(instruction->operands[1].name,
                CORE_STRING_STATIC("__cmp"))
            && n00bb_primitive_operator(ir_machine_of(
                instruction->block->owner->owner, type).class,
                instruction->operands[1].name)) {
            value = eval_new(context, EVAL_METHOD);
            if (value) {
                value->method.name = instruction->operands[1].name;
                value->method.receiver = type;
            }
            return value;
        }
        if (!method || !value) return nullptr;
        value->function = method;
        return value;
    }
    case IR_OP_SIZEOF: case IR_OP_ALIGNOF: case IR_OP_TYPEHASH: {
        th_type *type = instruction->operands[0].type;
        if (!type) return nullptr;
        if (instruction->op == IR_OP_TYPEHASH)
            return eval_integer(context, instruction->block->owner->owner,
                instruction->dest->type,
                th_hash(ir_module_types(instruction->block->owner->owner), type));
        const ir_final_layout_t *layout = ir_layout_final_visible(
            instruction->block->owner->owner, type,
            ir_module_target(instruction->block->owner->owner));
        if (!layout) return nullptr;
        return eval_integer(context, instruction->block->owner->owner,
            instruction->dest->type, instruction->op == IR_OP_SIZEOF
                ? (layout->intrinsic_bits + 7) / 8 : layout->alignment_bytes);
    }
    case IR_OP_BOX: {
        eval_value_t *payload = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        eval_value_t *value = eval_new(context, EVAL_BOXED);
        const ir_value_t *source = ir_operand_value(&instruction->operands[0]);
        if (!value || !payload || !source) return nullptr;
        value->boxed.value = payload;
        value->boxed.type = source->type;
        return value;
    }
    case IR_OP_BOX_RAW: case IR_OP_BOX_FROM_RAW: case IR_OP_TYPE_NARROW: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        return value && value->kind == EVAL_BOXED ? value->boxed.value : value;
    }
    case IR_OP_TYPE_TEST: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        th_type *wanted = instruction->operands[1].type;
        if (!value || value->kind != EVAL_BOXED || !wanted) return nullptr;
        uint64_t left = th_hash(ir_module_types(instruction->block->owner->owner),
                                value->boxed.type);
        uint64_t right = th_hash(ir_module_types(instruction->block->owner->owner),
                                 wanted);
        return eval_bool(context, instruction->block->owner->owner, left == right);
    }
    case IR_OP_BITCAST:
        return eval_read(frame, ir_operand_value(&instruction->operands[0]));
    case IR_OP_OFFSET:
        return eval_pointer_offset(context, frame, instruction);
    case IR_OP_ADDRESS_OF: {
        const ir_value_t *source = ir_operand_value(&instruction->operands[0]);
        ir_instr_t *defined = source ? source->def : nullptr;
        if (defined && defined->op == IR_OP_LOAD && defined->n_operands) {
            eval_value_t *address = eval_address(frame,
                ir_operand_value(&defined->operands[0]));
            if (address) {
                core_dict_put(&frame->addresses, (void *)source, address);
                return address;
            }
        }
        eval_value_t *existing = eval_address(frame, source);
        if (existing && existing->kind == EVAL_CELL) return existing;
        eval_value_t *contents = eval_read(frame, source);
        eval_cell_t *cell = eval_alloc(context, sizeof(*cell));
        eval_value_t *value = eval_new(context, EVAL_CELL);
        if (!cell || !value || !contents) return nullptr;
        cell->content = contents;
        cell->value = contents->kind == EVAL_INIT ? contents->init : nullptr;
        cell->type = source ? source->type : nullptr;
        cell->initialized = contents->kind != EVAL_MISSING;
        value->cell = cell;
        core_dict_put(&frame->addresses, (void *)source, value);
        return value;
    }
    case IR_OP_CAST: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        ir_machine_t destination = ir_machine_of(instruction->block->owner->owner,
                                                 instruction->dest->type);
        if (destination.class == IR_CLASS_FLOAT) {
            double number;
            bool floating;
            if (!eval_numeric(value, &number, &floating)) return nullptr;
            return eval_float(context, number);
        }
        if (value && value->kind == EVAL_INIT && value->init
            && value->init->kind == IR_GLOBAL_INIT_FLOAT) {
            long double number = (long double)value->init->floating;
            bool valid = isfinite(number);
            if (valid) number = trunc(number);
            if (valid && destination.class == IR_CLASS_SINT) {
                long double limit = ldexp(1.0L, destination.width - 1);
                valid = number >= -limit && number < limit;
            } else if (valid) {
                long double limit = ldexp(1.0L, destination.width);
                valid = number >= 0 && number < limit;
            }
            if (!valid) {
                context->failure_detail =
                    "out-of-range floating conversion during static evaluation";
                return nullptr;
            }
            ir_uint_t raw = destination.class == IR_CLASS_SINT
                ? (ir_uint_t)(ir_int_t)number : (ir_uint_t)number;
            return eval_integer(context, instruction->block->owner->owner,
                                instruction->dest->type, raw);
        }
        ir_lit_t literal;
        if (!eval_integer_operand(value, &literal)) return nullptr;
        if (ir_instr_has_mod(instruction, CORE_STRING_STATIC("trap"))
            && !eval_literal_fits(destination, literal)) {
            context->failure_detail = "integer overflow during static evaluation";
            return nullptr;
        }
        return eval_integer(context, instruction->block->owner->owner,
                            instruction->dest->type, eval_raw(literal));
    }
    case IR_OP_SEQUENCE_LENGTH: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        size_t count = 0;
        core_string_t text;
        if (eval_text(value, &text)) count = text.u8_bytes;
        else if (value && value->kind == EVAL_INIT && value->init
            && value->init->kind == IR_GLOBAL_INIT_SEQUENCE)
            count = value->init->aggregate.count;
        else if (value && value->kind == EVAL_COMPOSITE && value->composite
            && value->composite->kind == IR_GLOBAL_INIT_SEQUENCE)
            count = value->composite->count;
        else return nullptr;
        return eval_integer(context, instruction->block->owner->owner,
            instruction->dest->type, count);
    }
    case IR_OP_SEQUENCE_GET: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        if (value && value->kind == EVAL_CELL) value = eval_dereference(frame, value);
        eval_value_t *index = eval_read(frame,
            ir_operand_value(&instruction->operands[1]));
        ir_lit_t at;
        if (value && value->kind == EVAL_ZERO)
            return eval_zero(context, instruction->dest->type);
        if (value && value->kind == EVAL_MEMORY
            && eval_integer_operand(index, &at)) {
            size_t offset = value->memory.offset + (size_t)eval_raw(at);
            if (offset >= value->memory.bytes.u8_bytes) return nullptr;
            return eval_integer(context, instruction->block->owner->owner,
                instruction->dest->type,
                (uint8_t)value->memory.bytes.data[offset]);
        }
        core_string_t text;
        if (eval_text(value, &text) && eval_integer_operand(index, &at)) {
            if (eval_raw(at) >= text.u8_bytes) return nullptr;
            return eval_integer(context, instruction->block->owner->owner,
                instruction->dest->type, (uint8_t)text.data[(size_t)eval_raw(at)]);
        }
        if (value && value->kind == EVAL_COMPOSITE && value->composite
            && value->composite->kind == IR_GLOBAL_INIT_SEQUENCE
            && eval_integer_operand(index, &at)
            && eval_raw(at) < value->composite->count)
            return value->composite->items[(size_t)eval_raw(at)];
        if (!value || value->kind != EVAL_INIT || !value->init
            || value->init->kind != IR_GLOBAL_INIT_SEQUENCE
            || !eval_integer_operand(index, &at)
            || eval_raw(at) >= value->init->aggregate.count) return nullptr;
        return eval_init_value(context,
            (ir_global_init_value_t *)&value->init->aggregate.items[
                (size_t)eval_raw(at)]);
    }
    case IR_OP_FIELD: case IR_OP_INDEX: {
        eval_value_t *base = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        if (!base) return nullptr;
        eval_cell_t *parent = base->kind == EVAL_CELL ? base->cell : nullptr;
        if (!parent) {
            parent = eval_alloc(context, sizeof(*parent));
            if (!parent) return nullptr;
            parent->content = base;
            parent->value = base->kind == EVAL_INIT ? base->init : nullptr;
            parent->type = ir_operand_value(&instruction->operands[0])->type;
            parent->initialized = base->kind != EVAL_MISSING;
        }
        eval_cell_t *cell = eval_alloc(context, sizeof(*cell));
        eval_value_t *value = eval_new(context, EVAL_CELL);
        if (!cell || !value) return nullptr;
        cell->parent = parent;
        cell->type = instruction->dest ? instruction->dest->type : nullptr;
        if (instruction->op == IR_OP_FIELD) cell->member = instruction->operands[1].name;
        else {
            eval_value_t *at = eval_read(frame,
                ir_operand_value(&instruction->operands[1]));
            ir_lit_t index;
            if (!eval_integer_operand(at, &index)) return nullptr;
            cell->by_index = true;
            cell->index = (size_t)eval_raw(index);
        }
        value->cell = cell;
        return value;
    }
    case IR_OP_EXTRACT: case IR_OP_EXTRACT_INDEX: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        if (value && value->kind == EVAL_CELL) value = eval_dereference(frame, value);
        if (value && value->kind == EVAL_ZERO)
            return eval_zero(context, instruction->dest->type);
        if (value && value->kind == EVAL_COMPOSITE && value->composite) {
            eval_composite_t *composite = value->composite;
            size_t index = instruction->op == IR_OP_EXTRACT_INDEX
                ? (size_t)eval_raw(instruction->operands[1].lit.i) : 0;
            if (instruction->op == IR_OP_EXTRACT) {
                core_string_t name = instruction->operands[1].name;
                index = composite->count;
                for (size_t i = 0; composite->members && i < composite->count; i++)
                    if (core_string_eq(composite->members[i], name)) {
                        index = i;
                        break;
                    }
            }
            return index < composite->count ? composite->items[index] : nullptr;
        }
        if (!value || value->kind != EVAL_INIT || !value->init
            || (value->init->kind != IR_GLOBAL_INIT_RECORD
                && value->init->kind != IR_GLOBAL_INIT_TUPLE
                && value->init->kind != IR_GLOBAL_INIT_VARIANT)) return nullptr;
        size_t index = instruction->op == IR_OP_EXTRACT_INDEX
            ? (size_t)eval_raw(instruction->operands[1].lit.i) : 0;
        if (instruction->op == IR_OP_EXTRACT) {
            core_string_t name = instruction->operands[1].name;
            index = value->init->aggregate.count;
            for (size_t i = 0; i < value->init->aggregate.count; i++)
                if (core_string_eq(value->init->aggregate.items[i].member, name)) {
                    index = i;
                    break;
                }
        }
        return index < value->init->aggregate.count
            ? eval_init_value(context,
                (ir_global_init_value_t *)&value->init->aggregate.items[index])
            : nullptr;
    }
    case IR_OP_VARIANT_MAKE:
        return eval_variant(context, instruction->operands[0].name,
            eval_read(frame, ir_operand_value(&instruction->operands[1])));
    case IR_OP_VARIANT_TAG: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        if (value && value->kind == EVAL_CELL && value->cell
            && value->cell->content)
            value = value->cell->content;
        if (!value) return nullptr;
        if (value->kind == EVAL_COMPOSITE && value->composite
            && value->composite->kind == IR_GLOBAL_INIT_VARIANT
            && value->composite->count == 1)
            return eval_integer(context, instruction->block->owner->owner,
                instruction->dest->type,
                th_arm_tag(value->composite->members[0]));
        if (value->kind != EVAL_INIT || !value->init
            || value->init->kind != IR_GLOBAL_INIT_VARIANT
            || value->init->aggregate.count != 1) return nullptr;
        return eval_integer(context, instruction->block->owner->owner,
            instruction->dest->type,
            th_arm_tag(value->init->aggregate.items[0].member));
    }
    case IR_OP_VARIANT_PAYLOAD: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        core_string_t member = instruction->operands[1].name;
        if (value && value->kind == EVAL_CELL && value->cell
            && value->cell->content)
            value = value->cell->content;
        if (!value) return nullptr;
        if (value->kind == EVAL_COMPOSITE && value->composite
            && value->composite->kind == IR_GLOBAL_INIT_VARIANT
            && value->composite->count == 1
            && core_string_eq(value->composite->members[0], member))
            return value->composite->items[0];
        if (value->kind != EVAL_INIT || !value->init
            || value->init->kind != IR_GLOBAL_INIT_VARIANT
            || value->init->aggregate.count != 1
            || !core_string_eq(value->init->aggregate.items[0].member, member)) {
            return nullptr;
        }
        return eval_init_value(context,
            (ir_global_init_value_t *)&value->init->aggregate.items[0]);
    }
    case IR_OP_OPTION_GET: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        return value && value->kind == EVAL_CELL
            ? eval_dereference(frame, value) : value;
    }
    case IR_OP_OPTION_IS_NIL: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        if (value && value->kind == EVAL_CELL) value = eval_dereference(frame, value);
        if (!value) return nullptr;
        bool nil = value->kind == EVAL_ZERO
            || (value->kind == EVAL_INIT && value->init
                && value->init->kind == IR_GLOBAL_INIT_NIL);
        return eval_bool(context, instruction->block->owner->owner, nil);
    }
    case IR_OP_OPTION_GET_OR_ELSE: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        if (value && value->kind == EVAL_CELL) value = eval_dereference(frame, value);
        bool nil = value && (value->kind == EVAL_ZERO
            || (value->kind == EVAL_INIT && value->init
                && value->init->kind == IR_GLOBAL_INIT_NIL));
        return nil ? eval_read(frame, ir_operand_value(&instruction->operands[1]))
                   : value;
    }
    case IR_OP_PARAM_PRESENT: {
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        if (!value) return nullptr;
        return eval_bool(context, instruction->block->owner->owner,
                         value->kind != EVAL_MISSING);
    }
    case IR_OP_SELECT: {
        eval_value_t *condition = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        bool take;
        if (!eval_boolean(condition, &take)) return nullptr;
        return eval_read(frame, ir_operand_value(
            &instruction->operands[take ? 1 : 2]));
    }
    case IR_OP_CALLBACK_CREATE: {
        eval_value_t *handler = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        eval_value_t *value = eval_new(context, EVAL_CALLBACK);
        if (!handler || handler->kind != EVAL_FUNCTION || !value) return nullptr;
        value->callback.handler = handler->function;
        value->callback.type = instruction->dest->type;
        if (instruction->n_operands > 1) {
            value->callback.environment = eval_read(frame,
                ir_operand_value(&instruction->operands[1]));
            if (!value->callback.environment) return nullptr;
        }
        return value;
    }
    case IR_OP_CALLBACK_INVOKE: {
        eval_value_t *callback = eval_read(frame,
            ir_operand_value(&instruction->operands[0]));
        if (!callback || callback->kind != EVAL_CALLBACK) return nullptr;
        size_t count = instruction->n_operands - 1;
        eval_value_t **arguments = count
            ? eval_alloc(context, count * sizeof(*arguments)) : nullptr;
        if (count && !arguments) return nullptr;
        for (size_t i = 0; i < count; i++) {
            arguments[i] = eval_read(frame,
                ir_operand_value(&instruction->operands[i + 1]));
            if (!arguments[i]) return nullptr;
        }
        return eval_call(context, callback->callback.handler, arguments, count);
    }
    case IR_OP_CALL: {
        ir_value_t *callee_value = ir_operand_value(&instruction->operands[0]);
        ir_func_t *callee = ir_call_function(instruction);
        if (!callee && callee_value && callee_value->kind == IR_VAL_FUNC)
            callee = callee_value->owner;
        eval_value_t *selected = nullptr;
        if (!callee) {
            selected = eval_read(frame, callee_value);
            if (selected && selected->kind == EVAL_FUNCTION)
                callee = selected->function;
        }
        if (!callee && (!selected || selected->kind != EVAL_METHOD))
            return nullptr;
        size_t count = ir_call_argument_count(instruction);
        eval_value_t **arguments = count
            ? eval_alloc(context, count * sizeof(*arguments)) : nullptr;
        if (count && !arguments) return nullptr;
        for (size_t i = 0; i < count; i++) {
            ir_call_arg_t argument = ir_call_argument(instruction, (uint32_t)i);
            if (argument.role == IR_ARG_MISSING) {
                arguments[i] = eval_new(context, EVAL_MISSING);
                if (!arguments[i]) return nullptr;
                continue;
            }
            if (argument.role != IR_ARG_VALUE
                && argument.role != IR_ARG_FRESH) return nullptr;
            arguments[i] = eval_read(frame, argument.value);
            if (!arguments[i]) return nullptr;
        }
        if (selected && selected->kind == EVAL_METHOD) {
            if (core_string_eq(selected->method.name,
                    CORE_STRING_STATIC("__cmp")))
                return eval_primitive_comparison(context, frame, instruction,
                                                 arguments, count);
            return nullptr;
        }
        ir_func_t *body = n00bb_static_function_body(callee);
        eval_value_t *result = eval_intrinsic(context,
            body ? body : callee, arguments, count);
        if (!result)
            result = body && body->n_blocks
                ? eval_call(context, body, arguments, count) : nullptr;
        bool variant = false;
        core_string_t outcome = {0};
        if (result && instruction->dest
            && !eval_is_failure(result)
            && th_named_info(th_resolve(instruction->dest->type), &outcome,
                             &variant, nullptr) && variant
            && core_string_eq(outcome,
                CORE_STRING_STATIC("__lantern_call_outcome_t")))
            result = eval_variant(context, CORE_STRING_STATIC("ok"), result);
        return result;
    }
    case IR_OP_GLOBAL_STORE: case IR_OP_STORE:
    case IR_OP_SEQUENCE_SHAPE_CHECK: {
        *advance = false;
        if (instruction->op == IR_OP_SEQUENCE_SHAPE_CHECK) return eval_nil(context);
        eval_value_t *address = instruction->op == IR_OP_GLOBAL_STORE
            ? eval_global_reference(frame->context,
                ir_operand_value(&instruction->operands[0])->global, false)
            : eval_address(frame, ir_operand_value(&instruction->operands[0]));
        eval_value_t *value = eval_read(frame,
            ir_operand_value(&instruction->operands[1]));
        if (!eval_store(frame, address, value)) return nullptr;
        return eval_nil(context);
    }
    case IR_OP_CLZ: case IR_OP_CTZ: case IR_OP_POPCOUNT:
        return eval_bit_count(context, frame, instruction);
    case IR_OP_ADD: case IR_OP_SUB: case IR_OP_MUL: case IR_OP_DIV:
    case IR_OP_REM: case IR_OP_AND: case IR_OP_OR: case IR_OP_XOR:
    case IR_OP_NEG: case IR_OP_NOT: case IR_OP_SHL: case IR_OP_SHR:
    case IR_OP_EQ: case IR_OP_NE: case IR_OP_LT: case IR_OP_LE:
    case IR_OP_GT: case IR_OP_GE:
    case IR_OP_BITSET_UNION: case IR_OP_BITSET_DIFFERENCE:
    case IR_OP_BITSET_INTERSECTION: case IR_OP_BITSET_XOR:
    case IR_OP_BITSET_COMPLEMENT:
        return eval_binary(context, frame, instruction);
    default:
        return nullptr;
    }
}

static eval_value_t *
eval_call(eval_context_t *context, ir_func_t *function,
          eval_value_t **arguments, size_t count)
{
    if (!function || function->n_params != count
        || ++context->calls > STATIC_EVAL_CALL_LIMIT) return nullptr;
    eval_frame_t frame = {.context = context, .function = function};
    if (context->depth < 64) context->stack[context->depth] = function;
    context->depth++;
    core_dict_init(&frame.values, nullptr, nullptr);
    core_dict_init(&frame.addresses, nullptr, nullptr);
    for (size_t i = 0; i < count; i++) {
        eval_value_t *argument = arguments[i];
        const th_param *formal = th_func_param(function->type, (uint32_t)i);
        if (i == 0 && argument && argument->kind == EVAL_CELL
            && argument->cell && argument->cell->content
            && argument->cell->content->kind == EVAL_MISSING && formal
            && eval_name_is(function->name, CORE_STRING_STATIC("__init"))) {
            eval_value_t *zero = eval_zero_value(context, function->owner,
                                                 formal->type);
            if (!zero) return nullptr;
            if (zero->kind == EVAL_ZERO) {
                eval_composite_t *composite = eval_alloc(context,
                                                          sizeof(*composite));
                eval_value_t *storage = eval_new(context, EVAL_COMPOSITE);
                if (!composite || !storage) return nullptr;
                composite->kind = IR_GLOBAL_INIT_RECORD;
                composite->type = formal->type;
                composite->sparse = true;
                storage->composite = composite;
                zero = storage;
            }
            argument->cell->content = zero;
            argument->cell->value = zero->kind == EVAL_INIT ? zero->init : nullptr;
            argument->cell->type = formal->type;
            argument->cell->initialized = false;
        }
        if (argument && argument->kind == EVAL_CELL && formal
            && !th_mode_by_reference(formal->mode)
            && !eval_reference_type(function->owner, argument->cell->type)) {
            eval_value_t *contents = eval_dereference(&frame, argument);
            if (contents) argument = contents;
        }
        if (!eval_bind(&frame, function->params[i], argument)) {
            core_dict_free(&frame.values);
            core_dict_free(&frame.addresses);
            context->depth--;
            context->calls--;
            return nullptr;
        }
    }
    ir_block_t *block = ir_block_entry(function);
    ir_block_t *previous = nullptr;
    eval_value_t *result = nullptr;
    while (block && !result && !context->failed && !context->deferred) {
        uint32_t at = 0;
        while (at < block->n_instrs && block->instrs[at]->op == IR_OP_PHI) {
            const ir_instr_t *phi = block->instrs[at++];
            eval_value_t *selected = nullptr;
            for (uint32_t i = 0; i < phi->n_operands; i++) {
                if (phi->operands[i].kind != IR_OPD_PHI_ARM
                    || phi->operands[i].phi.block != previous) continue;
                selected = eval_read(&frame, phi->operands[i].phi.value);
                break;
            }
            if (!selected || !eval_bind_dest(&frame, phi, selected)) {
                eval_fail(context, phi, "unsupported phi input");
                break;
            }
        }
        bool terminated = false;
        for (; !context->failed && at < block->n_instrs; at++) {
            const ir_instr_t *instruction = block->instrs[at];
            if (context->calls == context->request_call_depth
                && !context->request_nested)
                context->request_span = instruction->span;
            if (++context->steps > STATIC_EVAL_STEP_LIMIT) {
                eval_fail(context, instruction, "static evaluation step limit exceeded");
                break;
            }
            if (instruction->op == IR_OP_TRAP) {
                eval_value_t *error = instruction->n_operands
                    ? eval_read(&frame,
                        ir_operand_value(&instruction->operands[0]))
                    : nullptr;
                if (error && error->kind == EVAL_CELL)
                    error = eval_cell_contents(context, error->cell);
                core_string_t text = {0};
                if (error && eval_text(error, &text) && text.data) {
                    char *copy = eval_alloc(context, text.u8_bytes + 1);
                    if (copy) {
                        memcpy(copy, text.data, text.u8_bytes);
                        copy[text.u8_bytes] = 0;
                        context->failure_detail = copy;
                    }
                }
                eval_fail(context, instruction, context->failure_detail
                    ? context->failure_detail
                    : "static evaluation reached a trap");
                terminated = true;
                break;
            }
            if (instruction->op == IR_OP_FAIL) {
                eval_value_t *failure = eval_read(&frame,
                    ir_operand_value(&instruction->operands[0]));
                result = failure
                    ? eval_variant(context, CORE_STRING_STATIC("error"), failure)
                    : nullptr;
                if (!result) eval_fail(context, instruction,
                                       "invalid static failure value");
                terminated = true;
                break;
            }
            if (instruction->op == IR_OP_RETURN) {
                result = instruction->n_operands
                    ? eval_read(&frame, ir_operand_value(&instruction->operands[0]))
                    : eval_nil(context);
                if (!result) eval_fail(context, instruction, "invalid return value");
                terminated = true;
                break;
            }
            if (instruction->op == IR_OP_JUMP) {
                previous = block;
                block = instruction->operands[0].block;
                terminated = true;
                break;
            }
            if (instruction->op == IR_OP_BRANCH) {
                bool take;
                eval_value_t *condition = eval_read(&frame,
                    ir_operand_value(&instruction->operands[0]));
                if (!eval_boolean(condition, &take)) {
                    eval_fail(context, instruction, "non-boolean branch condition");
                    break;
                }
                previous = block;
                block = instruction->operands[take ? 1 : 2].block;
                terminated = true;
                break;
            }
            bool advance = true;
            context->failure_detail = nullptr;
            eval_value_t *value = eval_instruction(context, &frame,
                                                   instruction, &advance);
            if (!value) {
                eval_fail(context, instruction, context->failure_detail
                    ? context->failure_detail : "unsupported static IR operation");
                break;
            }
            if (advance && instruction->dest_kind != IR_DEST_NONE
                && !eval_bind_dest(&frame, instruction, value)) {
                eval_fail(context, instruction, "could not bind static value");
                break;
            }
        }
        if (!terminated && !context->failed && !context->deferred) {
            eval_fail(context, block->n_instrs
                ? block->instrs[block->n_instrs - 1] : nullptr,
                "unsupported static control flow");
        }
    }
    core_dict_free(&frame.values);
    core_dict_free(&frame.addresses);
    context->depth--;
    context->calls--;
    return result;
}

static bool
eval_request(eval_context_t *context, ir_func_t *function)
{
    if (core_dict_contains(&context->evaluated, function)) return true;
    if (core_dict_contains(&context->evaluating, function))
        return eval_fail(context, nullptr, "cyclic static initializer dependency");
    core_dict_put(&context->evaluating, function, function);
    context->deferred = false;
    context->request_nested = context->evaluating.count > 1;
    if (!context->request_nested) context->request_span = function->span;
    context->request_function = function;
    context->request_call_depth = context->calls + 1;
    eval_value_t *result = eval_call(context, function, nullptr, 0);
    if (context->deferred) {
        core_dict_remove(&context->evaluating, function);
        return false;
    }
    if (!result && !context->failed)
        eval_fail(context, nullptr, "static initializer did not return");
    if (result) {
        core_dict_remove(&context->evaluating, function);
        core_dict_put(&context->evaluated, function, function);
    }
    return result != nullptr;
}

static core_string_t
eval_failure_text(eval_value_t *value)
{
    if (!value) return (core_string_t){0};
    if (value->kind == EVAL_CELL && value->cell)
        return eval_failure_text(value->cell->content);
    if (value->kind == EVAL_COMPOSITE && value->composite
        && value->composite->kind == IR_GLOBAL_INIT_VARIANT
        && value->composite->count == 1
        && core_string_eq(value->composite->members[0],
            CORE_STRING_STATIC("error")))
        return eval_failure_text(value->composite->items[0]);
    if (value->kind == EVAL_INIT && value->init
        && value->init->kind == IR_GLOBAL_INIT_VARIANT
        && value->init->aggregate.count == 1
        && core_string_eq(value->init->aggregate.items[0].member,
            CORE_STRING_STATIC("error"))) {
        const ir_global_init_value_t *payload =
            &value->init->aggregate.items[0];
        return payload->kind == IR_GLOBAL_INIT_STRING
            ? payload->string : (core_string_t){0};
    }
    return (core_string_t){0};
}

static bool
eval_publish_global(eval_context_t *context, ir_global_t *global)
{
    eval_cell_t *cell = core_dict_get(&context->globals, global, nullptr);
    if (!cell || global->is_extern) return true;
    core_string_t failed = cell && cell->content
        ? eval_failure_text(cell->content) : (core_string_t){0};
    if (failed.data) {
        core_buffer_t detail = {0};
        core_buffer_printf(&detail, "static evaluation failed: %.*s",
            (int)failed.u8_bytes, failed.data);
        core_string_t message = core_buffer_string(&detail);
        char *copy = eval_alloc(context, message.u8_bytes + 1);
        if (copy) {
            memcpy(copy, message.data, message.u8_bytes);
            copy[message.u8_bytes] = 0;
        }
        bool ok = copy
            ? eval_fail(context, nullptr, copy)
            : eval_fail(context, nullptr, "static evaluation failed");
        core_buffer_release(&detail);
        return ok;
    }
    if (cell->content && cell->content->kind != EVAL_INIT) {
        core_translation_unit_t *owner = n00bb_unit_named(context->analysis,
            ir_module_name(global->owner));
        bool published = n00bb_static_eval_publish(context->analysis, owner,
            global, cell->content);
        return published;
    }
    if (!cell->value) return true;
    if (global->has_static_initializer
        && global->static_initializer == cell->value) return true;
    bool ok = global->has_static_initializer
        ? ir_global_replace_static_initializer(global->owner, global, cell->value)
        : ir_global_set_static_initializer(global->owner, global, cell->value);
    if (ok) cell->value = global->static_initializer;
    return ok;
}

bool
n00bb_static_evaluate(n00bb_link_analysis_t *analysis,
    core_list_t(core_translation_unit_ptr_t) *units,
    core_diagnostics_t *diagnostics)
{
    (void)diagnostics;
    for (size_t u = 0; units && u < units->len; u++)
        if (core_diagnostics_failed(
                core_translation_unit_diagnostics(units->data[u]))) return true;
    eval_context_t context = {.analysis = analysis};
    core_dict_init(&context.globals, nullptr, nullptr);
    core_dict_init(&context.producers, nullptr, nullptr);
    core_dict_init(&context.init_types, nullptr, nullptr);
    core_dict_init(&context.evaluating, nullptr, nullptr);
    core_dict_init(&context.evaluated, nullptr, nullptr);
    core_dict_init(&context.reported_runtime_reads, nullptr, nullptr);
    core_dict_init(&context.method_functions, eval_method_lookup_hash,
                   eval_method_lookup_equal);
    size_t requests = 0;
    for (size_t u = 0; u < units->len; u++) {
        ir_module_t *module = tu_state(units->data[u])->ir_module;
        for (size_t f = 0; module && f < ir_func_count(module); f++) {
            ir_func_t *function = ir_func_at(module, f);
            ir_func_t *body = n00bb_static_function_body(function);
            if (!n00bb_const_initializer(function) || !body || !body->n_blocks)
                continue;
            requests++;
            for (uint32_t b = 0; b < body->n_blocks; b++)
                for (uint32_t i = 0; i < body->blocks[b]->n_instrs; i++) {
                    ir_instr_t *in = body->blocks[b]->instrs[i];
                    ir_value_t *target = in->op == IR_OP_GLOBAL_STORE
                        ? ir_operand_value(&in->operands[0]) : nullptr;
                    ir_global_t *global = target && target->kind == IR_VAL_GLOBAL
                        ? ir_global_identity(target->global) : nullptr;
                    if (global) core_dict_put(&context.producers, global, body);
                }
        }
    }
    for (size_t u = 0; !context.failed && u < units->len; u++) {
        core_translation_unit_t *unit = units->data[u];
        ir_module_t *module = tu_state(unit)->ir_module;
        context.unit = unit;
        for (size_t f = 0; module && f < ir_func_count(module); f++) {
            ir_func_t *function = ir_func_at(module, f);
            ir_func_t *body = n00bb_static_function_body(function);
            if (n00bb_const_initializer(function) && body && body->n_blocks)
                (void)eval_request(&context, body);
        }
    }
    for (size_t u = 0; !context.failed && u < units->len; u++) {
        core_translation_unit_t *unit = units->data[u];
        ir_module_t *module = tu_state(unit)->ir_module;
        context.unit = unit;
        for (uint32_t g = 0; module && !context.failed
                && g < ir_global_count(module); g++) {
            ir_global_t *global = ir_global_identity(ir_global_at(module, g));
            if (!global || !core_dict_contains(&context.globals, global))
                continue;
            if (!eval_publish_global(&context, global))
                eval_fail(&context, nullptr, "could not publish evaluated global");
        }
    }
    if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
        fprintf(stderr, "PROFILE static-eval requests %zu steps %llu\n",
                requests, (unsigned long long)context.steps);
    for (size_t u = 0; u < units->len; u++) {
        ir_module_t *module = tu_state(units->data[u])->ir_module;
        for (size_t f = 0; module && f < ir_func_count(module);) {
            ir_func_t *function = ir_func_at(module, f);
            if (n00bb_const_initializer(function)
                && ir_func_discard_body(function) && ir_func_erase(function))
                continue;
            f++;
        }
    }
    core_dict_free(&context.globals);
    core_dict_free(&context.producers);
    core_dict_free(&context.init_types);
    core_dict_free(&context.evaluating);
    core_dict_free(&context.evaluated);
    core_dict_free(&context.reported_runtime_reads);
    core_dict_free(&context.method_functions);
    core_arena_free(&context.arena);
    return !context.failed;
}
