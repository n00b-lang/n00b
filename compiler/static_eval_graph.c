#include "static_eval_internal.h"

#include "static_support.h"
#include "cached_body.h"
#include "compiler_layout.h"
#include "compiler_lower.h"
#include "ir/layout.h"
#include "lib/arena.h"
#include "lib/dict.h"

typedef enum {
    GRAPH_NORMAL,
    GRAPH_RAW,
    GRAPH_ARRAY_BACKING,
} graph_special_t;

typedef struct {
    uint8_t *bytes;
    size_t size;
    uint32_t alignment;
    uint64_t typehash;
    uint32_t flags;
    th_type *type;
    eval_value_t *value;
    graph_special_t special;
    th_type *element;
    bool encoded;
} eval_graph_node_t;
typedef eval_graph_node_t *eval_graph_node_ptr_t;
core_list_decl(eval_graph_node_ptr_t);

typedef struct {
    size_t source;
    uint64_t source_offset;
    size_t target;
    uint64_t target_offset;
} eval_graph_edge_t;
core_list_decl(eval_graph_edge_t);

typedef struct {
    core_string_t identifier;
    size_t node;
} eval_graph_root_t;
core_list_decl(eval_graph_root_t);

typedef struct {
    size_t node;
    uint64_t offset;
    uint32_t table;
    uint32_t kind;
    uint64_t typehash;
    core_string_t module;
    core_string_t function;
    th_type *function_type;
    ir_func_t *handler;
    th_type *callback_type;
} eval_graph_slot_t;
core_list_decl(eval_graph_slot_t);

typedef struct {
    eval_cell_t *cell;
    th_type *type;
    graph_special_t special;
} eval_graph_memo_t;

typedef struct {
    n00bb_link_analysis_t *analysis;
    core_translation_unit_t *unit;
    ir_module_t *module;
    core_arena_t arena;
    core_list_t(eval_graph_node_ptr_t) nodes;
    core_list_t(eval_graph_edge_t) edges;
    core_list_t(eval_graph_root_t) roots;
    core_list_t(eval_graph_slot_t) slots;
    core_dict_t memo;
    core_dict_t node_indices;
    core_dict_t root_indices;
    n00bb_abi_graph_source_t source;
    bool failed;
} eval_graph_t;

static core_dict_t eval_graphs;
static bool eval_graphs_ready;

static bool graph_encode_into(eval_graph_t *graph, eval_graph_node_t *node,
    uint64_t bit_offset, th_type *type, eval_value_t *value,
    graph_special_t special, th_type *element);
static size_t graph_allocate(eval_graph_t *graph, th_type *type,
    eval_value_t *value, graph_special_t special, th_type *element);

static void *graph_alloc(eval_graph_t *graph, size_t size)
{
    return core_arena_alloc(&graph->arena, size);
}

static core_hash_value_t graph_memo_hash(void *raw)
{
    const eval_graph_memo_t *key = raw;
    uintptr_t parts[] = {(uintptr_t)key->cell, (uintptr_t)key->type,
                         (uintptr_t)key->special};
    return core_xxh3_64bits_raw(parts, sizeof(parts));
}

static bool graph_memo_equal(const void *left, const void *right)
{
    const eval_graph_memo_t *a = left, *b = right;
    return a->cell == b->cell && a->type == b->type
        && a->special == b->special;
}

static void graph_record_node(eval_graph_t *graph, eval_graph_node_t *node,
                              size_t index)
{
    core_dict_put(&graph->node_indices, node,
                  (void *)(uintptr_t)(index + 1));
}

static th_type *graph_definition(eval_graph_t *graph, th_type *type)
{
    type = th_resolve(type);
    th_type *definition = type ? ir_type_definition(graph->module, type) : nullptr;
    return definition ? th_resolve(definition) : type;
}

static bool graph_publish_tree(eval_graph_t *graph, th_type *type,
                               uint32_t depth)
{
    core_string_t target = ir_module_target(graph->module);
    type = th_resolve(type);
    if (!type || depth > 32) return false;
    if (ir_layout_final_visible(graph->module, type, target)) return true;
    ir_type_intern(graph->module, type);
    th_type *resolved = type;
    if (th_kind_of(resolved) == TH_INDIRECTION)
        (void)graph_publish_tree(graph, th_ind_referent(resolved),
                                 depth + 1);
    if (th_kind_of(resolved) == TH_SEQUENCE)
        (void)graph_publish_tree(graph, th_seq_elem(resolved), depth + 1);
    th_type *subst = th_apply_subst(ir_module_types(graph->module),
                                    resolved);
    th_type *definition = subst
        ? ir_type_definition(graph->module, subst) : nullptr;
    if (definition && th_kind_of(th_resolve(definition)) == TH_RECORD) {
        th_type *record = th_resolve(definition);
        for (size_t m = 0; m < th_record_len(record); m++) {
            const th_member *member = th_record_member(record, m);
            if (member && member->type)
                (void)graph_publish_tree(graph, member->type, depth + 1);
        }
    }
    if (!graph->analysis
        || !publish_declared_aggregate_layouts(graph->analysis)
        || !publish_interned_variant_layouts(graph->analysis))
        return false;
    return ir_layout_final_visible(graph->module, type, target) != nullptr;
}

static const ir_final_layout_t *graph_layout(eval_graph_t *graph, th_type *type)
{
    if (!type) return nullptr;
    core_string_t target = ir_module_target(graph->module);
    const ir_final_layout_t *final = ir_layout_final_visible(
        graph->module, type, target);
    if (final) return final;
    if (!graph_publish_tree(graph, type, 0)) return nullptr;
    return ir_layout_final_visible(graph->module, type, target);
}

static size_t graph_bytes(const ir_final_layout_t *layout)
{
    return layout && layout->intrinsic_bits <= SIZE_MAX - 7
        ? (size_t)((layout->intrinsic_bits + 7) / 8) : SIZE_MAX;
}

static bool graph_write(eval_graph_node_t *node, uint64_t offset,
                        uint64_t width, ir_uint_t value)
{
    if (offset > (uint64_t)node->size * 8
        || width > (uint64_t)node->size * 8 - offset) return false;
    for (uint64_t i = 0; i < width; i++)
        if (value & ((ir_uint_t)1 << i))
            node->bytes[(offset + i) / 8] |=
                (uint8_t)(1u << ((offset + i) % 8));
    return true;
}

static ir_uint_t graph_raw(ir_lit_t value)
{
    return value.neg ? (ir_uint_t)0 - value.mag : value.mag;
}

static th_type *graph_referent(eval_graph_t *graph, th_type *type)
{
    type = th_resolve(type);
    if (type && th_kind_of(type) == TH_INDIRECTION) return th_ind_referent(type);
    th_type *definition = graph_definition(graph, type);
    return definition && th_kind_of(definition) == TH_INDIRECTION
        ? th_ind_referent(definition) : nullptr;
}

static th_type *graph_type_argument(th_type *type, size_t index)
{
    const th_arg *argument = th_named_arg(th_resolve(type), index);
    return argument && argument->kind == TH_ARG_TYPE ? argument->type : nullptr;
}

static eval_value_t *graph_content(eval_value_t *value)
{
    if (value && value->kind == EVAL_CELL && value->cell
        && !value->cell->parent && value->cell->content)
        return value->cell->content;
    return value;
}

static bool graph_sequence(eval_value_t *value, size_t *count)
{
    value = graph_content(value);
    if (!value) return false;
    if (value->kind == EVAL_INIT && value->init
        && value->init->kind == IR_GLOBAL_INIT_SEQUENCE) {
        *count = value->init->aggregate.count;
        return true;
    }
    if (value->kind == EVAL_COMPOSITE && value->composite
        && value->composite->kind == IR_GLOBAL_INIT_SEQUENCE) {
        *count = value->composite->count;
        return true;
    }
    return false;
}

static eval_value_t *graph_sequence_item(eval_value_t *value, size_t index,
                                         eval_value_t *temporary)
{
    value = graph_content(value);
    if (value && value->kind == EVAL_INIT && value->init
        && value->init->kind == IR_GLOBAL_INIT_SEQUENCE
        && index < value->init->aggregate.count) {
        *temporary = (eval_value_t){.kind = EVAL_INIT,
            .init = (ir_global_init_value_t *)&value->init->aggregate.items[index]};
        return temporary;
    }
    if (value && value->kind == EVAL_COMPOSITE && value->composite
        && value->composite->kind == IR_GLOBAL_INIT_SEQUENCE
        && index < value->composite->count)
        return value->composite->items[index];
    return nullptr;
}

static eval_value_t *graph_member_value(eval_value_t *value,
    core_string_t member, size_t ordinal, eval_value_t *temporary)
{
    value = graph_content(value);
    if (value && value->kind == EVAL_COMPOSITE && value->composite
        && value->composite->kind != IR_GLOBAL_INIT_SEQUENCE) {
        eval_composite_t *composite = value->composite;
        for (size_t i = 0; i < composite->count; i++)
            if ((composite->members && core_string_eq(composite->members[i], member))
                || (!composite->members && i == ordinal)) return composite->items[i];
    }
    if (value && value->kind == EVAL_INIT && value->init) {
        const ir_global_init_value_t *items = value->init->aggregate.items;
        size_t count = value->init->aggregate.count;
        for (size_t i = 0; items && i < count; i++)
            if (core_string_eq(items[i].member, member)) {
                *temporary = (eval_value_t){.kind = EVAL_INIT,
                    .init = (ir_global_init_value_t *)&items[i]};
                return temporary;
            }
    }
    return nullptr;
}

static bool graph_edge(eval_graph_t *graph, size_t source, uint64_t source_offset,
                       size_t target, uint64_t target_offset)
{
    if (source >= graph->nodes.len || target >= graph->nodes.len) return false;
    core_list_push(graph->edges, ((eval_graph_edge_t){
        .source = source, .source_offset = source_offset,
        .target = target, .target_offset = target_offset}));
    return true;
}

static bool graph_reference(eval_graph_t *graph, eval_graph_node_t *node,
    uint64_t bit_offset, th_type *type, eval_value_t *value,
    graph_special_t special, th_type *element);

static th_type *graph_array_element(th_type *type)
{
    type = th_resolve(type);
    if (th_kind_of(type) == TH_SEQUENCE) return th_seq_elem(type);
    return th_builtin_applied((th_type *)type, TH_BUILTIN_ARRAY, 1)
        ? graph_type_argument(type, 0) : nullptr;
}

static bool graph_dynamic_array(th_type *type)
{
    uint64_t extent = 0;
    type = th_resolve(type);
    if (th_builtin_applied((th_type *)type, TH_BUILTIN_ARRAY, 1)) return true;
    return th_kind_of(type) == TH_SEQUENCE && !th_seq_extent(type, &extent);
}

static bool graph_array(eval_graph_t *graph, eval_graph_node_t *node,
    size_t node_index, uint64_t bit_offset, th_type *type, eval_value_t *value)
{
    (void)node;
    size_t count = 0;
    th_type *element = graph_array_element(type);
    const ir_final_layout_t *element_layout = graph_layout(graph, element);
    if (!element || !element_layout || !graph_sequence(value, &count)
        || bit_offset % 8 || count > (SIZE_MAX - 32) / 8) return false;
    uint64_t stride_bits = 0;
    if (!ir_layout_final_stride_bits(element_layout, &stride_bits)
        || !stride_bits || stride_bits % 8) {
        size_t bytes = graph_bytes(element_layout);
        uint32_t alignment = element_layout->alignment_bytes;
        if (bytes == SIZE_MAX || !alignment) return false;
        stride_bits = ((bytes + alignment - 1) / alignment * alignment) * 8;
    }
    size_t stride = (size_t)(stride_bits / 8);
    if (count && stride > (SIZE_MAX - 32) / count) return false;
    eval_graph_node_t *backing = graph_alloc(graph, sizeof(*backing));
    if (!backing) return false;
    backing->size = 32 + count * stride + (count == 0 ? 1 : 0);
    backing->bytes = graph_alloc(graph, backing->size ? backing->size : 1);
    backing->alignment = element_layout->alignment_bytes < 8
        ? 8 : element_layout->alignment_bytes;
    backing->typehash = th_hash(ir_module_types(graph->module), type);
    backing->type = type;
    backing->flags = N00B_ABI_BAKED_NODE_ARRAY_BACKING;
    backing->special = GRAPH_ARRAY_BACKING;
    backing->element = element;
    backing->value = value;
    backing->encoded = true;
    if (!backing->bytes || !backing->typehash) return false;
    size_t backing_index = graph->nodes.len;
    core_list_push(graph->nodes, backing);
    graph_record_node(graph, backing, backing_index);
    if (!graph_write(backing, 0, 64, count)
        || !graph_write(backing, 64, 32, 1)
        || !graph_write(backing, 96, 32, 1)
        || !graph_write(backing, 192, 64, count)) return false;
    for (size_t i = 0; i < count; i++) {
        eval_value_t temporary = {0};
        eval_value_t *item = graph_sequence_item(value, i, &temporary);
        if (!item || !graph_encode_into(graph, backing,
                256 + i * stride_bits, element, item, GRAPH_NORMAL, nullptr))
            return false;
    }
    return graph_edge(graph, node_index, bit_offset / 8, backing_index, 32)
        && graph_edge(graph, node_index, bit_offset / 8 + 8, backing_index, 0);
}

static size_t graph_node_index(eval_graph_t *graph, eval_graph_node_t *node)
{
    uintptr_t found = graph
        ? (uintptr_t)core_dict_get(&graph->node_indices, node, nullptr) : 0;
    return found ? (size_t)found - 1 : SIZE_MAX;
}

static bool graph_encode_string(eval_graph_t *graph, eval_graph_node_t *node,
    size_t node_index, uint64_t bit_offset, eval_value_t *value)
{
    if (bit_offset % 8) return false;
    size_t offset = (size_t)(bit_offset / 8);
    if (value && value->kind == EVAL_RICH) {
        th_type *body_type = value->rich.type;
        body_type = body_type && th_kind_of(th_resolve(body_type)) == TH_INDIRECTION
            ? th_ind_referent(th_resolve(body_type)) : body_type;
        if (!body_type) return false;
        size_t target = graph_allocate(graph, body_type, value->rich.body,
                                       GRAPH_NORMAL, nullptr);
        return target != SIZE_MAX
            && graph_edge(graph, node_index, offset, target, 0)
            && graph_write(node, bit_offset + 64, 64, UINT64_C(3) << 62);
    }
    if (!value || value->kind != EVAL_INIT || !value->init
        || value->init->kind != IR_GLOBAL_INIT_STRING) return false;
    core_string_t text = value->init->string;
    uint64_t encoding = N00B_ABI_STRING_ASCII;
    for (size_t i = 0; i < text.u8_bytes; i++)
        if ((uint8_t)text.data[i] >= 0x80) {
            encoding = N00B_ABI_STRING_UTF8;
            break;
        }
    if (text.u8_bytes <= 14) {
        if (text.u8_bytes) memcpy(node->bytes + offset, text.data, text.u8_bytes);
        node->bytes[offset + 15] = (uint8_t)(text.u8_bytes | (encoding << 4));
        return true;
    }
    th_type *byte = th_name(ir_module_types(graph->module), CORE_STRING_STATIC("u8"));
    eval_graph_node_t *raw = graph_alloc(graph, sizeof(*raw));
    if (!raw || !byte) return false;
    raw->size = text.u8_bytes;
    raw->bytes = graph_alloc(graph, raw->size);
    raw->alignment = 1;
    raw->type = byte;
    raw->typehash = th_hash(ir_module_types(graph->module), byte);
    raw->special = GRAPH_RAW;
    raw->encoded = true;
    if (!raw->bytes || !raw->typehash) return false;
    memcpy(raw->bytes, text.data, raw->size);
    size_t target = graph->nodes.len;
    core_list_push(graph->nodes, raw);
    graph_record_node(graph, raw, target);
    return graph_edge(graph, node_index, offset, target, 0)
        && graph_write(node, bit_offset + 64, 64,
            text.u8_bytes | (encoding << 60) | (UINT64_C(1) << 62));
}

static bool graph_encode_record(eval_graph_t *graph, eval_graph_node_t *node,
    size_t node_index, uint64_t bit_offset, th_type *type, eval_value_t *value,
    graph_special_t special, th_type *element)
{
    (void)node_index;
    (void)special;
    (void)element;
    const ir_final_layout_t *layout = graph_layout(graph, type);
    if (!layout) return false;
    for (size_t i = 0; i < layout->n_members; i++) {
        const ir_final_member_layout_t *member = &layout->members[i];
        eval_value_t temporary = {0};
        eval_value_t *item = graph_member_value(value, member->name, i,
                                                 &temporary);
        if (!item && value && value->kind == EVAL_COMPOSITE
            && value->composite && value->composite->sparse) {
            temporary = (eval_value_t){.kind = EVAL_ZERO};
            item = &temporary;
        }
        if (!item) return false;
        uint64_t at = bit_offset + member->bit_offset;
        th_type *child_type = member->type;
        if (member->n_occupied > 1
            && (th_option_item(child_type)
                || th_kind_of(graph_definition(graph, child_type)) != TH_RECORD)) {
            const ir_final_layout_t *child_layout = graph_layout(graph, child_type);
            size_t child_bytes = graph_bytes(child_layout);
            if (!child_layout || child_bytes == SIZE_MAX) return false;
            eval_graph_node_t packed = {
                .bytes = graph_alloc(graph, child_bytes ? child_bytes : 1),
                .size = child_bytes, .type = child_type,
            };
            if (!packed.bytes || !graph_encode_into(graph, &packed, 0,
                    child_type, item, GRAPH_NORMAL, nullptr)) return false;
            for (size_t r = 0; r < member->n_occupied; r++) {
                ir_layout_bit_run_t run = member->occupied[r];
                if (run.offset < member->bit_offset
                    || run.offset > layout->intrinsic_bits
                    || run.width > layout->intrinsic_bits - run.offset) return false;
                for (uint64_t b = 0; b < run.width; b++) {
                    uint64_t from = run.offset - member->bit_offset + b;
                    if (from >= (uint64_t)child_bytes * 8) return false;
                    if (packed.bytes[from / 8] & (1u << (from % 8))) {
                        uint64_t to = bit_offset + run.offset + b;
                        node->bytes[to / 8] |= (uint8_t)(1u << (to % 8));
                    }
                }
            }
            continue;
        }
        if (!graph_encode_into(graph, node, at, child_type, item,
                GRAPH_NORMAL, nullptr)) return false;
    }
    return true;
}

static bool graph_encode_into(eval_graph_t *graph, eval_graph_node_t *node,
    uint64_t bit_offset, th_type *type, eval_value_t *value,
    graph_special_t special, th_type *element)
{
    type = th_resolve(type);
    if (!type || !value) return false;
    if (value->kind == EVAL_CALLBACK) {
        if (bit_offset % 8 || !value->callback.handler || !value->callback.type)
            return false;
        size_t source = graph_node_index(graph, node);
        ir_func_t *handler = value->callback.handler;
        uint64_t typehash = th_hash(ir_module_types(graph->module),
                                    value->callback.type);
        if (source == SIZE_MAX || !typehash) return false;
        core_list_push(graph->slots, ((eval_graph_slot_t){
            .node = source, .offset = bit_offset / 8,
            .table = N00B_ABI_TABLE_FUNCTION, .kind = N00B_ABI_PATCH_INDEX,
            .module = ir_module_name(handler->owner), .function = handler->name,
            .function_type = handler->type}));
        graph->slots.data[graph->slots.len - 1].handler = handler;
        graph->slots.data[graph->slots.len - 1].callback_type = value->callback.type;
        core_list_push(graph->slots, ((eval_graph_slot_t){
            .node = source, .offset = (bit_offset + 32) / 8,
            .table = N00B_ABI_TABLE_TYPE, .kind = N00B_ABI_PATCH_INDEX,
            .typehash = typehash}));
        eval_value_t *environment = value->callback.environment;
        if (!environment) return true;
        if (environment->kind == EVAL_INIT && environment->init
            && environment->init->kind == IR_GLOBAL_INIT_NIL) return true;
        if (environment->kind != EVAL_CELL || !environment->cell
            || !environment->cell->type) return false;
        size_t target = graph_allocate(graph, environment->cell->type,
            environment, GRAPH_NORMAL, nullptr);
        return target != SIZE_MAX && graph_edge(graph, source,
            (bit_offset + 64) / 8, target, 0);
    }
    if (value->kind == EVAL_BOXED) {
        if (bit_offset % 8 || !value->boxed.type || !value->boxed.value)
            return false;
        const ir_final_layout_t *payload_layout = graph_layout(graph,
            value->boxed.type);
        size_t source = graph_node_index(graph, node);
        if (!payload_layout || source == SIZE_MAX) return false;
        eval_graph_slot_t slot = {.node = source,
            .offset = (bit_offset + 32) / 8,
            .table = N00B_ABI_TABLE_TYPE, .kind = N00B_ABI_PATCH_BOX_TYPE,
            .typehash = th_hash(ir_module_types(graph->module), value->boxed.type)};
        if (!slot.typehash) return false;
        core_list_push(graph->slots, slot);
        if (payload_layout->intrinsic_bits <= 64)
            return graph_encode_into(graph, node, bit_offset + 64,
                value->boxed.type, value->boxed.value, GRAPH_NORMAL, nullptr);
        size_t target = graph_allocate(graph, value->boxed.type,
            value->boxed.value, GRAPH_NORMAL, nullptr);
        return target != SIZE_MAX && graph_edge(graph, source,
            (bit_offset + 64) / 8, target, 0);
    }
    if (value->kind == EVAL_ZERO) return true;
    th_type *option = th_option_item(type);
    if (option) {
        if (value->kind == EVAL_INIT && value->init
            && value->init->kind == IR_GLOBAL_INIT_NIL) return true;
        if (!graph_encode_into(graph, node, bit_offset, option, value,
                special, element)) return false;
        const ir_final_layout_t *layout = graph_layout(graph, type);
        if (!layout || !layout->has_discriminant) return false;
        if (layout->discriminant_is_niche) return true;
        const ir_layout_access_t *presence = &layout->discriminant;
        return presence->value_width_bits == 1
            && graph_write(node, bit_offset + presence->unit_bit_offset
                + presence->lsb, 1, 1);
    }
    th_type *atomic = th_builtin_item(ir_module_types(graph->module), type,
                                      TH_BUILTIN_ATOMIC, 0);
    if (atomic) return graph_encode_into(graph, node, bit_offset, atomic,
                                         value, special, element);
    if (th_is_nil(type)) return true;
    if (th_builtin_kind_of(type) == TH_BUILTIN_STRING)
        return graph_encode_string(graph, node, graph_node_index(graph, node),
            bit_offset, value);
    if (graph_referent(graph, type))
        return graph_reference(graph, node, bit_offset, type, value,
                               special, element);
    if (graph_dynamic_array(type))
        return graph_array(graph, node, graph_node_index(graph, node),
            bit_offset, type, value);
    if (th_kind_of(type) == TH_SEQUENCE) {
        size_t count = 0;
        if (!graph_sequence(value, &count)) return false;
        uint64_t extent = 0;
        if (!th_seq_extent(type, &extent) || extent != count) return false;
        th_type *item_type = th_seq_elem(type);
        const ir_final_layout_t *layout = graph_layout(graph, item_type);
        uint64_t stride = 0;
        if (!layout || !ir_layout_final_stride_bits(layout, &stride) || !stride)
            return false;
        for (size_t i = 0; i < count; i++) {
            eval_value_t temporary = {0};
            eval_value_t *item = graph_sequence_item(value, i, &temporary);
            if (!item || !graph_encode_into(graph, node,
                    bit_offset + i * stride, item_type, item,
                    GRAPH_NORMAL, nullptr)) return false;
        }
        return true;
    }
    th_type *definition = graph_definition(graph, type);
    if (definition && th_kind_of(definition) == TH_RECORD) {
        core_string_t active = {0};
        eval_value_t temporary = {0};
        eval_value_t *payload = nullptr;
        if (value->kind == EVAL_INIT && value->init
            && value->init->kind == IR_GLOBAL_INIT_VARIANT
            && value->init->aggregate.count == 1) {
            const ir_global_init_value_t *item = value->init->aggregate.items;
            active = item->member;
            temporary = (eval_value_t){.kind = EVAL_INIT,
                .init = (ir_global_init_value_t *)item};
            payload = &temporary;
        } else if (value->kind == EVAL_COMPOSITE && value->composite
            && value->composite->kind == IR_GLOBAL_INIT_VARIANT
            && value->composite->count == 1) {
            active = value->composite->members[0];
            payload = value->composite->items[0];
        }
        if (payload) {
            const ir_final_layout_t *layout = graph_layout(graph, type);
            if (!layout) return false;
            for (size_t i = 0; i < layout->n_members; i++) {
                const ir_final_member_layout_t *member = &layout->members[i];
                if (!core_string_eq(member->name, active)) continue;
                if (!graph_encode_into(graph, node,
                        bit_offset + member->bit_offset, member->type, payload,
                        GRAPH_NORMAL, nullptr)) return false;
                if (!layout->discriminant_is_niche) {
                    const ir_layout_access_t *tag = &layout->discriminant;
                    if (!graph_write(node, bit_offset + tag->unit_bit_offset
                            + tag->lsb, tag->value_width_bits, i + 1)) return false;
                }
                return true;
            }
            return false;
        }
        return graph_encode_record(graph, node, graph_node_index(graph, node),
            bit_offset, type, value, special,
            element ? element : graph_type_argument(type, 0));
    }
    const ir_final_layout_t *layout = graph_layout(graph, type);
    if (!layout || value->kind != EVAL_INIT || !value->init) return false;
    if (value->init->kind == IR_GLOBAL_INIT_NIL) return true;
    if (value->init->kind == IR_GLOBAL_INIT_BOOL)
        return graph_write(node, bit_offset, layout->intrinsic_bits,
                           value->init->boolean);
    if (value->init->kind == IR_GLOBAL_INIT_INT)
        return graph_write(node, bit_offset, layout->intrinsic_bits,
                           graph_raw(value->init->integer));
    if (value->init->kind == IR_GLOBAL_INIT_FLOAT) {
        double floating = value->init->floating;
        ir_uint_t raw = 0;
        if (layout->intrinsic_bits == 64) {
            uint64_t bits;
            memcpy(&bits, &floating, sizeof bits);
            raw = bits;
        } else if (layout->intrinsic_bits == 32) {
            float narrowed = (float)floating;
            uint32_t bits;
            memcpy(&bits, &narrowed, sizeof bits);
            raw = bits;
        } else return false;
        return graph_write(node, bit_offset, layout->intrinsic_bits, raw);
    }
    return false;
}

static size_t graph_allocate(eval_graph_t *graph, th_type *type,
    eval_value_t *value, graph_special_t special, th_type *element)
{
    eval_cell_t *cell = value && value->kind == EVAL_CELL ? value->cell : nullptr;
    eval_graph_memo_t lookup = {.cell = cell, .type = type, .special = special};
    if (cell) {
        uintptr_t found = (uintptr_t)core_dict_get(&graph->memo, &lookup,
                                                    nullptr);
        if (found) return (size_t)found - 1;
    }
    const ir_final_layout_t *layout = graph_layout(graph, type);
    size_t size = graph_bytes(layout);
    if (!layout || size == SIZE_MAX || !layout->alignment_bytes)
        return SIZE_MAX;
    eval_graph_node_t *node = graph_alloc(graph, sizeof(*node));
    if (!node) return SIZE_MAX;
    node->bytes = graph_alloc(graph, size ? size : 1);
    node->size = size;
    node->alignment = layout->alignment_bytes;
    node->type = type;
    node->typehash = th_hash(ir_module_types(graph->module), type);
    node->value = cell && cell->content ? cell->content : value;
    node->special = special;
    node->element = element;
    if (!node->bytes || !node->typehash) return SIZE_MAX;
    size_t index = graph->nodes.len;
    core_list_push(graph->nodes, node);
    graph_record_node(graph, node, index);
    if (cell) {
        eval_graph_memo_t *memo = graph_alloc(graph, sizeof(*memo));
        if (!memo) return SIZE_MAX;
        *memo = lookup;
        core_dict_put(&graph->memo, memo, (void *)(uintptr_t)(index + 1));
    }
    if (!graph_encode_into(graph, node, 0, type, node->value, special, element))
        return SIZE_MAX;
    node->encoded = true;
    return index;
}

static bool graph_reference(eval_graph_t *graph, eval_graph_node_t *node,
    uint64_t bit_offset, th_type *type, eval_value_t *value,
    graph_special_t special, th_type *element)
{
    if (bit_offset % 8) return false;
    if (value && value->kind == EVAL_INIT && value->init
        && value->init->kind == IR_GLOBAL_INIT_NIL) return true;
    th_type *target_type = graph_referent(graph, type);
    if (!target_type || !value) return false;
    size_t target = graph_allocate(graph, target_type, value, special,
        element ? element : graph_type_argument(type, 0));
    if (target == SIZE_MAX) return false;
    size_t source = graph_node_index(graph, node);
    return source != SIZE_MAX
        && graph_edge(graph, source, bit_offset / 8, target, 0);
}

static bool graph_root(void *context, core_string_t identifier, size_t *index)
{
    eval_graph_t *graph = context;
    uintptr_t found = graph
        ? (uintptr_t)core_dict_get(&graph->root_indices, &identifier, nullptr)
        : 0;
    if (!found) return false;
    size_t root = (size_t)found - 1;
    if (root >= graph->roots.len) return false;
    *index = graph->roots.data[root].node;
    return true;
}

static bool graph_node(void *context, size_t index, const uint8_t **bytes,
    size_t *size, uint32_t *alignment, uint64_t *typehash)
{
    eval_graph_t *graph = context;
    if (!graph || index >= graph->nodes.len) return false;
    eval_graph_node_t *node = graph->nodes.data[index];
    *bytes = node->bytes;
    *size = node->size;
    *alignment = node->alignment;
    *typehash = node->typehash;
    return true;
}

static bool graph_edge_source(void *context, size_t index, size_t *source,
    size_t *source_offset, size_t *target, size_t *target_offset)
{
    eval_graph_t *graph = context;
    if (!graph || index >= graph->edges.len) return false;
    eval_graph_edge_t *edge = &graph->edges.data[index];
    *source = edge->source;
    *source_offset = edge->source_offset;
    *target = edge->target;
    *target_offset = edge->target_offset;
    return true;
}

static uint32_t graph_flags(void *context, size_t index)
{
    eval_graph_t *graph = context;
    return graph && index < graph->nodes.len ? graph->nodes.data[index]->flags : 0;
}

static th_type *graph_type(void *context, uint64_t typehash)
{
    eval_graph_t *graph = context;
    return graph ? n00bb_known_type_for_hash(graph->analysis, typehash) : nullptr;
}

static bool graph_slot(void *context, size_t index,
                       n00bb_abi_graph_slot_t *out)
{
    eval_graph_t *graph = context;
    if (!graph || index >= graph->slots.len) return false;
    eval_graph_slot_t *slot = &graph->slots.data[index];
    *out = (n00bb_abi_graph_slot_t){.node = slot->node, .offset = slot->offset,
        .table = slot->table, .kind = slot->kind, .typehash = slot->typehash,
        .module = slot->module, .function = slot->function,
        .function_type = slot->function_type};
    return true;
}

static eval_graph_t *graph_for(n00bb_link_analysis_t *analysis,
    core_translation_unit_t *unit, bool create)
{
    if (!eval_graphs_ready) {
        core_dict_init(&eval_graphs, nullptr, nullptr);
        eval_graphs_ready = true;
    }
    eval_graph_t *graph = core_dict_get(&eval_graphs, unit, nullptr);
    if (graph && analysis) graph->analysis = analysis;
    if (graph || !create) return graph;
    graph = core_alloc(eval_graph_t);
    graph->analysis = analysis;
    graph->unit = unit;
    graph->module = unit ? tu_state(unit)->ir_module : nullptr;
    graph->nodes = core_list_new(eval_graph_node_ptr_t);
    graph->edges = core_list_new(eval_graph_edge_t);
    graph->roots = core_list_new(eval_graph_root_t);
    graph->slots = core_list_new(eval_graph_slot_t);
    core_dict_init(&graph->memo, graph_memo_hash, graph_memo_equal);
    core_dict_init(&graph->node_indices, nullptr, nullptr);
    core_dict_init_string(&graph->root_indices);
    core_dict_put(&eval_graphs, unit, graph);
    return graph;
}

bool n00bb_static_eval_publish(n00bb_link_analysis_t *analysis,
    core_translation_unit_t *unit, ir_global_t *global, eval_value_t *value)
{
    if (!analysis || !unit || !global || !value) return false;
    eval_graph_t *graph = graph_for(analysis, unit, true);
    size_t root = graph ? graph_allocate(graph, global->type, value,
        GRAPH_NORMAL, graph_type_argument(global->type, 0))
        : SIZE_MAX;
    if (root == SIZE_MAX) return false;
    core_buffer_t identifier = {0};
    core_buffer_printf(&identifier, "static-eval:%.*s:%.*s",
        (int)ir_module_name(global->owner).u8_bytes,
        ir_module_name(global->owner).data,
        (int)global->name.u8_bytes, global->name.data);
    core_string_t name = core_buffer_string(&identifier);
    char *copy = graph_alloc(graph, name.u8_bytes + 1);
    if (!copy) {
        core_buffer_release(&identifier);
        return false;
    }
    memcpy(copy, name.data, name.u8_bytes);
    copy[name.u8_bytes] = 0;
    core_list_push(graph->roots, ((eval_graph_root_t){
        .identifier = core_string_borrow(copy, name.u8_bytes), .node = root}));
    core_string_t *key = graph_alloc(graph, sizeof(*key));
    if (!key) {
        core_buffer_release(&identifier);
        return false;
    }
    *key = core_string_borrow(copy, name.u8_bytes);
    core_dict_put(&graph->root_indices, key,
                  (void *)(uintptr_t)graph->roots.len);
    graph->source = (n00bb_abi_graph_source_t){
        .context = graph, .node_count = graph->nodes.len,
        .edge_count = graph->edges.len, .root = graph_root, .node = graph_node,
        .edge = graph_edge_source, .flags = graph_flags, .type = graph_type,
        .slot_count = graph->slots.len, .slot = graph_slot,
        .collect_all = true,
    };
    ir_global_init_value_t initial = {.kind = IR_GLOBAL_INIT_PHASE_RESULT};
    initial.phase_result.identifier = graph->roots.data[graph->roots.len - 1].identifier;
    bool ok = global->has_static_initializer
        ? ir_global_replace_static_initializer(global->owner, global, &initial)
        : ir_global_set_static_initializer(global->owner, global, &initial);
    core_buffer_release(&identifier);
    return ok;
}

void n00bb_static_eval_function_roots(n00bb_link_analysis_t *analysis,
    core_list_t(n00bb_ir_func_ptr_t) *roots)
{
    (void)analysis;
    if (!eval_graphs_ready) return;
    core_dict_foreach(&eval_graphs, entry) {
        eval_graph_t *graph = entry->value;
        for (size_t i = 0; graph && i < graph->slots.len; i++) {
            ir_func_t *handler = graph->slots.data[i].handler;
            if (handler)
                core_list_push(*roots, n00bb_static_function_body(handler));
        }
    }
}

void n00bb_static_eval_callback_handlers(n00bb_link_analysis_t *analysis)
{
    if (!eval_graphs_ready) return;
    core_dict_foreach(&eval_graphs, entry) {
        eval_graph_t *graph = entry->value;
        for (size_t i = 0; graph && i < graph->slots.len; i++) {
            ir_func_t *handler = graph->slots.data[i].handler;
            th_type *type = graph->slots.data[i].callback_type;
            if (!handler || !type) continue;
            handler = n00bb_static_function_body(handler);
            bool listed = false;
            for (size_t h = 0; h < analysis->callback_handlers.len; h++)
                listed |= analysis->callback_handlers.data[h] == handler
                    && analysis->callback_handler_types.data[h] == type;
            if (!listed) {
                core_list_push(analysis->callback_handlers, handler);
                core_list_push(analysis->callback_handler_types, type);
            }
        }
    }
}

const n00bb_abi_graph_source_t *n00bb_static_eval_graph(
    core_translation_unit_t *unit, n00bb_link_analysis_t *analysis)
{
    eval_graph_t *graph = graph_for(analysis, unit, false);
    return graph && graph->roots.len ? &graph->source : nullptr;
}
